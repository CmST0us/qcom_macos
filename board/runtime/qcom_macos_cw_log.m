// SPDX-License-Identifier: MIT
// Anonymous system-side observations for the Q8B CoreWLAN trial.
#include "qcom_macos_cw_log.h"
#import <Foundation/Foundation.h>
#import <OSLog/OSLog.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

extern void qcom_macos_radio_note(const char *, ...) __attribute__((format(printf, 1, 2)));

struct wifi_source {
    unsigned entries, denied, filtered;
};

struct log_counts {
    unsigned valid, capped, timeout, clocksyncd;
    struct wifi_source airportd, agent, wifid;
    unsigned attach, detach, flags, kevFailed, callback, bsdInit, bsdFailed, monitorFailed;
    unsigned registrationFailed, availability, available, unavailable, availabilityAction;
    unsigned coexWait, coexSent, coexFailed, scanWait, doneWait, liveChoice;
    unsigned up, down, powerPref, powerOn, powerOff, issuing, issued, powerFailed;
    unsigned scanDenied, entitlementDenied, powerDenied;
    unsigned request, perform, enter, live, ioctl, exit, done, early, scanTimeout, failed;
    unsigned query, daemon, family, cached, updated, empty, delayed, cancelled, noChannels;
    unsigned noInterface, unpowered, assoc, associated, assocFailed;
    unsigned state, stateError, xpc, interrupted, invalidated, xpcError;
    unsigned missing, lookup, manager, sync;
};

static uint64_t uptime_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static bool has(const char *message, const char *phrase)
{
    return strstr(message, phrase) != NULL;
}

// Only airportd reports these driver-side observations. A BSD init trace
// includes failures and does not by itself establish successful attachment.
static void count_airportd(struct log_counts *s, const char *m)
{
    s->attach += has(m, "kev_dl_if_attached");
    s->detach += has(m, "kev_dl_if_detached");
    s->flags += has(m, "kev_dl_sifflags");
    s->kevFailed += has(m, "siocskevfilt") && has(m, "failed");
    s->callback += has(m, "_bsd_80211_event_callback");
    s->bsdInit += has(m, "_bsddriver_init") || has(m, "bsd driver init");
    s->bsdFailed += has(m, "bsd driver init failed");
    s->monitorFailed += has(m, "event monitor initialization failed");

    // Use the event's own direction. The node flag and follow-up policy
    // decisions can be logged separately or disagree with that event.
    bool registration = has(m, "registration for");
    s->registrationFailed += registration && has(m, "failed") &&
                             (has(m, "driver availability") || has(m, "apple80211_m_driver_available"));
    bool report = has(m, "node:isdriveravailable=") && has(m, "(reason=");
    bool notification = has(m, "apple80211_m_driver_available") && !has(m, "waiting for");
    if (!registration && (report || notification)) {
        ++s->availability;
        s->available += has(m, "driver available (reason=");
        s->unavailable += has(m, "driver unavailable (reason=");
    }
    s->availabilityAction += has(m, "driver availability :") || has(m, "driver is now available, applying");
    s->coexWait += has(m, "deferring bt coex flags");
    s->coexSent += has(m, "sent bt coex flags");
    s->coexFailed += has(m, "failed to send bt coex flags");

    // Applying a preference may turn power either way. Keep the decision
    // separate from entering and returning from the power setter.
    s->up += has(m, "marked up, applying user power pref");
    s->down += has(m, "marked down, turning wi-fi off");
    s->powerPref += has(m, "applying user power pref") || has(m, "applying last user power pref");
    s->powerOn += has(m, "setting power on") || has(m, "set power on request received");
    s->powerOff += has(m, "setting power off") || has(m, "set power off request received");
    s->issuing += has(m, "issuing apple80211setpower");
    s->issued += has(m, "issued apple80211setpower");
    s->powerFailed += has(m, "set power failed on") || has(m, "failed to set power ") ||
                      has(m, "failed to set power,") || has(m, "failed to set wi-fi power,");
}

// Each field counts matching log entries. A request can produce many entries,
// and only the driver can confirm receipt of a scan ioctl.
static void count_scan(struct log_counts *s, const char *m)
{
    s->request += has(m, "scan request received") || has(m, "start scanning request received");
    s->perform += has(m, "perform scan for pid") || has(m, "scan for networks handler");
    bool scanBlock = has(m, "wifi_req_scan ");
    s->enter += scanBlock && has(m, "(enter)");
    s->liveChoice += has(m, "will not use the daemon cache (live scan)");
    s->live += has(m, "perform live scan (enter)") || has(m, "issuing live scan");
    s->ioctl += has(m, "apple80211_ioc_scan_req") || has(m, "scan ioctl") ||
                (has(m, "ioctl") && has(m, "scan request"));
    s->exit += scanBlock && has(m, "(exit)");

    // A wait for a completion, or a synthetic early completion, is separate
    // from a completion report. A reported completion may still carry an error.
    bool doneWait = has(m, "waiting for apple80211_m_scan_done");
    bool waiting = has(m, "waiting for scan") || doneWait;
    bool timeout = has(m, "scan timed out") || has(m, "scan request timed out") ||
                   has(m, "scan timeout fired") || has(m, "scan timeout expired") ||
                   !strcmp(m, "scan timeout") || (waiting && (has(m, "timed out") || has(m, "timeout waiting")));
    bool early = has(m, "early scan complete");
    s->scanWait += waiting && !timeout;
    s->doneWait += doneWait && !timeout;
    s->early += early;
    s->scanTimeout += timeout;
    s->done += !early && !waiting && !timeout && !has(m, "registration for") &&
               (has(m, "completed scan") || has(m, "scan complete") ||
                has(m, "scan done") || has(m, "apple80211_m_scan_done"));
    s->failed += has(m, "failed to perform wi-fi scan") || has(m, "failed to perform scan") ||
                 has(m, "scan failed") || has(m, "failed cache-assisted scan request");

    // A cache query, a decision to use it and a cached reply are distinct.
    s->query += has(m, "query scan cache request") || has(m, "query cached scan results");
    s->daemon += has(m, "will use the daemon cache");
    s->family += has(m, "will query the family scan cache");
    s->cached += has(m, "returning cached scan results") || has(m, "scan cache hit");
    s->updated += has(m, "updated scan cache");
    s->empty += has(m, "no scan results");
    s->delayed += has(m, "delaying scan") || has(m, "scan throttled");
    s->cancelled += has(m, "wifi_req_scan was canceled") || has(m, "scan cancelled") ||
                    has(m, "scan canceled") || has(m, "scan request removed");
    s->noChannels += has(m, "no channels were scanned");
}

static void count_wifi(struct log_counts *s, struct wifi_source *source, const char *m)
{
    if (source == &s->airportd) count_airportd(s, m);
    bool scan = has(m, "scan");
    if (scan) count_scan(s, m);
    if (has(m, "interface")) {
        s->noInterface += has(m, "no interface") || has(m, "no wi-fi interface") || has(m, "no wifi interface") ||
                          has(m, "could not find wi-fi interface") || has(m, "unable to find interface") ||
                          has(m, "interface not present") || has(m, "interface not found") ||
                          has(m, "interface name not present") || has(m, "invalid interface name") ||
                          has(m, "interfacecontext nil") || has(m, "null interface") ||
                          has(m, "could not create cwinterface") ||
                          has(m, "unable to determine the interface name");
    }
    s->unpowered += has(m, "interface not powered") || has(m, "scan not allowed, power is off");
    bool scanDenied = scan && (has(m, "scan not allowed") || has(m, "scan denied") ||
                               has(m, "scan request denied") || has(m, "scan rejected") ||
                               has(m, "scan request rejected") || has(m, "not authorized to scan"));
    bool entitlementDenied = (has(m, "is not entitled for") &&
                              (has(m, "will not allow request") || has(m, "will not register for event type"))) ||
                             (has(m, "will not accept new xpc connection") && has(m, "entitlement"));
    bool powerDenied = has(m, "failed authorization for setting wi-fi power");
    s->scanDenied += scanDenied;
    s->entitlementDenied += entitlementDenied;
    s->powerDenied += powerDenied;
    source->denied += scanDenied || entitlementDenied || powerDenied || has(m, "will not allow request") ||
                      has(m, "permission denied") || has(m, "operation not permitted");
    source->filtered += scan && has(m, "location services not authorized");
    if (has(m, "assoc") && !has(m, "disassoc")) {
        s->assoc += has(m, "assoc request received") || has(m, "will associate to") ||
                    has(m, "association request");
        s->associated += has(m, "successfully associated") || has(m, "association succeeded");
        s->assocFailed += has(m, "failed to associate") || has(m, "association failed") ||
                          has(m, "association timed out") || has(m, "association was denied") ||
                          has(m, "association not permitted");
    }
    if (has(m, "state")) {
        bool error = has(m, "invalid state") || has(m, "unexpected state") || has(m, "invalid transition") ||
                     has(m, "state machine failed") || has(m, "state transition failed");
        s->state += error || has(m, "state machine") || has(m, "statemachine") ||
                    has(m, "state transition") || has(m, "updated scanning state");
        s->stateError += error;
    }
    // A CWXPC method name alone says nothing about the connection.
    if (has(m, "xpc")) {
        bool interrupted = has(m, "interrupted xpc") || has(m, "xpc connection interrupted") ||
                           has(m, "xpc_error_connection_interrupted");
        bool invalidated = has(m, "invalidated xpc") || has(m, "xpc connection invalidated") ||
                           has(m, "xpc_error_connection_invalid");
        bool error = has(m, "xpc error") || has(m, "xpc connection failed") ||
                     has(m, "failed to wi-fi xpc subsystem") ||
                     has(m, "failed to create xpc connection") || has(m, "will not accept new xpc connection");
        s->xpc += interrupted || invalidated || error ||
                  has(m, "xpc connection") || has(m, "xpc client connection");
        s->interrupted += interrupted;
        s->invalidated += invalidated;
        s->xpcError += error;
    }
}

static void count_clock(struct log_counts *s, const char *m)
{
    s->missing += has(m, "clock appears to be missing") ||
                  has(m, "could not find class match for clock identifier");
    s->lookup += has(m, "clockwithclockidentifier unable to find service") ||
                 has(m, "failed to get persistent clock id") || has(m, "failed to get user clock");
    s->manager += has(m, "failed to get tsdclockmanager") || has(m, "failed to find gptp manager");
    s->sync += has(m, "failed to get timesync rate ratio and anchors") ||
               has(m, "timesync sync info: failed to get rate ratio and anchors");
}

static bool stopped(const atomic_bool *stop, uint64_t limit)
{
    return atomic_load(stop) || uptime_ns() >= limit;
}

static void read_log(struct log_counts *s, const atomic_bool *stop, uint64_t limit)
{
    if (stopped(stop, limit)) return;
    OSLogStore *store = [OSLogStore localStoreAndReturnError:nil];
    if (!store || stopped(stop, limit)) return;
    OSLogPosition *start = [store positionWithTimeIntervalSinceLatestBoot:0];
    if (!start || stopped(stop, limit)) return;
    NSPredicate *filter = [NSPredicate predicateWithFormat:
        @"process == 'airportd' OR process == 'WiFiAgent' OR process == 'wifid' OR process == 'clocksyncd'"];
    OSLogEnumerator *events = [store entriesEnumeratorWithOptions:0 position:start predicate:filter error:nil];
    if (!events || stopped(stop, limit)) return;
    NSTimeInterval snapshot = NSDate.date.timeIntervalSince1970;
    NSTimeInterval boot = snapshot - NSProcessInfo.processInfo.systemUptime;
    s->valid = 1;
    for (unsigned i = 0; i < 30000; ++i) {
        if (stopped(stop, limit)) return;
        @autoreleasepool {
            OSLogEntryLog *item = [events nextObject];
            if (!item || stopped(stop, limit)) return;
            if (![item isKindOfClass:OSLogEntryLog.class]) continue;
            NSTimeInterval date = item.date.timeIntervalSince1970;
            if (!(date >= boot && date <= snapshot)) continue;
            NSString *process = item.process;
            struct wifi_source *source = NULL;
            if ([process isEqual:@"airportd"]) source = &s->airportd;
            else if ([process isEqual:@"WiFiAgent"]) source = &s->agent;
            else if ([process isEqual:@"wifid"]) source = &s->wifid;
            else if ([process isEqual:@"clocksyncd"]) ++s->clocksyncd;
            else continue;
            if (source) ++source->entries;
            // Some emitters wrap the entire event in a single format argument.
            // Classify inside this pool and retain only the counters.
            const char *message = item.composedMessage.lowercaseString.UTF8String;
            if (!message) continue;
            if (source) count_wifi(s, source, message);
            else count_clock(s, message);
        }
    }
    s->capped = 1;
}

// OSLog can block even while opening the store. A late worker owns its
// counters and stop flag. Only the waiting thread uses cancel or reports.
static struct log_counts bounded(const volatile sig_atomic_t *cancel, uint64_t limit)
{
    __block atomic_bool stop = false;
    __block struct log_counts counts = {0};
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            @try {
                read_log(&counts, &stop, limit);
            } @catch (NSException *) {
                counts = (struct log_counts){0};
            }
        }
        dispatch_semaphore_signal(done);
    });
    while (!*cancel) {
        uint64_t now = uptime_ns();
        if (now >= limit) break;
        uint64_t slice = MIN(limit - now, 50 * NSEC_PER_MSEC);
        if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, slice))) {
            if (uptime_ns() < limit) return counts;
            break;
        }
    }
    atomic_store(&stop, true);
    return (struct log_counts){.timeout = 1};
}

void qcom_macos_cw_log(const volatile sig_atomic_t *cancel, unsigned deadline)
{
    // The helper runs once per boot. Re-entry must not queue another reader,
    // even if the first one is still blocked in OSLog after a timeout.
    static atomic_flag started = ATOMIC_FLAG_INIT;
    uint64_t end = (uint64_t)deadline * NSEC_PER_SEC;
    uint64_t now = uptime_ns();
    if (!cancel || *cancel || now >= end) return;
    if (atomic_flag_test_and_set(&started)) return;
    struct log_counts s = bounded(cancel, MIN(end, now + 4 * NSEC_PER_SEC));
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=log valid=%u capped=%u timeout=%u airportd=%u agent=%u wifid=%u clocksyncd=%u",
                   s.valid, s.capped, s.timeout, s.airportd.entries, s.agent.entries, s.wifid.entries, s.clocksyncd);
    if (!s.valid || *cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=scan request=%u perform=%u enter=%u live=%u ioctl=%u exit=%u "
                   "done=%u early=%u timeout=%u failed=%u",
                   s.request, s.perform, s.enter, s.live, s.ioctl, s.exit, s.done, s.early, s.scanTimeout, s.failed);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=cache query=%u daemon=%u family=%u cached=%u updated=%u empty=%u "
                   "delayed=%u cancelled=%u no_channels=%u",
                   s.query, s.daemon, s.family, s.cached, s.updated, s.empty, s.delayed, s.cancelled, s.noChannels);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=wifi no_if=%u unpowered=%u denied=%u filtered=%u assoc=%u assoc_ok=%u assoc_fail=%u",
                   s.noInterface, s.unpowered, s.airportd.denied + s.agent.denied + s.wifid.denied,
                   s.airportd.filtered + s.agent.filtered + s.wifid.filtered, s.assoc, s.associated, s.assocFailed);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=service state=%u state_error=%u xpc=%u interrupted=%u invalidated=%u xpc_error=%u",
                   s.state, s.stateError, s.xpc, s.interrupted, s.invalidated, s.xpcError);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=clock missing=%u lookup=%u manager=%u sync=%u",
                   s.missing, s.lookup, s.manager, s.sync);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=driver attach=%u detach=%u flags=%u kev_fail=%u callback=%u bsd_init=%u "
                   "bsd_fail=%u monitor_fail=%u reg_fail=%u event=%u available=%u unavailable=%u action=%u",
                   s.attach, s.detach, s.flags, s.kevFailed, s.callback, s.bsdInit, s.bsdFailed, s.monitorFailed,
                   s.registrationFailed, s.availability, s.available, s.unavailable, s.availabilityAction);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=decision coex_wait=%u coex_sent=%u coex_fail=%u scan_wait=%u done_wait=%u "
                   "live_choice=%u",
                   s.coexWait, s.coexSent, s.coexFailed, s.scanWait, s.doneWait, s.liveChoice);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=power up=%u down=%u pref=%u on=%u off=%u issuing=%u issued=%u failed=%u",
                   s.up, s.down, s.powerPref, s.powerOn, s.powerOff, s.issuing, s.issued, s.powerFailed);
    if (*cancel || uptime_ns() >= end) return;
    qcom_macos_radio_note("[q8b-net] diag=denied airportd=%u agent=%u wifid=%u scan=%u entitlement=%u power=%u "
                   "filtered_airportd=%u filtered_agent=%u filtered_wifid=%u",
                   s.airportd.denied, s.agent.denied, s.wifid.denied, s.scanDenied, s.entitlementDenied, s.powerDenied,
                   s.airportd.filtered, s.agent.filtered, s.wifid.filtered);
}
