// SPDX-License-Identifier: MIT
// One short, read-only query of the guest's native unified log. The trial
// RAM disk receives a fixed-size summary, never the original messages.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include <uuid/uuid.h>
#include "QcomMacosBootLogSummary.h"

enum { OutputLimit = 4 * 1024 * 1024, LineLimit = 64 * 1024 };

// Only retain ticks and the summary slot for each relevant event, never its text.
struct timed_event {
    uint64_t ticks;
    unsigned slot;
    bool separate_sep;
};

struct log_timing {
    uint64_t max_delta;
    unsigned count;
    struct timed_event events[QCOM_MACOS_SUMMARY_MAX_EVENTS];
};

static bool same_uuid(id value, const char *expected) {
    return [value isKindOfClass:NSString.class] && [value length] == 36 &&
        [value caseInsensitiveCompare:[NSString stringWithUTF8String:expected]] == NSOrderedSame;
}

static bool valid_number(id value, unsigned minimum, unsigned maximum) {
    if (![value isKindOfClass:NSNumber.class] || CFGetTypeID((__bridge CFTypeRef)value) == CFBooleanGetTypeID())
        return false;
    double n = [value doubleValue];
    return n >= minimum && n <= maximum && n == (unsigned)n;
}

static unsigned event_order(struct log_timing *timing, unsigned slot, bool separate_sep, NSNumber *stamp) {
    if (!timing->max_delta || ![stamp isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)stamp) == CFBooleanGetTypeID() ||
        CFNumberIsFloatType((__bridge CFNumberRef)stamp) || [stamp compare:@0] != NSOrderedDescending)
        return 0;

    // NDJSON order can differ from tick order. Check prior rows in either direction.
    uint64_t ticks = stamp.unsignedLongLongValue;
    unsigned order = 0;
    for (unsigned i = 0; i < timing->count; ++i) {
        const struct timed_event *other = &timing->events[i];
        if (other->slot != slot || other->separate_sep == separate_sep) continue;
        uint64_t sep = separate_sep ? ticks : other->ticks;
        uint64_t verification = separate_sep ? other->ticks : ticks;
        if (sep < verification && verification - sep <= timing->max_delta) order |= QCOM_MACOS_LOG_SEP_BEFORE;
        if (sep > verification && sep - verification <= timing->max_delta) order |= QCOM_MACOS_LOG_SEP_AFTER;
    }
    // add_event enforces the same limit before visiting each row at most once.
    timing->events[timing->count++] = (struct timed_event){ticks, slot, separate_sep};
    return order;
}

static enum qcom_macos_log_status add_event(struct qcom_macos_bootlog_summary *s, NSDictionary *row,
                                    struct log_timing *timing) {
    NSString *message = row[@"eventMessage"];
    if (!same_uuid(row[@"bootUUID"], s->boot_uuid) ||
        !same_uuid(row[@"processImageUUID"], QCOM_MACOS_ACTIVATION_UUID) ||
        ![row[@"processImagePath"] isEqual:@"/usr/libexec/mobileactivationd"] ||
        ![row[@"eventType"] isEqual:@"logEvent"] || ![message isKindOfClass:NSString.class] ||
        !valid_number(row[@"processID"], 2, QCOM_MACOS_SUMMARY_PID_MAX)) return QCOM_MACOS_LOG_INVALID;
    if (s->events == QCOM_MACOS_SUMMARY_MAX_EVENTS) return QCOM_MACOS_LOG_LIMIT;
    ++s->events;
    unsigned pid = [row[@"processID"] unsignedIntValue];
    unsigned index = 0;
    while (index < s->count && s->observations[index].pid != pid) ++index;
    if (index == QCOM_MACOS_SUMMARY_CAPACITY) return QCOM_MACOS_LOG_LIMIT;
    if (index == s->count) {
        s->observations[index].pid = pid;
        ++s->count;
    }
    // 26C5035r uses different wording for the activation-state check and the
    // subsequent fault. Only a single event can establish the reported cause.
    struct qcom_macos_log_observation *item = &s->observations[index];
    unsigned detail = 0;
    if ([message containsString:@"Failed to validate OIC"]) detail |= QCOM_MACOS_LOG_OIC;
    if ([message containsString:@"Unexpected OIC/UCRT verification failure:"]) detail |= QCOM_MACOS_LOG_OIC_UCRT;
    bool sep = [message containsString:@"SEP communication"];
    unsigned category = 1;
    if (detail) {
        category = sep ? 3 : 2;
        if ([message containsString:@"<private>"] || [message containsString:@"<redacted>"])
            detail |= QCOM_MACOS_LOG_REDACTED;
    } else if (sep) {
        detail = QCOM_MACOS_LOG_SEPARATE_SEP;
    }
    if (detail)
        detail |= event_order(timing, index, detail == QCOM_MACOS_LOG_SEPARATE_SEP, row[@"machTimestamp"]);
    item->detail |= detail;
    if (category > item->category) item->category = category;
    return QCOM_MACOS_LOG_OK;
}

static enum qcom_macos_log_status parse_output(struct qcom_macos_bootlog_summary *s, NSData *data) {
    if (data.length > OutputLimit) return QCOM_MACOS_LOG_LIMIT;
    if (!data.length) return QCOM_MACOS_LOG_INVALID;
    struct log_timing timing = {0};
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase) == KERN_SUCCESS && timebase.numer && timebase.denom)
        timing.max_delta = 250ULL * NSEC_PER_MSEC * timebase.denom / timebase.numer;
    const uint8_t *p = data.bytes, *end = p + data.length;
    while (p < end) {
        @autoreleasepool {
            const uint8_t *newline = memchr(p, '\n', (size_t)(end - p));
            if (!newline) return QCOM_MACOS_LOG_INVALID;
            if (newline - p > LineLimit) return QCOM_MACOS_LOG_LIMIT;
            NSData *line = [NSData dataWithBytes:p length:(NSUInteger)(newline - p)];
            p = newline + 1;
            NSDictionary *row = [NSJSONSerialization JSONObjectWithData:line options:0 error:nil];
            if (![row isKindOfClass:NSDictionary.class]) return QCOM_MACOS_LOG_INVALID;
            // A matching footer distinguishes a completed empty query from an interrupted one.
            if (row[@"finished"]) {
                if (p != end || row[@"eventType"] || !valid_number(row[@"finished"], 1, 1) ||
                    !valid_number(row[@"count"], s->events, s->events)) return QCOM_MACOS_LOG_INVALID;
                return QCOM_MACOS_LOG_OK;
            }
            enum qcom_macos_log_status result = add_event(s, row, &timing);
            if (result != QCOM_MACOS_LOG_OK) return result;
        }
    }
    return QCOM_MACOS_LOG_INVALID;
}

static pid_t start_query(char *const arguments[], NSPipe *pipe) {
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return -1;
    int input = pipe.fileHandleForReading.fileDescriptor;
    int output = pipe.fileHandleForWriting.fileDescriptor;
    char *const env[] = {"PATH=/usr/bin:/bin", "LC_ALL=C", NULL};
    pid_t child = -1;
    bool started = !posix_spawn_file_actions_addclose(&actions, input) &&
        !posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO) &&
        !posix_spawn_file_actions_addclose(&actions, output) &&
        !posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0) &&
        !posix_spawn(&child, arguments[0], &actions, NULL, arguments, env);
    posix_spawn_file_actions_destroy(&actions);
    [pipe.fileHandleForWriting closeFile];
    return started ? child : -1;
}

// Return zero only while this process still owns the unreaped child.
static pid_t poll_exit(pid_t child, int *status, uint64_t deadline) {
    do {
        pid_t result = waitpid(child, status, WNOHANG);
        if (result > 0 || (result < 0 && errno != EINTR)) return result;
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) break;
        usleep(10000);
    } while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline);
    return 0;
}

static enum qcom_macos_log_status collect(struct qcom_macos_bootlog_summary *s, char *const arguments[], uint64_t budget_ns) {
    uint64_t deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + budget_ns;
    NSPipe *pipe = [NSPipe pipe];
    if (!pipe) return QCOM_MACOS_LOG_TOOL_ERROR;
    pid_t child = start_query(arguments, pipe);
    if (child <= 0) return QCOM_MACOS_LOG_TOOL_ERROR;
    NSMutableData *data = [NSMutableData data];
    struct pollfd input = {.fd = pipe.fileHandleForReading.fileDescriptor, .events = POLLIN};
    enum qcom_macos_log_status result = QCOM_MACOS_LOG_TIMEOUT;
    bool eof = false;
    for (;;) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        if (now >= deadline) break;
        uint64_t remaining_ms = (deadline - now + NSEC_PER_MSEC - 1) / NSEC_PER_MSEC;
        int ready = poll(&input, 1, remaining_ms < 100 ? (int)remaining_ms : 100);
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) break;
        if (!ready || (ready < 0 && errno == EINTR)) continue;
        if (ready < 0 || (input.revents & (POLLERR | POLLNVAL))) {
            result = QCOM_MACOS_LOG_TOOL_ERROR;
            break;
        }
        uint8_t chunk[16384];
        ssize_t n = read(input.fd, chunk, sizeof chunk);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            result = QCOM_MACOS_LOG_TOOL_ERROR;
            break;
        }
        if (!n) {
            eof = true;
            break;
        }
        if (data.length + (size_t)n > OutputLimit) {
            result = QCOM_MACOS_LOG_LIMIT;
            break;
        }
        [data appendBytes:chunk length:(NSUInteger)n];
    }
    [pipe.fileHandleForReading closeFile];
    int status = 0;
    pid_t exited = poll_exit(child, &status, eof ? deadline : 0);
    if (exited == 0) {
        kill(child, SIGTERM);
        if (!poll_exit(child, &status, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 100 * NSEC_PER_MSEC)) {
            kill(child, SIGKILL);
            poll_exit(child, &status, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + 250 * NSEC_PER_MSEC);
        }
    } else if (eof && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < deadline) {
        if (exited != child || !WIFEXITED(status) || WEXITSTATUS(status)) return QCOM_MACOS_LOG_TOOL_ERROR;
        result = parse_output(s, data);
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= deadline) result = QCOM_MACOS_LOG_TIMEOUT;
    }
    if (result != QCOM_MACOS_LOG_OK) {
        s->events = s->count = 0;
        memset(s->observations, 0, sizeof s->observations);
    }
    return result;
}

static uint32_t directory_error(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return (uint32_t)errno;
    return S_ISDIR(st.st_mode) ? 0 : ENOTDIR;
}

static bool trial_arguments(const char *args) {
    NSString *line = [NSString stringWithUTF8String:args];
    NSMutableDictionary *options = [NSMutableDictionary dictionary];
    for (NSString *word in [line componentsSeparatedByString:@" "]) {
        NSRange split = [word rangeOfString:@"="];
        if (!word.length) continue;
        NSString *name = split.location == NSNotFound ? word : [word substringToIndex:split.location];
        if (options[name]) return false;
        options[name] = split.location == NSNotFound ? @"" : [word substringFromIndex:NSMaxRange(split)];
    }
    return [options[@"q8b-ram"] isEqual:@"1"] && [options[@"data-persist"] isEqual:@"0"] &&
        [options[@"q8b-uart"] isEqual:@"1"] && [options[@"boot-ui-trace"] isEqual:@"1"] &&
        [options[@"exc-name"] isEqual:@"mobileactivationd"];
}

static bool publish(const struct qcom_macos_bootlog_summary *s) {
    const char temporary[] = QCOM_MACOS_SUMMARY_PATH ".tmp";
    int fd = open(temporary, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool complete = write(fd, s, sizeof *s) == sizeof *s;
    if (close(fd) == 0 && complete && renamex_np(temporary, QCOM_MACOS_SUMMARY_PATH, RENAME_EXCL) == 0)
        return true;
    unlink(temporary);
    return false;
}

int main(void) {
    @autoreleasepool {
        struct qcom_macos_bootlog_summary s = {.version = QCOM_MACOS_SUMMARY_VERSION};
        char args[2048] = {0};
        size_t size = sizeof args - 1;
        if (sysctlbyname("kern.bootargs", args, &size, NULL, 0) || !trial_arguments(args)) return 1;
        size = sizeof s.boot_uuid;
        uuid_t uuid;
        if (sysctlbyname("kern.bootsessionuuid", s.boot_uuid, &size, NULL, 0) ||
            size != sizeof s.boot_uuid || s.boot_uuid[36] || uuid_parse(s.boot_uuid, uuid) ||
            uuid_is_null(uuid)) return 1;

        // Let the original service start and logd flush its early events.
        while (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < 120 * NSEC_PER_SEC) sleep(1);
        s.hardware_error = directory_error("/System/Volumes/Hardware");
        s.activation_error = directory_error("/System/Volumes/Hardware/MobileActivation");
        s.factory_error = directory_error("/System/Volumes/Hardware/FactoryData");
        char *const command[] = {
            "/usr/bin/log", "show", "--last", "boot", "--style", "ndjson", "--info",
            "--no-pager", "--no-backtrace", "--predicate",
            "processImagePath == '/usr/libexec/mobileactivationd' AND type == logEvent", NULL
        };
        s.status = collect(&s, command, 12 * NSEC_PER_SEC);
        return publish(&s) ? 0 : 1;
    }
}
