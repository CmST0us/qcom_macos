// SPDX-License-Identifier: MIT
#import <Foundation/Foundation.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "qcom_macos_bt_crash.h"

enum {
    max_entries = 256, max_reports = 8, max_bytes = 2 * 1024 * 1024,
    max_age = 120, budget_ms = 500, max_threads = 256, max_frames = 128
};

// JSON booleans, fractions and strings must never alias an index or PID.
static uint64_t integer(id value)
{
    if (![value isKindOfClass:NSNumber.class] ||
        CFGetTypeID((__bridge CFTypeRef)value) != CFNumberGetTypeID() ||
        CFNumberIsFloatType((__bridge CFNumberRef)value)) return UINT64_MAX;
    return [value unsignedLongLongValue];
}

// Only frame symbols contribute evidence. A generic Mach or IOKit call
// alone does not identify the transport or a synchronous XPC transaction.
static unsigned symbol_flags(NSString *s)
{
    if (![s isKindOfClass:NSString.class] || !s.length || s.length > 1024) return 0;
    unsigned flags = 0;
    if ([s containsString:@"IOUSB"] || [s containsString:@"USBDevice"] ||
        [s containsString:@"USBInterface"] || [s containsString:@"USBTransport"] ||
        [s containsString:@"bm3_usb"] || [s containsString:@"DeviceRequestTO"])
        flags |= QCOM_MACOS_BT_CRASH_USB;
    if ([s containsString:@"xpc_connection_send_message_with_reply_sync"] ||
        [s containsString:@"xpc_session_send_message_with_reply_sync"] ||
        [s hasSuffix:@"xpc_pipe_routine"] || [s hasSuffix:@"xpc_pipe_routine_with_flags"])
        flags |= QCOM_MACOS_BT_CRASH_XPC_SYNC;
    if ([s containsString:@"psynch_mutexwait"] || [s containsString:@"pthread_mutex_lock"] ||
        [s containsString:@"pthread_mutex_firstfit_lock"] || [s containsString:@"pthread_mutex_fairshare_lock"] ||
        [s containsString:@"os_unfair_lock_lock"] || [s containsString:@"psynch_rw_rdlock"] ||
        [s containsString:@"psynch_rw_wrlock"] || [s containsString:@"pthread_rwlock_rdlock"] ||
        [s containsString:@"pthread_rwlock_wrlock"] ||
        [s containsString:@"mutex::lock()"])
        flags |= QCOM_MACOS_BT_CRASH_LOCK;
    if ([s rangeOfString:@"calibrat" options:NSCaseInsensitiveSearch].location != NSNotFound)
        flags |= QCOM_MACOS_BT_CRASH_CALIBRATION;
    if ([s containsString:@"IOConnectCall"] || [s containsString:@"io_connect_method"] ||
        [s containsString:@"IOServiceWait"] || [s containsString:@"io_service_wait"])
        flags |= QCOM_MACOS_BT_CRASH_IO;
    if ([s containsString:@"mach_msg"] || [s containsString:@"semaphore_wait"] ||
        [s containsString:@"semaphore_timedwait"] || [s containsString:@"ulock_wait"] ||
        [s containsString:@"psynch_cvwait"] || [s containsString:@"pthread_cond_wait"] ||
        [s containsString:@"dispatch_group_wait"] || [s containsString:@"DISPATCH_WAIT_FOR_QUEUE"] ||
        [s containsString:@"dispatch_sync_f_slow"] || [s containsString:@"semwait_signal"])
        flags |= QCOM_MACOS_BT_CRASH_WAIT;
    return flags;
}

static unsigned priority(unsigned flags)
{
    if (flags & QCOM_MACOS_BT_CRASH_TRIGGERED) return 3;
    if (flags & (QCOM_MACOS_BT_CRASH_USB | QCOM_MACOS_BT_CRASH_XPC_SYNC | QCOM_MACOS_BT_CRASH_LOCK |
                 QCOM_MACOS_BT_CRASH_CALIBRATION | QCOM_MACOS_BT_CRASH_IO)) return 2;
    return flags & QCOM_MACOS_BT_CRASH_WAIT ? 1 : 0;
}

static void record_thread(struct qcom_macos_bt_crash *out, struct qcom_macos_bt_crash_sample stack)
{
    ++out->threads;
    out->usb += !!(stack.flags & QCOM_MACOS_BT_CRASH_USB);
    out->xpc_sync += !!(stack.flags & QCOM_MACOS_BT_CRASH_XPC_SYNC);
    out->lock += !!(stack.flags & QCOM_MACOS_BT_CRASH_LOCK);
    out->calibration += !!(stack.flags & QCOM_MACOS_BT_CRASH_CALIBRATION);
    out->io += !!(stack.flags & QCOM_MACOS_BT_CRASH_IO);
    out->wait += !!(stack.flags & QCOM_MACOS_BT_CRASH_WAIT);

    // Keep the faulting stack and distinct, specific waits ahead of idle loops.
    if (!stack.count && !stack.flags) return;
    unsigned at = 0, rank = priority(stack.flags);
    while (at < out->samples && priority(out->sample[at].flags) >= rank) {
        struct qcom_macos_bt_crash_sample *prior = &out->sample[at];
        if (rank >= 2 && prior->flags == stack.flags) {
            if (stack.count > prior->count) *prior = stack;
            return;
        }
        if (!memcmp(prior, &stack, sizeof stack)) return;
        ++at;
    }
    if (at == QCOM_MACOS_BT_CRASH_SAMPLES) return;
    if (out->samples < QCOM_MACOS_BT_CRASH_SAMPLES) ++out->samples;
    for (unsigned i = out->samples - 1; i > at; --i) out->sample[i] = out->sample[i - 1];
    out->sample[at] = stack;
}

static int parse_ips(NSData *data, pid_t pid, struct qcom_macos_bt_crash *out)
{
    // Xcode crash IPS: one metadata line, then the possibly multiline report.
    const uint8_t *bytes = data.bytes;
    const uint8_t *end = memchr(bytes, '\n', MIN(data.length, 16384u));
    if (!end) return -EBADMSG;
    NSUInteger split = end - bytes + 1;
    NSData *line = [data subdataWithRange:NSMakeRange(0, split)];
    id meta = [NSJSONSerialization JSONObjectWithData:line options:0 error:NULL];
    if (![meta isKindOfClass:NSDictionary.class]) return -EBADMSG;
    if (![meta[@"bug_type"] isEqual:@"309"] ||
        (meta[@"name"] && ![meta[@"name"] isEqual:@"bluetoothd"]) ||
        (meta[@"app_name"] && ![meta[@"app_name"] isEqual:@"bluetoothd"])) return -ENOENT;
    NSData *body = [data subdataWithRange:NSMakeRange(split, data.length - split)];
    id report = [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL];
    if (![report isKindOfClass:NSDictionary.class]) return -EBADMSG;
    if (![report[@"procName"] isEqual:@"bluetoothd"] || integer(report[@"pid"]) != (uint64_t)pid)
        return -ENOENT;

    NSArray *threads = report[@"threads"], *images = report[@"usedImages"];
    if (![threads isKindOfClass:NSArray.class] || !threads.count ||
        ![images isKindOfClass:NSArray.class]) return -EBADMSG;
    if (threads.count > max_threads || images.count > 4096) return -E2BIG;
    uint64_t fault = integer(report[@"faultingThread"]);
    struct qcom_macos_bt_crash result = {0};
    for (id thread in threads) {
        if (![thread isKindOfClass:NSDictionary.class]) return -EBADMSG;
        NSArray *frames = thread[@"frames"];
        if (![frames isKindOfClass:NSArray.class]) return -EBADMSG;
        struct qcom_macos_bt_crash_sample stack = {0};
        if (result.threads == fault || thread[@"triggered"] == (__bridge id)kCFBooleanTrue)
            stack.flags |= QCOM_MACOS_BT_CRASH_TRIGGERED;
        for (NSUInteger i = 0; i < MIN(frames.count, max_frames); ++i) {
            id frame = frames[i];
            if (![frame isKindOfClass:NSDictionary.class]) return -EBADMSG;
            stack.flags |= symbol_flags(frame[@"symbol"]);
            uint64_t index = integer(frame[@"imageIndex"]);
            if (index >= images.count || stack.count == QCOM_MACOS_BT_CRASH_OFFSETS) continue;
            id image = images[index];
            if (![image isKindOfClass:NSDictionary.class] || ![image[@"name"] isEqual:@"bluetoothd"] ||
                (image[@"source"] && ![image[@"source"] isEqual:@"P"]) ||
                (report[@"procPath"] && ![report[@"procPath"] isEqual:image[@"path"]])) continue;
            uint64_t size = integer(image[@"size"]), offset = integer(frame[@"imageOffset"]);
            if (size <= 64 * 1024 * 1024 && offset < size)
                stack.offsets[stack.count++] = (uint32_t)offset;
        }
        record_thread(&result, stack);
    }
    *out = result;
    return 0;
}

static int check_file(int fd, const struct stat *entry)
{
    struct stat st;
    if (fstat(fd, &st)) return -errno;
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_dev != entry->st_dev ||
        st.st_ino != entry->st_ino || st.st_size != entry->st_size ||
        st.st_mtime != entry->st_mtime || st.st_mtimespec.tv_nsec != entry->st_mtimespec.tv_nsec)
        return -EAGAIN;
    return 0;
}

static int read_report(int dir, const char *name, const struct stat *entry, pid_t pid,
                       struct qcom_macos_bt_crash *out)
{
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -errno;
    int rc = check_file(fd, entry);
    NSMutableData *data = nil;
    if (!rc) {
        data = [NSMutableData dataWithLength:(NSUInteger)entry->st_size];
        ssize_t n = pread(fd, data.mutableBytes, data.length, 0);
        if (n < 0) rc = -errno;
        else if (n != entry->st_size) rc = -EAGAIN;
        else rc = check_file(fd, entry);
    }
    close(fd);
    return rc ?: parse_ips(data, pid, out);
}

int qcom_macos_bt_crash_summary(pid_t pid, struct qcom_macos_bt_crash *out)
{
    if (!out) return -EINVAL;
    *out = (struct qcom_macos_bt_crash){0};
    if (pid <= 0) return -EINVAL;

    // The kernel's read-only handoff query checks the RAM trial and q8b-radio caller.
    uint64_t ready_ms = 0;
    size_t size = sizeof ready_ms;
    if (sysctlbyname("kern.q8b_bt_handoff", &ready_ms, &size, NULL, 0)) return -errno;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC;
    if (size != sizeof ready_ms || !ready_ms || ready_ms > start) return -EAGAIN;
    time_t now = time(NULL);
    if (now == (time_t)-1) return -errno;
    time_t earliest = now - (time_t)MIN(max_age, (start - ready_ms + 999) / 1000);
    int fd = open("/Library/Logs/DiagnosticReports", O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (fd < 0) return -errno;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        int rc = -errno;
        close(fd);
        return rc;
    }

    int rc = -ENOENT;
    unsigned reports = 0;
    for (unsigned i = 0; i < max_entries && reports < max_reports; ++i) {
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC - start >= budget_ms) {
            rc = -ETIMEDOUT;
            break;
        }
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) {
            if (errno) rc = -errno;
            break;
        }
        if (fnmatch("bluetoothd-?*.ips", entry->d_name, 0)) continue;
        struct stat st;
        if (fstatat(fd, entry->d_name, &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno != ENOENT) rc = -errno;
            continue;
        }
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_mtime < earliest || st.st_mtime > now)
            continue;
        if (st.st_size <= 0 || st.st_size > max_bytes) {
            rc = st.st_size ? -EFBIG : -EAGAIN;
            continue;
        }
        ++reports;
        @autoreleasepool {
            int status = read_report(fd, entry->d_name, &st, pid, out);
            if (status != -ENOENT) rc = status;
        }
        if (!rc || rc == -EACCES || rc == -EPERM) break;
    }
    closedir(dir);
    if (!rc && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC - start >= budget_ms) {
        *out = (struct qcom_macos_bt_crash){0};
        return -ETIMEDOUT;
    }
    return rc;
}
