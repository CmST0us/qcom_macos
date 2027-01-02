// SPDX-License-Identifier: MIT
// Build this translation unit alone with ARC, Foundation and CoreFoundation.
// CoreWLAN, SystemConfiguration and registry operations use offline fixtures.
#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <IOKit/IOKitLib.h>
#include <assert.h>
#include <dispatch/dispatch.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum stall_point { no_stall, stall_enumeration, stall_scan, stall_active, stall_services };
enum sc_failure { sc_available, no_preferences, no_current, no_services };

static struct fixture {
    uint64_t now, cancel_at, resume_at;
    volatile sig_atomic_t cancel;
    bool late, off, unavailable, empty, replaced, throw_once;
    bool inactive, throw_active;
    CFTypeRef transport_tag;
    enum stall_point stall;
    enum sc_failure failure;
    unsigned calls, objects, ids, reads, scans, notes;
    unsigned active_reads, preferences, service_notes;
    char service_line[201];
    char lines[12][201];
} sim;
static NSArray *ports, *services;
static dispatch_semaphore_t entered, resume, finished;
static void (^after_sample)(void), (^during_services)(void);
static NSSet *(^scan_reply)(NSError **);

// Cache and scan results implement only count. Reading individual entries
// would send an unrecognized selector and fail the test.
@interface Counts : NSObject
@property NSUInteger count;
@end
@implementation Counts
@end

static NSSet *counts(NSUInteger count)
{
    Counts *results = [Counts new];
    results.count = count;
    return (NSSet *)results;
}

static void sync_wait(dispatch_semaphore_t sem)
{
    assert(!dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC)));
}

@interface OfflineInterface : NSObject
@property(copy) NSString *interfaceName;
@end
@implementation OfflineInterface
- (BOOL)serviceActive
{
    assert([self.interfaceName isEqualToString:@"en17"]);
    assert(sim.notes && strstr(sim.lines[sim.notes - 1], "cw=1 ") && !sim.active_reads);
    ++sim.active_reads;
    if (sim.throw_active)
        @throw [NSException exceptionWithName:@"fixture" reason:@"private" userInfo:nil];
    if (sim.stall == stall_active) {
        dispatch_semaphore_signal(entered);
        sync_wait(resume);
    }
    return !sim.inactive;
}
- (BOOL)powerOn
{
    assert([self.interfaceName isEqualToString:@"en17"]);
    ++sim.reads;
    return !sim.off;
}
- (NSSet *)supportedWLANChannels
{
    assert([self.interfaceName isEqualToString:@"en17"]);
    ++sim.reads;
    return sim.unavailable ? nil : [NSSet setWithObjects:@1, @2, nil];
}
- (NSSet *)cachedScanResults
{
    assert([self.interfaceName isEqualToString:@"en17"]);
    ++sim.reads;
    return sim.unavailable ? nil : counts(sim.empty ? 0 : 7);
}
- (NSSet *)scanForNetworksWithName:(NSString *)name error:(NSError **)error
{
    assert([self.interfaceName isEqualToString:@"en17"] && !sim.off && !name && error && !*error);
    assert(sim.notes && strstr(sim.lines[sim.notes - 1], " matches=1 power=1 "));
    ++sim.scans;
    assert(sim.scans <= 2);
    if (sim.stall == stall_scan) {
        dispatch_semaphore_signal(entered);
        sync_wait(resume);
    }
    return scan_reply ? scan_reply(error) : counts(3);
}
@end

static SCPreferencesRef preferences(CFAllocatorRef allocator, CFStringRef name, CFStringRef prefs_id)
{
    assert(!allocator && name && !prefs_id && !sim.preferences);
    ++sim.preferences;
    return sim.failure == no_preferences ? NULL : (SCPreferencesRef)CFRetain(CFSTR("prefs"));
}

static SCNetworkSetRef current_set(SCPreferencesRef prefs)
{
    assert(CFEqual(prefs, CFSTR("prefs")) && sim.failure != no_preferences);
    return sim.failure == no_current ? NULL : (SCNetworkSetRef)CFRetain(CFSTR("current"));
}

static CFArrayRef copy_services(SCNetworkSetRef current)
{
    assert(CFEqual(current, CFSTR("current")) && sim.failure != no_current);
    if (sim.stall == stall_services) {
        dispatch_semaphore_signal(entered);
        sync_wait(resume);
    }
    if (during_services) during_services();
    return sim.failure == no_services ? NULL : (__bridge_retained CFArrayRef)services;
}

static SCNetworkInterfaceRef service_interface(SCNetworkServiceRef service)
{
    assert(sim.stall != stall_services);
    return (__bridge id)service == NSNull.null ? NULL : (SCNetworkInterfaceRef)service;
}

static CFStringRef interface_type(SCNetworkInterfaceRef interface)
{
    assert(interface);
    return (__bridge CFStringRef)((__bridge NSDictionary *)interface)[@"type"];
}

static CFStringRef bsd_name(SCNetworkInterfaceRef interface)
{
    assert(interface);
    return (__bridge CFStringRef)((__bridge NSDictionary *)interface)[@"bsd"];
}

static Boolean service_enabled(SCNetworkServiceRef service)
{
    NSDictionary *row = (__bridge NSDictionary *)service;
    assert([row[@"type"] isEqual:@"IEEE80211"] && [row[@"bsd"] isEqual:@"en17"]);
    return [row[@"enabled"] boolValue];
}

@interface OfflineClient : NSObject
@end
@implementation OfflineClient
+ (instancetype)sharedWiFiClient { return [self new]; }
- (NSArray *)interfaces
{
    ++sim.calls;
    if (sim.throw_once) {
        sim.throw_once = false;
        @throw [NSException exceptionWithName:@"fixture" reason:@"private" userInfo:nil];
    }
    if (sim.stall == stall_enumeration) {
        dispatch_semaphore_signal(entered);
        sync_wait(resume);
    }
    return sim.late && sim.calls == 1 ? @[] : ports;
}
@end

static CFMutableDictionaryRef by_name(mach_port_t port, uint32_t options, const char *name)
{
    assert(port == MACH_PORT_NULL && !options);
    assert(!strcmp(name, "en0") || !strcmp(name, "en17"));
    return (__bridge_retained CFMutableDictionaryRef)
        [@{@"service": @(!strcmp(name, "en17") ? 17 : 1)} mutableCopy];
}

static io_service_t lookup(mach_port_t port, CFDictionaryRef matching)
{
    assert(port == MACH_PORT_NULL);
    NSDictionary *match = CFBridgingRelease(matching);
    ++sim.objects;
    return [match[@"service"] unsignedIntValue];
}

static CFTypeRef transport(io_service_t service, const char *plane, CFStringRef key,
                           CFAllocatorRef allocator, IOOptionBits options)
{
    assert(!strcmp(plane, kIOServicePlane) && CFEqual(key, CFSTR("QcomMacosTransport")));
    assert(!allocator && options == (kIORegistryIterateParents | kIORegistryIterateRecursively));
    CFTypeRef tag = service == 17 ? sim.transport_tag : CFSTR("MT7925-PCIe-other");
    return tag ? CFRetain(tag) : NULL;
}

static kern_return_t registry_id(io_service_t service, uint64_t *value)
{
    assert(service == 17);
    ++sim.ids;
    *value = sim.replaced && sim.ids > 1 ? 202 : 101;
    return KERN_SUCCESS;
}

static kern_return_t release_service(io_service_t service)
{
    assert(service && sim.objects);
    --sim.objects;
    return KERN_SUCCESS;
}

static uint64_t now_ns(clockid_t clock)
{
    assert(clock == CLOCK_UPTIME_RAW);
    return sim.now;
}

static void submit(dispatch_queue_t queue, dispatch_block_t work)
{
    bool service_request = sim.notes && !sim.active_reads;
    bool stall = sim.stall == stall_enumeration ||
                 (sim.stall == stall_scan && sim.active_reads) ||
                 ((sim.stall == stall_active || sim.stall == stall_services) && service_request);
    if (!stall) {
        work();
        return;
    }
    dispatch_async(queue, ^{
        work();
        dispatch_semaphore_signal(finished);
    });
    sync_wait(entered);
}

static long advance(dispatch_semaphore_t sem, uint64_t interval)
{
    assert(interval && interval <= 100 * NSEC_PER_MSEC);
    if (!dispatch_semaphore_wait(sem, DISPATCH_TIME_NOW)) return 0;
    sim.now += interval;
    if (sim.resume_at && sim.now == sim.resume_at) {
        assert(sim.scans == 1 && !sim.service_notes);
        dispatch_semaphore_signal(resume);
        sync_wait(finished);
    }
    if (sim.cancel_at && sim.now >= sim.cancel_at) sim.cancel = 1;
    return 1;
}

#define CWWiFiClient OfflineClient
#define CWInterface OfflineInterface
#define SCPreferencesCreate preferences
#define SCNetworkSetCopyCurrent current_set
#define SCNetworkSetCopyServices copy_services
#define SCNetworkServiceGetInterface service_interface
#define SCNetworkInterfaceGetInterfaceType interface_type
#define SCNetworkInterfaceGetBSDName bsd_name
#define SCNetworkServiceGetEnabled service_enabled
#define kSCNetworkInterfaceTypeIEEE80211 CFSTR("IEEE80211")
#define kIOMainPortDefault MACH_PORT_NULL
#define IOBSDNameMatching by_name
#define IOServiceGetMatchingService lookup
#define IORegistryEntrySearchCFProperty transport
#define IORegistryEntryGetRegistryEntryID registry_id
#define IOObjectRelease release_service
#define clock_gettime_nsec_np now_ns
#define dispatch_async submit
#define dispatch_time(base, delta) (delta)
#define dispatch_semaphore_wait advance
#import "../runtime/qcom_macos_radio_cw.m"

void qcom_macos_radio_note(const char *format, ...)
{
    assert(sim.notes < sizeof sim.lines / sizeof sim.lines[0] && !sim.cancel && !sim.objects);
    bool service = !strncmp(format, "[q8b-net] service=", 18);
    char *line = service ? sim.service_line : sim.lines[sim.notes++];
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line, sizeof sim.lines[0], format, args);
    va_end(args);
    assert(length > 0 && length <= 200);
    for (int i = 0; i < length; ++i) assert(line[i] >= ' ' && line[i] <= '~');
    if (service) {
        assert(sim.active_reads == 1 && sim.preferences == 1 && !sim.service_notes);
        if (sim.resume_at) assert(sim.now == sim.resume_at);
        ++sim.service_notes;
        unsigned active, ok, ieee, enabled;
        int end = 0;
        assert(sscanf(line, "[q8b-net] service=1 active=%u sc_ok=%u ieee=%u enabled=%u%n",
                      &active, &ok, &ieee, &enabled, &end) == 4);
        assert(end == length && active <= 1 && ok <= 1 && enabled <= ieee && (ok || !ieee));
    } else if (!strncmp(line, "[q8b-net] cw=", 13)) {
        if (after_sample) after_sample();
    } else {
        unsigned attempt, count;
        long rc;
        int end = 0;
        assert(sscanf(line, "[q8b-net] scan=%u rc=%ld count=%u%n", &attempt, &rc, &count, &end) == 3);
        assert(end == length && attempt == sim.scans && (!rc || !count));
    }
}

static OfflineInterface *port(NSString *name)
{
    OfflineInterface *item = [OfflineInterface new];
    item.interfaceName = name;
    return item;
}

static void reset(NSArray *interfaces)
{
    assert(!sim.objects);
    sim = (struct fixture){ .now = 90 * NSEC_PER_SEC, .transport_tag = CFSTR("MT7925-PCIe") };
    ports = interfaces;
    services = @[];
    after_sample = nil;
    during_services = nil;
    scan_reply = nil;
}

static void check_wifi_transport(CFStringRef tag)
{
    OfflineInterface *radio = port(@"en17");
    reset(@[radio]);
    sim.transport_tag = tag;
    qcom_macos_radio_cw(&sim.cancel, 106);
    assert(sim.notes == 3 && sim.scans == 1 && sim.reads == 7 && sim.ids == 9);
    assert(sim.service_notes == 1);
    assert(strstr(sim.lines[0], "cw=1 ") && !strcmp(sim.lines[0], sim.lines[2]));

    reset(@[radio]);
    sim.transport_tag = tag;
    qcom_macos_wifi_scan_commission(&sim.cancel, 121);
    assert(sim.scans == 2 && sim.notes == 5 && sim.service_notes == 1);
    assert(!strcmp(sim.lines[1], "[q8b-net] scan=1 rc=0 count=3"));
    assert(!strcmp(sim.lines[3], "[q8b-net] scan=2 rc=0 count=3"));

    reset(@[radio]);
    sim.transport_tag = tag;
    sim.replaced = true;
    qcom_macos_radio_cw(&sim.cancel, 91);
    assert(!sim.active_reads && !sim.service_notes);
    assert(!sim.scans && sim.reads == 3 && strstr(sim.lines[0], "cw=0 enum_ok=1 interfaces=1 matches=1 "
                                                 "power=0 channels_ok=0 channels=0 cache_ok=0 cached=0"));
}

static void check_reply(NSSet *(^reply)(NSError **), long rc, unsigned count)
{
    reset(@[port(@"en17")]);
    scan_reply = reply;
    qcom_macos_radio_cw(&sim.cancel, 91);
    char expected[80];
    snprintf(expected, sizeof expected, "[q8b-net] scan=1 rc=%ld count=%u", rc, count);
    assert(sim.scans == 1 && sim.notes == 2 && !strcmp(sim.lines[1], expected));
}

static void check_services(void)
{
    OfflineInterface *radio = port(@"en17");
    reset(@[port(@"en0"), radio]);
    services = @[
        NSNull.null, @{}, @{@"type": @"IEEE80211"},
        @{@"type": @"Ethernet", @"bsd": @"en17", @"enabled": @YES},
        @{@"type": @"IEEE80211", @"bsd": @"en0", @"enabled": @YES},
        @{@"type": @"IEEE80211", @"bsd": @"en17x", @"enabled": @YES},
        @{@"type": @"IEEE80211", @"bsd": @"en17", @"enabled": @NO},
        @{@"type": @"IEEE80211", @"bsd": @"en17", @"enabled": @YES}
    ];
    sim.late = sim.inactive = sim.empty = true;
    qcom_macos_radio_cw(&sim.cancel, 136);
    assert(sim.service_notes == 1 && sim.notes == 6 && sim.scans == 2);
    assert(!strcmp(sim.service_line, "[q8b-net] service=1 active=0 sc_ok=1 ieee=2 enabled=1"));

    reset(@[radio]);
    sim.off = true;
    qcom_macos_radio_cw(&sim.cancel, 106);
    assert(sim.service_notes == 1 && !sim.scans);
    assert(!strcmp(sim.service_line, "[q8b-net] service=1 active=1 sc_ok=1 ieee=0 enabled=0"));

    for (enum sc_failure failure = no_preferences; failure <= no_services; ++failure) {
        reset(@[radio]);
        sim.failure = failure;
        qcom_macos_radio_cw(&sim.cancel, 106);
        assert(sim.service_notes == 1 && sim.scans == 1);
        assert(!strcmp(sim.service_line, "[q8b-net] service=1 active=1 sc_ok=0 ieee=0 enabled=0"));
    }

    reset(@[radio]);
    sim.throw_active = true;
    qcom_macos_radio_cw(&sim.cancel, 106);
    assert(sim.active_reads == 1 && !sim.preferences && !sim.service_notes && sim.scans == 1);

    reset(@[radio]);
    during_services = ^{ sim.replaced = true; };
    qcom_macos_radio_cw(&sim.cancel, 91);
    assert(sim.preferences == 1 && !sim.service_notes && !sim.scans);

    reset(@[radio]);
    during_services = ^{ radio.interfaceName = @"en0"; };
    qcom_macos_radio_cw(&sim.cancel, 91);
    assert(sim.preferences == 1 && !sim.service_notes && !sim.scans);
}

// A stalled framework call may return after its caller has gone away.
static void prepare_stall(enum stall_point point)
{
    reset(@[port(@"en17")]);
    sim.stall = point;
    services = @[@{@"type": @"IEEE80211", @"bsd": @"en17", @"enabled": @YES}];
    entered = dispatch_semaphore_create(0);
    resume = dispatch_semaphore_create(0);
    finished = dispatch_semaphore_create(0);
}

static void check_delayed_service(void)
{
    prepare_stall(stall_active);
    sim.resume_at = sim.now + 300 * NSEC_PER_MSEC;
    after_sample = ^{
        if (sim.notes > 1) assert(sim.now == 105 * NSEC_PER_SEC);
    };
    qcom_macos_radio_cw(&sim.cancel, 106);
    assert(sim.notes == 3 && sim.scans == 1 && sim.service_notes == 1);
    assert(!strcmp(sim.service_line, "[q8b-net] service=1 active=1 sc_ok=1 ieee=1 enabled=1"));
}

static void check_stall(enum stall_point point, bool cancel)
{
    prepare_stall(point);
    bool service_stalled = point == stall_active || point == stall_services;
    sim.empty = service_stalled;
    if (cancel) sim.cancel_at = sim.now + 100 * NSEC_PER_MSEC;
    unsigned deadline = service_stalled ? 106 : 91;
    qcom_macos_radio_cw(&sim.cancel, deadline);
    assert(sim.now == (cancel ? sim.cancel_at : deadline * NSEC_PER_SEC));
    unsigned ids = sim.ids;
    dispatch_semaphore_signal(resume);
    sync_wait(finished);
    assert(sim.ids == ids && !sim.objects);
    if (service_stalled) {
        assert(sim.active_reads == 1 && sim.preferences == (point == stall_services));
        assert(!sim.service_notes && sim.scans == (cancel ? 1u : 2u) && sim.notes == sim.scans * 2);
    } else if (point == stall_scan) {
        assert(sim.service_notes == 1);
        assert(sim.scans == 1 && sim.notes == 1 && strstr(sim.lines[0], "cw=1 "));
    } else {
        assert(sim.calls == 1 && !sim.notes && !sim.ids && !sim.reads && !sim.scans);
    }
}

int main(void)
{
    @autoreleasepool {
        OfflineInterface *radio = port(@"en17");
        reset(@[radio]);
        qcom_macos_radio_cw(NULL, 100);
        qcom_macos_radio_cw(&sim.cancel, 90);
        sim.cancel = 1;
        qcom_macos_radio_cw(&sim.cancel, 100);
        assert(!sim.calls && !sim.notes);

        reset(nil);
        sim.now -= 1;
        qcom_macos_radio_cw(&sim.cancel, 90);
        assert(sim.now == 90 * NSEC_PER_SEC && sim.notes == 1);
        assert(!sim.active_reads && !sim.service_notes);
        assert(!strcmp(sim.lines[0], "[q8b-net] cw=0 enum_ok=0 interfaces=0 matches=0 power=0 "
                       "channels_ok=0 channels=0 cache_ok=0 cached=0"));

        reset(@[port(@"en0"), port(nil), port(@"en17\0truncated"), radio]);
        sim.late = true;
        qcom_macos_radio_cw(&sim.cancel, 106);
        assert(sim.now == 106 * NSEC_PER_SEC && sim.notes == 3 && sim.scans == 1);
        assert(!strcmp(sim.lines[0], "[q8b-net] cw=0 enum_ok=1 interfaces=0 matches=0 power=0 "
                       "channels_ok=0 channels=0 cache_ok=0 cached=0"));
        assert(!strcmp(sim.lines[1], "[q8b-net] cw=1 enum_ok=1 interfaces=4 matches=1 power=1 "
                       "channels_ok=1 channels=2 cache_ok=1 cached=7"));
        assert(!strcmp(sim.lines[2], "[q8b-net] scan=1 rc=0 count=3"));

        reset(@[radio]);
        sim.throw_once = true;
        qcom_macos_radio_cw(&sim.cancel, 106);
        assert(sim.scans == 1 && sim.notes == 3 && strstr(sim.lines[0], "cw=0 enum_ok=0 "));
        assert(!strcmp(sim.lines[2], "[q8b-net] scan=1 rc=0 count=3"));

        check_wifi_transport(CFSTR("MT7925-PCIe"));
        check_wifi_transport(CFSTR("AX210-PCIe"));
        const CFTypeRef rejected[] = {
            CFSTR("MT7925-PCIe-other"), CFSTR("AX210-PCIe-other"), CFSTR("AX211-PCIe"),
            CFSTR("TC9563-0"), kCFBooleanTrue, NULL
        };
        for (size_t i = 0; i < sizeof rejected / sizeof rejected[0]; ++i) {
            reset(@[radio]);
            sim.transport_tag = rejected[i];
            qcom_macos_radio_cw(&sim.cancel, 91);
            assert(!sim.ids && !sim.reads && !sim.scans && !sim.active_reads && !sim.service_notes);
            assert(sim.notes == 1 && strstr(sim.lines[0], "cw=0 enum_ok=1 interfaces=1 matches=0 power=0"));
        }

        reset(@[radio, radio]);
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.active_reads && !sim.service_notes);
        assert(!sim.reads && !sim.scans && strstr(sim.lines[0], "cw=0 enum_ok=1 interfaces=2 matches=2 power=0"));

        reset(@[radio]);
        sim.off = sim.unavailable = true;
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.scans && strstr(sim.lines[0], "cw=1 enum_ok=1 interfaces=1 matches=1 power=0 "
                                    "channels_ok=0 channels=0 cache_ok=0 cached=0"));

        // The first powered observation triggers a scan regardless of cache
        // contents. Only a later, confirmed empty cache permits one retry.
        reset(@[radio]);
        sim.empty = true;
        qcom_macos_radio_cw(&sim.cancel, 211);
        assert(sim.notes == 11 && sim.scans == 2);
        assert(!strcmp(sim.lines[1], "[q8b-net] scan=1 rc=0 count=3"));
        assert(!strcmp(sim.lines[3], "[q8b-net] scan=2 rc=0 count=3"));
        assert(!strcmp(sim.lines[0], sim.lines[2]) && !strcmp(sim.lines[0], sim.lines[10]));

        reset(@[radio]);
        sim.empty = true;
        scan_reply = ^NSSet *(NSError **error) {
            *error = [NSError errorWithDomain:@"fixture" code:-3900 userInfo:nil];
            return nil;
        };
        qcom_macos_radio_cw(&sim.cancel, 121);
        assert(sim.scans == 2 && sim.notes == 5);
        assert(!strcmp(sim.lines[1], "[q8b-net] scan=1 rc=-3900 count=0"));
        assert(!strcmp(sim.lines[3], "[q8b-net] scan=2 rc=-3900 count=0"));

        reset(@[radio]);
        sim.unavailable = true;
        qcom_macos_radio_cw(&sim.cancel, 121);
        assert(sim.scans == 1 && sim.notes == 4 && strstr(sim.lines[2], "cache_ok=0 cached=0"));

        reset(@[radio]);
        sim.off = true;
        after_sample = ^{ sim.off = false; };
        qcom_macos_radio_cw(&sim.cancel, 106);
        assert(sim.scans == 1 && sim.notes == 3 && strstr(sim.lines[2], "scan=1 rc=0 count=3"));

        // Changes between the passive report and the request invalidate it.
        reset(@[radio]);
        after_sample = ^{ sim.off = true; };
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.scans && sim.notes == 1);

        reset(@[radio]);
        after_sample = ^{ ports = @[radio, radio]; };
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.scans && sim.notes == 1);

        reset(@[radio]);
        after_sample = ^{ sim.replaced = true; };
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.active_reads && !sim.service_notes);
        assert(!sim.scans && sim.notes == 1);

        check_reply(^NSSet *(NSError **error) {
            *error = [NSError errorWithDomain:@"fixture" code:42 userInfo:nil];
            return counts(5);
        }, 42, 0);
        check_reply(^NSSet *(NSError **error) {
            *error = [NSError errorWithDomain:@"fixture" code:0 userInfo:nil];
            return nil;
        }, -EIO, 0);
        check_reply(^NSSet *(__unused NSError **error) { return nil; }, -EIO, 0);
        check_reply(^NSSet *(__unused NSError **error) { return counts(0); }, 0, 0);
        check_reply(^NSSet *(__unused NSError **error) {
            @throw [NSException exceptionWithName:@"fixture" reason:@"private" userInfo:nil];
        }, -EFAULT, 0);

        reset(@[radio]);
        sim.empty = true;
        scan_reply = ^NSSet *(__unused NSError **error) {
            sim.replaced = true;
            return counts(5);
        };
        qcom_macos_radio_cw(&sim.cancel, 121);
        char stale[80];
        snprintf(stale, sizeof stale, "[q8b-net] scan=1 rc=%d count=0", -ESTALE);
        assert(sim.scans == 1 && sim.notes == 4 && !strcmp(sim.lines[1], stale));

        reset(@[radio]);
        after_sample = ^{ sim.cancel = 1; };
        qcom_macos_radio_cw(&sim.cancel, 91);
        assert(!sim.active_reads && !sim.service_notes);
        assert(sim.calls == 1 && !sim.scans && sim.notes == 1);

        reset(@[radio]);
        sim.empty = true;
        sim.cancel_at = sim.now + 200 * NSEC_PER_MSEC;
        qcom_macos_radio_cw(&sim.cancel, 120);
        assert(sim.now == sim.cancel_at && sim.notes == 2 && strstr(sim.lines[0], "cache_ok=1 cached=0"));

        check_services();
        check_delayed_service();
        check_stall(stall_enumeration, false);
        check_stall(stall_enumeration, true);
        check_stall(stall_scan, false);
        check_stall(stall_scan, true);
        check_stall(stall_active, false);
        check_stall(stall_active, true);
        check_stall(stall_services, false);
        check_stall(stall_services, true);
        puts("PASS offline CoreWLAN matching, services, anonymous scans, retry, errors, cancellation and deadline");
    }
    return 0;
}
