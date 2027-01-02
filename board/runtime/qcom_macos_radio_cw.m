// SPDX-License-Identifier: MIT
// Anonymous CoreWLAN observations and bounded scans for the Q8B radio trial.
#include "qcom_macos_radio_cw.h"
#include "qcom_macos_radio_transport.h"
#import <Foundation/Foundation.h>
#import <CoreWLAN/CoreWLAN.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <IOKit/IOKitLib.h>
#include <dispatch/dispatch.h>
#include <errno.h>
#include <net/if.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

extern void qcom_macos_radio_note(const char *, ...) __attribute__((format(printf, 1, 2)));

struct cw_sample {
    unsigned visible, enum_ok, interfaces, matches, power;
    unsigned channels_ok, channels, cache_ok, cached;
    uint64_t identity;
    char bsd[IFNAMSIZ];
};

struct service_sample {
    atomic_bool ready;
    unsigned active, sc_ok, ieee, enabled;
};

struct scan_result {
    bool requested;
    NSInteger rc;
    unsigned count;
};

typedef bool (^cw_stopped)(void);

static uint64_t uptime_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

// The controller publishes the tag. Start at this CoreWLAN interface's BSD
// service and search only towards its providers in the IOService plane.
static uint64_t radio_id(NSString *name)
{
    char bsd[IFNAMSIZ];
    if (!name.length || ![name getCString:bsd maxLength:sizeof bsd encoding:NSASCIIStringEncoding] ||
        strlen(bsd) != name.length) return 0;
    CFMutableDictionaryRef match = IOBSDNameMatching(kIOMainPortDefault, 0, bsd);
    if (!match) return 0;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!service) return 0;

    uint64_t identity;
    CFTypeRef tag = IORegistryEntrySearchCFProperty(service, kIOServicePlane, CFSTR("QcomMacosTransport"),
        NULL, kIORegistryIterateRecursively | kIORegistryIterateParents);
    bool matched = qcom_macos_is_wifi_transport(tag) &&
                   IORegistryEntryGetRegistryEntryID(service, &identity) == KERN_SUCCESS;
    if (tag) CFRelease(tag);
    IOObjectRelease(service);
    return matched ? identity : 0;
}

static CWInterface *matched_interface(struct cw_sample *sample, cw_stopped stopped)
{
    if (stopped()) return nil;
    CWWiFiClient *client = [CWWiFiClient sharedWiFiClient];
    if (stopped()) return nil;
    NSArray<CWInterface *> *interfaces = [client interfaces];
    sample->enum_ok = interfaces != nil;
    sample->interfaces = (unsigned)MIN(interfaces.count, UINT32_MAX);
    CWInterface *target = nil;
    for (CWInterface *interface in interfaces) {
        if (stopped()) return nil;
        NSString *name = [interface.interfaceName copy];
        uint64_t candidate = radio_id(name);
        if (!candidate) continue;
        ++sample->matches;
        target = interface;
        sample->identity = candidate;
        if (![name getCString:sample->bsd maxLength:sizeof sample->bsd encoding:NSASCIIStringEncoding]) return nil;
    }
    return sample->matches == 1 && !stopped() ? target : nil;
}

static bool same_radio(const struct cw_sample *sample, CWInterface *target, cw_stopped stopped)
{
    if (stopped()) return false;
    NSString *name = [target.interfaceName copy];
    return [name isEqualToString:[NSString stringWithUTF8String:sample->bsd]] &&
           radio_id(name) == sample->identity && !stopped();
}

static CWInterface *observe(struct cw_sample *sample, cw_stopped stopped)
{
    CWInterface *target = matched_interface(sample, stopped);
    if (!target) return nil;
    BOOL power = [target powerOn];
    if (stopped()) return nil;
    NSSet *channels = [target supportedWLANChannels];
    if (stopped()) return nil;
    NSSet *cache = [target cachedScanResults];
    // A hot-plug can reuse the BSD name while CoreWLAN is answering.
    if (!same_radio(sample, target, stopped)) return nil;
    sample->visible = 1;
    sample->power = !!power;
    sample->channels_ok = channels != nil;
    sample->channels = (unsigned)MIN(channels.count, UINT32_MAX);
    sample->cache_ok = cache != nil;
    sample->cached = (unsigned)MIN(cache.count, UINT32_MAX);
    return target;
}

static void observe_service(const struct cw_sample *sample, CWInterface *target,
                            struct service_sample *result, cw_stopped stopped)
{
    if (!same_radio(sample, target, stopped)) return;
    result->active = !![target serviceActive];
    if (stopped()) return;

    SCPreferencesRef prefs = SCPreferencesCreate(NULL, CFSTR("QcomMacosRadio"), NULL);
    SCNetworkSetRef current = prefs && !stopped() ? SCNetworkSetCopyCurrent(prefs) : NULL;
    CFArrayRef services = current && !stopped() ? SCNetworkSetCopyServices(current) : NULL;
    if (current) CFRelease(current);
    if (prefs) CFRelease(prefs);
    if (services) {
        NSString *bsd = [NSString stringWithUTF8String:sample->bsd];
        result->sc_ok = 1;
        CFIndex count = CFArrayGetCount(services);
        for (CFIndex i = 0; i < count && !stopped(); ++i) {
            SCNetworkServiceRef service = CFArrayGetValueAtIndex(services, i);
            SCNetworkInterfaceRef interface = SCNetworkServiceGetInterface(service);
            if (!interface) continue;
            CFStringRef type = SCNetworkInterfaceGetInterfaceType(interface);
            if (!type || !CFEqual(type, kSCNetworkInterfaceTypeIEEE80211)) continue;
            CFStringRef name = SCNetworkInterfaceGetBSDName(interface);
            if (!name || !CFEqual(name, (__bridge CFStringRef)bsd)) continue;
            ++result->ieee;
            if (SCNetworkServiceGetEnabled(service)) ++result->enabled;
        }
        CFRelease(services);
    }
    if (same_radio(sample, target, stopped)) atomic_store(&result->ready, true);
}

static struct scan_result scan(uint64_t identity, cw_stopped stopped)
{
    struct scan_result result = {0};
    @try {
        // Recheck eligibility after publishing the observation. A scan may
        // block, so the caller must already have the passive counters.
        struct cw_sample current = {0};
        CWInterface *target = matched_interface(&current, stopped);
        if (!target || current.identity != identity || ![target powerOn] || stopped() ||
            radio_id(target.interfaceName) != identity || stopped()) return result;

        NSError *error = nil;
        result.requested = true;
        NSSet *networks = [target scanForNetworksWithName:nil error:&error];
        if (stopped()) return result;
        if (error || !networks) {
            result.rc = error.code ?: -EIO;
        } else {
            NSUInteger count = networks.count;
            if (stopped() || radio_id(target.interfaceName) != identity) result.rc = -ESTALE;
            else result.count = (unsigned)MIN(count, UINT32_MAX);
        }
    } @catch (NSException *) {
        result.rc = -EFAULT;
        result.count = 0;
    }
    return result;
}

static bool wait_until(dispatch_semaphore_t done, const volatile sig_atomic_t *cancel, uint64_t limit,
                       struct service_sample *service)
{
    while (!*cancel) {
        uint64_t now = uptime_ns();
        if (now >= limit) break;
        if (atomic_exchange(&service->ready, false)) {
            qcom_macos_radio_note("[q8b-net] service=1 active=%u sc_ok=%u ieee=%u enabled=%u",
                           service->active, service->sc_ok, service->ieee, service->enabled);
            continue;
        }
        uint64_t slice = MIN(limit - now, 100 * NSEC_PER_MSEC);
        if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, slice))) return true;
    }
    return false;
}

// Only the caller touches cancel or logs. A blocked request can outlive
// the caller, so it checks a block-owned flag and the absolute deadline.
static bool run_request(dispatch_semaphore_t done, const volatile sig_atomic_t *cancel,
                        uint64_t deadline, struct service_sample *service, dispatch_block_t request)
{
    if (*cancel || uptime_ns() >= deadline) return false;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            request();
        }
        dispatch_semaphore_signal(done);
    });
    return wait_until(done, cancel, deadline, service) && !*cancel && uptime_ns() < deadline;
}

static void monitor_scans(const volatile sig_atomic_t *cancel, unsigned seconds, bool commissioning)
{
    uint64_t deadline = (uint64_t)seconds * NSEC_PER_SEC;
    if (!cancel || *cancel || uptime_ns() >= deadline) return;

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block atomic_bool abandoned = false;
    cw_stopped stopped = ^bool { return atomic_load(&abandoned) || uptime_ns() >= deadline; };
    __block struct service_sample service = {0};
    bool service_started = false;
    unsigned attempts = 0;
    uint64_t scanned_id = 0;
    while (!*cancel && uptime_ns() < deadline) {
        __block struct cw_sample sample = {0};
        __block CWInterface *target = nil;
        if (!run_request(done, cancel, deadline, &service, ^{
            @try {
                target = observe(&sample, stopped);
            } @catch (NSException *) {
                sample = (struct cw_sample){0};
            }
        })) break;
        qcom_macos_radio_note("[q8b-net] cw=%u enum_ok=%u interfaces=%u matches=%u power=%u "
                       "channels_ok=%u channels=%u cache_ok=%u cached=%u",
                       sample.visible, sample.enum_ok, sample.interfaces, sample.matches, sample.power,
                       sample.channels_ok, sample.channels, sample.cache_ok, sample.cached);
        // Poll this independent result during the existing waits. Neither a
        // blocked scan nor a slow preferences query holds up the other.
        if (sample.visible && !service_started && !*cancel && !stopped()) {
            service_started = true;
            // Capture this generation by value. A late preferences reply
            // must not retain the next iteration's mutable sample.
            const struct cw_sample first = sample;
            CWInterface *interface = target;
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                @autoreleasepool {
                    @try {
                        observe_service(&first, interface, &service, stopped);
                    } @catch (NSException *) {
                        // Discard incomplete observations without logging exception details.
                    }
                }
            });
        }
        bool repeat = attempts == 1 && sample.identity == scanned_id &&
                      (commissioning || (sample.cache_ok && !sample.cached));
        if (sample.visible && sample.power && (!attempts || repeat)) {
            __block struct scan_result result;
            if (!run_request(done, cancel, deadline, &service, ^{
                result = scan(sample.identity, stopped);
            })) break;
            if (result.requested) {
                ++attempts;
                scanned_id = sample.identity;
                qcom_macos_radio_note("[q8b-net] scan=%u rc=%ld count=%u",
                               attempts, (long)result.rc, result.count);
            }
        }
        // The completion signal was consumed. Reuse the interruptible wait
        // between samples so late registration and power changes are visible.
        wait_until(done, cancel, MIN(deadline, uptime_ns() + 15 * NSEC_PER_SEC), &service);
    }
    atomic_store(&abandoned, true);
}

void qcom_macos_radio_cw(const volatile sig_atomic_t *cancel, unsigned seconds)
{
    monitor_scans(cancel, seconds, false);
}

void qcom_macos_wifi_scan_commission(const volatile sig_atomic_t *cancel, unsigned seconds)
{
    monitor_scans(cancel, seconds, true);
}
