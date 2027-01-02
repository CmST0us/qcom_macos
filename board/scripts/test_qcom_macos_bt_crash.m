// SPDX-License-Identifier: MIT
// Standalone ARC test. Replace both board entry points before importing the
// implementation. All file operations are relative to a fresh fixture directory.
#import <Foundation/Foundation.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

static int fixture, gate_error, open_error;
static unsigned directories, opened;
static uint64_t ready = 10000, ticks = 50000, advance;
static bool change_during_read, slow_read;
static const time_t wall = 1800000000;

static int offline_sysctl(const char *name, void *value, size_t *size, void *input, size_t length)
{
    assert(!strcmp(name, "kern.q8b_bt_handoff") && !input && !length && *size == sizeof ready);
    if (gate_error) {
        errno = gate_error;
        return -1;
    }
    memcpy(value, &ready, sizeof ready);
    return 0;
}

static int offline_directory(const char *path, int flags)
{
    assert(!strcmp(path, "/Library/Logs/DiagnosticReports"));
    assert(flags == (O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC));
    ++directories;
    return openat(fixture, ".", flags);
}

static int offline_report(int dir, const char *name, int flags)
{
    assert(flags == (O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
    assert(!strchr(name, '/'));
    ++opened;
    if (open_error) {
        errno = open_error;
        return -1;
    }
    return openat(dir, name, flags);
}

static uint64_t offline_clock(clockid_t clock)
{
    assert(clock == CLOCK_UPTIME_RAW);
    ticks += advance;
    return ticks * NSEC_PER_MSEC;
}

static ssize_t offline_read(int fd, void *bytes, size_t length, off_t offset)
{
    ssize_t n = pread(fd, bytes, length, offset);
    if (change_during_read) {
        struct timespec times[2] = {{wall, 0}, {wall, 0}};
        assert(!futimens(fd, times));
    }
    if (slow_read) ticks += 1000;
    return n;
}

#define sysctlbyname offline_sysctl
#define open offline_directory
#define openat offline_report
#define pread offline_read
#define clock_gettime_nsec_np offline_clock
#define time(unused) wall
#import "../runtime/qcom_macos_bt_crash.m"
#undef time
#undef clock_gettime_nsec_np
#undef pread
#undef openat
#undef open
#undef sysctlbyname

static NSData *ips(NSDictionary *meta, NSDictionary *report)
{
    NSMutableData *data = [[NSJSONSerialization dataWithJSONObject:meta options:0 error:NULL] mutableCopy];
    [data appendBytes:"\r\n" length:2];
    [data appendData:[NSJSONSerialization dataWithJSONObject:report options:NSJSONWritingPrettyPrinted error:NULL]];
    return data;
}

static NSDictionary *symbol(NSString *s)
{
    return @{@"imageIndex": @0, @"imageOffset": @777, @"symbol": s};
}

static NSDictionary *site(unsigned offset)
{
    return @{@"imageIndex": @1, @"imageOffset": @(offset)};
}

static NSMutableDictionary *report(void)
{
    return [@{
        @"procName": @"bluetoothd", @"pid": @42, @"procPath": @"synthetic/bluetoothd",
        @"usedImages": @[
            @{@"name": @"framework", @"size": @4096},
            @{@"name": @"bluetoothd", @"path": @"synthetic/bluetoothd", @"source": @"P",
              @"size": @4096, @"base": @4294967296},
            @{@"name": @"bluetoothd", @"path": @"synthetic/bluetoothd", @"source": @"A", @"size": @4096},
            @{@"name": @"bluetoothd", @"path": @"different/bluetoothd", @"size": @4096}
        ],
        @"faultingThread": @5,
        @"threads": @[
            @{@"frames": @[symbol(@"mach_msg2_trap"), symbol(@"mach_msg_overwrite"),
                           symbol(@"IOConnectCallMethod"), symbol(@"IOUSBHostPipe::io"), site(12), site(20)]},
            @{@"frames": @[symbol(@"_xpc_connection_send_message_with_reply_sync"), site(24)]},
            @{@"frames": @[symbol(@"__psynch_mutexwait"), symbol(@"_pthread_mutex_firstfit_lock_slow"),
                           symbol(@"BTCalibration"), site(28)]},
            @{@"frames": @[symbol(@"semaphore_wait_trap"), site(32)]},
            @{@"frames": @[symbol(@"xpc_connection_send_message_with_reply"), symbol(@"pthread_mutex_unlock")],
              @"name": @"USBDevice", @"queue": @"Calibration", @"threadState": @{@"pc": @99999}},
            @{@"frames": @[symbol(@"abort"), site(36), site(40), site(44), site(48), site(52)]}
        ]
    } mutableCopy];
}

static void check_parser(NSDictionary *meta)
{
    struct qcom_macos_bt_crash s;
    NSMutableDictionary *r = report();
    assert(parse_ips(ips(meta, r), 41, &s) == -ENOENT);
    assert(parse_ips(ips(@{@"bug_type": @"288"}, r), 42, &s) == -ENOENT);
    assert(parse_ips(ips(@{@"bug_type": @"309", @"name": @"other"}, r), 42, &s) == -ENOENT);
    assert(parse_ips([@"{\"bug_type\":\"309\"}\n{" dataUsingEncoding:NSUTF8StringEncoding], 42, &s) == -EBADMSG);
    assert(parse_ips([NSJSONSerialization dataWithJSONObject:r options:0 error:NULL], 42, &s) == -EBADMSG);
    r[@"procName"] = @"bluetoothd-helper";
    assert(parse_ips(ips(meta, r), 42, &s) == -ENOENT);
    r[@"procName"] = @"bluetoothd";
    for (id bad in @[@"42", @42.1, @4294967338ULL, @(-1), NSNull.null]) {
        r[@"pid"] = bad;
        assert(parse_ips(ips(meta, r), 42, &s) == -ENOENT);
    }
    r[@"pid"] = @YES;
    assert(parse_ips(ips(meta, r), 1, &s) == -ENOENT);
    r[@"pid"] = @42;
    [r removeObjectForKey:@"faultingThread"];
    r[@"threads"] = @[@{@"triggered": @YES, @"frames": @[
        @{@"imageIndex": @YES, @"imageOffset": @1}, @{@"imageIndex": @42, @"imageOffset": @2},
        @{@"imageIndex": @2, @"imageOffset": @3}, @{@"imageIndex": @3, @"imageOffset": @4},
        @{@"imageIndex": @1, @"imageOffset": @4294967320ULL}, @{@"imageIndex": @1, @"imageOffset": @"6"},
        @{@"imageIndex": @1, @"imageOffset": @(-1)}, site(4096), site(4095)
    ]}];
    assert(!parse_ips(ips(meta, r), 42, &s));
    assert(s.samples == 1 && s.sample[0].flags == QCOM_MACOS_BT_CRASH_TRIGGERED);
    assert(s.sample[0].count == 1 && s.sample[0].offsets[0] == 4095);

    NSMutableArray *threads = [NSMutableArray array];
    for (unsigned i = 0; i < 10; ++i)
        [threads addObject:@{@"frames": @[symbol(@"__ulock_wait"), site(4 * i)]}];
    for (unsigned i = 0; i < 8; ++i)
        [threads addObject:@{@"frames": @[symbol(@"_os_unfair_lock_lock_slow"), site(80 + 4 * i)]}];
    [threads addObject:@{@"frames": @[symbol(@"_xpc_pipe_routine"), site(128)]}];
    [threads addObject:@{@"triggered": @YES, @"frames": @[site(88)]}];
    r[@"threads"] = threads;
    assert(!parse_ips(ips(meta, r), 42, &s));
    assert(s.samples == QCOM_MACOS_BT_CRASH_SAMPLES && s.threads == 20 && s.wait == 10 && s.lock == 8);
    assert(s.sample[0].flags == QCOM_MACOS_BT_CRASH_TRIGGERED && s.sample[1].flags == QCOM_MACOS_BT_CRASH_LOCK);
    assert(s.xpc_sync == 1 && s.sample[2].flags == QCOM_MACOS_BT_CRASH_XPC_SYNC);
    [threads addObject:@{@"frames": @[NSNull.null]}];
    assert(parse_ips(ips(meta, r), 42, &s) == -EBADMSG);
    while (threads.count <= max_threads) [threads addObject:@{@"frames": @[]}];
    assert(parse_ips(ips(meta, r), 42, &s) == -E2BIG);
}

static void install(const char *name, NSData *data, int age)
{
    int fd = openat(fixture, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0);
    if (data) assert(write(fd, data.bytes, data.length) == (ssize_t)data.length);
    else assert(!ftruncate(fd, max_bytes + 1));
    struct timespec times[2] = {{wall - age, 0}, {wall - age, 0}};
    assert(!futimens(fd, times));
    assert(!close(fd));
}

static void expect_error(pid_t pid, int error)
{
    struct qcom_macos_bt_crash s, empty = {0};
    memset(&s, 0xff, sizeof s);
    assert(qcom_macos_bt_crash_summary(pid, &s) == -error);
    assert(!memcmp(&s, &empty, sizeof s));
}

static void check_directory(NSData *data)
{
    assert(qcom_macos_bt_crash_summary(42, NULL) == -EINVAL);
    expect_error(0, EINVAL);
    gate_error = EPERM;
    expect_error(42, EPERM);
    gate_error = 0;
    ready = 0;
    expect_error(42, EAGAIN);
    ready = 10000;
    assert(!directories);

    install("other.ips", data, 0);
    install("bluetoothd-a.ips.tmp", data, 0);
    install("bluetoothd-old.ips", data, 41);
    install("bluetoothd-future.ips", data, -1);
    assert(!symlinkat("other.ips", fixture, "bluetoothd-link.ips"));
    assert(!linkat(fixture, "other.ips", fixture, "bluetoothd-hard.ips", 0));
    assert(!mkfifoat(fixture, "bluetoothd-pipe.ips", 0600));
    expect_error(42, ENOENT);
    install("bluetoothd-big.ips", nil, 0);
    expect_error(42, EFBIG);
    assert(!opened);
    assert(!unlinkat(fixture, "bluetoothd-big.ips", 0));
    install("bluetoothd-test.ips", data, 1);
    open_error = EACCES;
    expect_error(42, EACCES);
    open_error = 0;
    expect_error(43, ENOENT);
    change_during_read = true;
    expect_error(42, EAGAIN);
    change_during_read = false;
    slow_read = true;
    expect_error(42, ETIMEDOUT);
    slow_read = false;
    struct qcom_macos_bt_crash s, expected = {
        .threads = 6, .usb = 1, .xpc_sync = 1, .lock = 1, .calibration = 1, .io = 1, .wait = 2,
        .samples = 5, .sample = {
            {QCOM_MACOS_BT_CRASH_TRIGGERED, 4, {36, 40, 44, 48}},
            {QCOM_MACOS_BT_CRASH_USB | QCOM_MACOS_BT_CRASH_IO | QCOM_MACOS_BT_CRASH_WAIT, 2, {12, 20}},
            {QCOM_MACOS_BT_CRASH_XPC_SYNC, 1, {24}},
            {QCOM_MACOS_BT_CRASH_LOCK | QCOM_MACOS_BT_CRASH_CALIBRATION, 1, {28}},
            {QCOM_MACOS_BT_CRASH_WAIT, 1, {32}}
        }
    };
    assert(!qcom_macos_bt_crash_summary(42, &s) && !memcmp(&s, &expected, sizeof s));
    advance = budget_ms;
    expect_error(42, ETIMEDOUT);
    advance = 0;
    for (NSString *name in @[@"other.ips", @"bluetoothd-a.ips.tmp", @"bluetoothd-old.ips",
                             @"bluetoothd-future.ips", @"bluetoothd-link.ips", @"bluetoothd-hard.ips",
                             @"bluetoothd-pipe.ips", @"bluetoothd-test.ips"])
        assert(!unlinkat(fixture, name.UTF8String, 0));
    opened = 0;
    for (int i = 0; i <= max_reports; ++i)
        install([NSString stringWithFormat:@"bluetoothd-%d.ips", i].UTF8String, data, 0);
    expect_error(43, ENOENT);
    assert(opened == max_reports);
    for (int i = 0; i <= max_reports; ++i)
        assert(!unlinkat(fixture, [NSString stringWithFormat:@"bluetoothd-%d.ips", i].UTF8String, 0));
}

int main(void)
{
    @autoreleasepool {
        NSDictionary *meta = @{@"bug_type": @"309", @"name": @"bluetoothd"};
        check_parser(meta);
        char path[PATH_MAX];
        int n = snprintf(path, sizeof path, "%s/q8b-bt-ips.XXXXXX", getenv("TMPDIR") ?: ".");
        assert(n > 0 && (size_t)n < sizeof path && mkdtemp(path));
        fixture = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        assert(fixture >= 0);
        check_directory(ips(meta, report()));
        assert(!close(fixture) && !rmdir(path));
        puts("PASS Q8B bluetoothd synthetic IPS");
    }
    return 0;
}
