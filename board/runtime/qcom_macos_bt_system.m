// SPDX-License-Identifier: MIT
// Hand a configured HCI controller back to the stock macOS system service.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#import <OSLog/OSLog.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>
#include "qcom_macos_btusb.h"
#include "qcom_macos_bt_crash.h"

extern void qcom_macos_radio_note(const char *, ...) __attribute__((format(printf, 1, 2)));

// IOBluetooth.framework exports on 26C5035r, as used by blueutil. These
// request the normal system preference. Only controller telemetry and real
// HCI replies can demonstrate successful power-up.
extern int IOBluetoothPreferencesAvailable(void);
extern int IOBluetoothPreferenceGetControllerPowerState(void);
extern void IOBluetoothPreferenceSetControllerPowerState(int state);

static uint64_t now_ms(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / NSEC_PER_MSEC;
}

// seconds is the absolute trial stop time on the uptime clock.
static uint64_t report_deadline(unsigned seconds)
{
    return seconds > 12 ? (uint64_t)(seconds - 12) * 1000 : 0;
}

static bool wait_until(dispatch_semaphore_t done, uint64_t limit, const volatile sig_atomic_t *cancel)
{
    while (!*cancel) {
        uint64_t now = now_ms();
        if (now >= limit) break;
        int64_t slice = MIN(limit - now, 50) * NSEC_PER_MSEC;
        if (!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, slice))) return true;
    }
    return false;
}

// IOKit, NSTask and OSLog can block in synchronous calls at boot. A late
// worker owns only its block storage. Only the caller reads cancel or reports.
static bool bounded(uint64_t limit, const volatile sig_atomic_t *cancel, void (^work)(const atomic_bool *))
{
    if (*cancel || now_ms() >= limit) return false;
    __block atomic_bool abandoned = false;
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        @autoreleasepool {
            if (!atomic_load(&abandoned) && now_ms() < limit) work(&abandoned);
        }
        dispatch_semaphore_signal(done);
    });
    if (wait_until(done, limit, cancel) && !*cancel && now_ms() < limit) return true;
    atomic_store(&abandoned, true);
    return false;
}

static id property(io_registry_entry_t item, CFStringRef key)
{
    return CFBridgingRelease(IORegistryEntryCreateCFProperty(item, key, kCFAllocatorDefault, 0));
}

static bool number(id value, uint32_t *out)
{
    if (!value || CFGetTypeID((__bridge CFTypeRef)value) != CFNumberGetTypeID()) return false;
    int64_t n;
    if (!CFNumberGetValue((__bridge CFNumberRef)value, kCFNumberSInt64Type, &n) ||
        n < 0 || n > UINT32_MAX) return false;
    *out = (uint32_t)n;
    return true;
}

static bool usb_id(io_registry_entry_t device, unsigned vendor, unsigned product)
{
    uint32_t vid, pid;
    return number(property(device, CFSTR("idVendor")), &vid) && vid == vendor &&
           number(property(device, CFSTR("idProduct")), &pid) && pid == product;
}

// Skip composite and hub drivers, never another device, port or controller.
static io_registry_entry_t usb_parent(io_registry_entry_t child, const char *wanted)
{
    io_registry_entry_t entry = child;
    for (unsigned i = 0; entry && i < 5; ++i) {
        io_registry_entry_t parent = IO_OBJECT_NULL;
        kern_return_t rc = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        if (entry != child) IOObjectRelease(entry);
        if (rc || !parent) return IO_OBJECT_NULL;
        entry = parent;
        if (IOObjectConformsTo(entry, wanted)) return entry;
        if (IOObjectConformsTo(entry, kIOUSBHostDeviceClassName) ||
            IOObjectConformsTo(entry, "AppleUSBHostPort") ||
            IOObjectConformsTo(entry, "AppleUSBXHCI")) break;
    }
    if (entry && entry != child) IOObjectRelease(entry);
    return IO_OBJECT_NULL;
}

static bool usb_number(id value, uint32_t *out)
{
    if (![value isKindOfClass:NSData.class]) return number(value, out);
    if ([value length] != sizeof *out) return false;
    [value getBytes:out length:sizeof *out];
    *out = CFSwapInt32LittleToHost(*out);
    return true;
}

static bool port_matches(io_registry_entry_t port, io_registry_entry_t device, unsigned expected,
                         uint32_t route)
{
    id value = property(port, CFSTR("usb-port-number")) ?: property(port, CFSTR("port"));
    uint32_t n;
    if (value) return usb_number(value, &n) && n == expected;
    // Some host ports expose only the route nibbles in the device location.
    return number(property(device, CFSTR(kUSBHostPropertyLocationID)), &n) && (n & 0xffffff) == route;
}

static bool board_port(io_registry_entry_t device, io_registry_entry_t port)
{
    if (!port || (!port_matches(port, device, 2, 0x320000) &&
                  !port_matches(port, device, 1, 0x310000))) return false;
    io_registry_entry_t hub = usb_parent(port, kIOUSBHostDeviceClassName);
    if (!hub) return false;
    io_registry_entry_t root = IO_OBJECT_NULL, controller = IO_OBJECT_NULL;
    if (usb_id(hub, 0x1a86, 0x8091)) root = usb_parent(hub, "AppleUSBHostPort");
    if (root && port_matches(root, hub, 3, 0x300000)) controller = usb_parent(root, "AppleUSBXHCI");
    if (controller) IOObjectRelease(controller);
    if (root) IOObjectRelease(root);
    IOObjectRelease(hub);
    return controller != IO_OBJECT_NULL;
}

enum {
    daemon_owner = 1, tool_owner = 2, usbd_owner = 4, proxy_owner = 8,
    composite_owner = 16, unknown_owner = 32,
    other_owner = usbd_owner | proxy_owner | composite_owner | unknown_owner
};

static unsigned owner(id value)
{
    if (![value isKindOfClass:NSString.class] || ![value length]) return 0;
    NSRange separator = [value rangeOfString:@", " options:NSBackwardsSearch];
    NSString *name = separator.location == NSNotFound ? value : [value substringFromIndex:NSMaxRange(separator)];
    if ([name isEqual:@"bluetoothd"]) return daemon_owner;
    if ([name isEqual:@"BlueTool"]) return tool_owner;
    if ([name isEqual:@"usbd"]) return usbd_owner;
    // Match the reported role, never infer its creator from a generic client class.
    if ([name isEqual:@"IOUSBHostDevice"] || [name isEqual:@"IOUSBHostDeviceAgent"] ||
        [name isEqual:@"IOUSBHostDeviceUserAgent"] || [name isEqual:@"IOUSBHostDeviceUserClient"] ||
        [name isEqual:@"AppleUSBHostDeviceUserClient"] || [name isEqual:@"AppleUSBHostFrameworkDeviceClient"])
        return proxy_owner;
    if ([name isEqual:@"AppleUSBHostCompositeDevice"] || [name isEqual:@"IOUSBHostCompositeDevice"] ||
        [name isEqual:@"AppleUSBCompositeDevice"] || [name isEqual:@"AppleUSBComposite"]) return composite_owner;
    return unknown_owner;
}

struct power_state {
    uint32_t current;
    bool known, belowMax;
};

static struct power_state power_state(io_registry_entry_t entry)
{
    struct power_state state = {0};
    NSDictionary *pm = property(entry, CFSTR("IOPowerManagement"));
    uint32_t max;
    if ([pm isKindOfClass:NSDictionary.class] && number(pm[@"CurrentPowerState"], &state.current)) {
        state.known = true;
        state.belowMax = number(pm[@"MaxPowerState"], &max) && state.current < max;
    }
    return state;
}

struct usb_claims {
    unsigned exclusive, clients;
    bool clientOnly;
};

struct usb_sample {
    bool present, interface;
    bool hciController, hciClient;
    bool sco, scoAltKnown, scoClaimsValid;
    uint32_t scoAlt;
    unsigned deviceOwners, interfaceOwners;
    struct usb_claims device, if0, if1;
    struct power_state devicePM, portPM;
    uint32_t status;
};

// The kernel heartbeat runs over the HCI user client, independently of
// the physical USB ownership. Inspect the actual service relationship.
static void observe_hci_client(struct usb_sample *sample)
{
    CFMutableDictionaryRef match = IOServiceMatching("IOBluetoothHCIController");
    if (!match) return;
    io_service_t controller = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!controller) return;
    sample->hciController = true;
    io_iterator_t children = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(controller, kIOServicePlane, &children) == KERN_SUCCESS && children) {
        for (io_service_t client; (client = IOIteratorNext(children)); ) {
            if (IOObjectConformsTo(client, "IOBluetoothHCIUserClient") &&
                (owner(property(client, CFSTR("IOUserClientCreator"))) & daemon_owner))
                sample->hciClient = true;
            IOObjectRelease(client);
        }
        IOObjectRelease(children);
    }
    IOObjectRelease(controller);
}

// Only the device level descends into interfaces. A direct IOUserClient
// indicates a connection even when no exclusive session is published.
static bool read_owners(io_registry_entry_t entry, struct usb_claims *claims, struct usb_sample *device)
{
    id exclusive = property(entry, CFSTR(kUSBHostPropertyExclusiveOwner));
    claims->exclusive = owner(exclusive);
    io_iterator_t children = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(entry, kIOServicePlane, &children) || !children) return false;
    bool valid = true;
    unsigned count = 0;
    for (io_registry_entry_t child; (child = IOIteratorNext(children)); ) {
        uint32_t index;
        if (++count > 64) valid = false;
        else if (IOObjectConformsTo(child, "IOUserClient")) {
            claims->clientOnly = !exclusive;
            claims->clients |= owner(property(child, CFSTR("IOUserClientCreator")));
        } else if (device && IOObjectConformsTo(child, kIOUSBHostInterfaceClassName) &&
                   number(property(child, CFSTR("bInterfaceNumber")), &index)) {
            if (index == 0) {
                valid = !device->interface && read_owners(child, &device->if0, NULL);
                device->interface = true;
            } else if (index == 1) {
                // A missing, duplicate or unstable IF1 must not invalidate the legacy sample.
                device->scoClaimsValid = !device->sco && read_owners(child, &device->if1, NULL);
                device->sco = true;
                device->scoAltKnown = number(property(child, CFSTR(kUSBHostInterfacePropertyAlternateSetting)),
                                             &device->scoAlt);
            }
        }
        IOObjectRelease(child);
        if (!valid) break;
    }
    valid = valid && IOIteratorIsValid(children);
    IOObjectRelease(children);
    if (device) {
        // Keep the device/IF0 unions used by takeover and the profiler.
        device->deviceOwners = claims->exclusive | claims->clients;
        device->interfaceOwners = device->if0.exclusive | device->if0.clients;
    }
    return valid;
}

static struct usb_sample usb_snapshot(void)
{
    struct usb_sample sample = {0};
    CFMutableDictionaryRef match = IOServiceMatching(kIOUSBHostDeviceClassName);
    if (!match) return sample;
    io_iterator_t devices = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &devices) || !devices) return sample;
    bool valid = true;
    for (io_service_t device; (device = IOIteratorNext(devices)); ) {
        io_registry_entry_t port = usb_parent(device, "AppleUSBHostPort");
        const bool card = usb_id(device, 0x0e8d, 0x7925) || usb_id(device, 0x8087, 0x0032);
        if (card && board_port(device, port)) {
            valid = !sample.present && read_owners(device, &sample.device, &sample);
            sample.present = true;
            sample.devicePM = power_state(device);
            sample.portPM = power_state(port);
            usb_number(property(port, CFSTR(kUSBHostPortPropertyStatus)), &sample.status);
        }
        if (port) IOObjectRelease(port);
        IOObjectRelease(device);
        if (!valid) break;
    }
    valid = valid && IOIteratorIsValid(devices);
    IOObjectRelease(devices);
    if (!valid) return (struct usb_sample){0};
    observe_hci_client(&sample);
    return sample;
}

struct power_counts {
    unsigned known, states[4], belowMax, changes, last;
};

static void count_power(struct power_counts *p, struct power_state state)
{
    if (!state.known) return;
    p->changes += p->known && p->last != state.current;
    p->last = state.current;
    ++p->known;
    if (state.current < 4) ++p->states[state.current];
    p->belowMax += state.belowMax;
}

// The 42 s window yields at most 51 samples. Even at UINT8_MAX the
// complete clients note occupies 253 bytes before the terminator.
struct role_counts {
    uint8_t daemon, tool, other, usbd, proxy, composite, unknown;
};

static void count_roles(struct role_counts *counts, unsigned roles)
{
    counts->daemon += !!(roles & daemon_owner);
    counts->tool += !!(roles & tool_owner);
    counts->other += !!(roles & other_owner);
    counts->usbd += !!(roles & usbd_owner);
    counts->proxy += !!(roles & proxy_owner);
    counts->composite += !!(roles & composite_owner);
    counts->unknown += !!(roles & unknown_owner);
}

struct takeover {
    unsigned samples, matched, interfaces, device, interface, tool, other;
    unsigned hciController, hciClient;
    unsigned sco, scoKnown, scoMask, otherDevice, otherInterface;
    struct role_counts exclusive, clients;
    uint8_t deviceOnly, otherOnly, if0Exclusive, if0Client, if1Valid, if1Exclusive, if1Client;
    unsigned owned, first, last, firstDevice, firstInterface, drops, firstDrop;
    unsigned connected, enabled, suspended, resetting;
    bool wasOwned;
    struct power_counts devicePM, portPM;
};

static void count_sample(struct takeover *t, const struct usb_sample *s, unsigned ms)
{
    ++t->samples;
    t->hciController += s->hciController;
    t->hciClient += s->hciClient;
    if (!s->present) return;
    ++t->matched;
    t->interfaces += s->interface;
    t->sco += s->sco;
    if (s->scoAltKnown && s->scoAlt < 7) {
        ++t->scoKnown;
        t->scoMask |= 1u << s->scoAlt;
    }
    count_roles(&t->exclusive, s->device.exclusive);
    count_roles(&t->clients, s->device.clients);
    t->deviceOnly += s->device.clientOnly;
    t->otherOnly += (s->device.clients & other_owner) && !(s->device.exclusive & other_owner);
    t->if0Exclusive += !!(s->if0.exclusive & daemon_owner);
    t->if0Client += !!(s->if0.clients & daemon_owner);
    if (s->scoClaimsValid) {
        ++t->if1Valid;
        t->if1Exclusive += !!(s->if1.exclusive & daemon_owner);
        t->if1Client += !!(s->if1.clients & daemon_owner);
    }
    t->otherDevice += !!(s->deviceOwners & other_owner);
    t->otherInterface += !!(s->interfaceOwners & other_owner);
    if (s->deviceOwners & daemon_owner) {
        if (!t->device) t->firstDevice = ms;
        ++t->device;
    }
    if (s->interfaceOwners & daemon_owner) {
        if (!t->interface) t->firstInterface = ms;
        ++t->interface;
    }
    unsigned owners = s->deviceOwners | s->interfaceOwners;
    t->tool += !!(owners & tool_owner);
    t->other += !!(owners & other_owner);
    bool owned = owners & daemon_owner;
    if (owned) {
        if (!t->owned) t->first = ms;
        ++t->owned;
        t->last = ms;
    } else if (t->wasOwned) {
        if (!t->drops) t->firstDrop = ms;
        ++t->drops;
    }
    t->wasOwned = owned;
    count_power(&t->devicePM, s->devicePM);
    count_power(&t->portPM, s->portPM);
    if (s->status & kIOUSBHostPortStatusConnectedSpeedMask) {
        ++t->connected;
        t->enabled += !!(s->status & kIOUSBHostPortStatusEnabled);
        t->suspended += !!(s->status & kIOUSBHostPortStatusSuspended);
    }
    t->resetting += !!(s->status & kIOUSBHostPortStatusResetting);
}

static void takeover_window(uint64_t start, uint64_t deadline, const volatile sig_atomic_t *cancel)
{
    struct takeover t = {0};
    // Include a full 30 s heartbeat plus time for the system to start.
    uint64_t end = deadline > start + 18000 ? MIN(start + 42000, deadline - 18000) : start;
    dispatch_semaphore_t pause = dispatch_semaphore_create(0);
    for (;;) {
        __block struct usb_sample sample = {0};
        if (!bounded(MIN(deadline, now_ms() + 500), cancel, ^(const atomic_bool *stop) {
            (void)stop;
            sample = usb_snapshot();
        })) break;
        uint64_t now = now_ms();
        count_sample(&t, &sample, (unsigned)(now - start));
        if (now >= end) break;
        wait_until(pause, MIN(end, now + (now - start < 2000 ? 200 : 1000)), cancel);
        if (*cancel) return;
    }
    if (*cancel || now_ms() >= deadline) return;
    qcom_macos_radio_note("[q8b-bt] system=takeover samples=%u matched=%u interfaces=%u device=%u interface=%u "
                   "tool=%u other=%u owned=%u first_ms=%u last_ms=%u device_ms=%u interface_ms=%u "
                   "drops=%u first_drop_ms=%u",
                   t.samples, t.matched, t.interfaces, t.device, t.interface, t.tool, t.other,
                   t.owned, t.first, t.last, t.firstDevice, t.firstInterface, t.drops, t.firstDrop);
    struct power_counts d = t.devicePM, p = t.portPM;
    qcom_macos_radio_note("[q8b-bt] system=kernel samples=%u controller=%u client=%u",
                   t.samples, t.hciController, t.hciClient);
    qcom_macos_radio_note("[q8b-bt] system=sco samples=%u known=%u mask=%u other_device=%u other_interface=%u",
                   t.sco, t.scoKnown, t.scoMask, t.otherDevice, t.otherInterface);
    struct role_counts x = t.exclusive, c = t.clients;
    qcom_macos_radio_note("[q8b-bt] system=clients dev_only=%u bt_x=%u bt_c=%u tool_x=%u tool_c=%u "
                   "other_x=%u other_c=%u other_only=%u usbd_x=%u usbd_c=%u proxy_x=%u proxy_c=%u "
                   "comp_x=%u comp_c=%u unk_x=%u unk_c=%u if0_x=%u if0_c=%u if1_n=%u if1_x=%u if1_c=%u",
                   t.deviceOnly, x.daemon, c.daemon, x.tool, c.tool, x.other, c.other, t.otherOnly,
                   x.usbd, c.usbd, x.proxy, c.proxy, x.composite, c.composite, x.unknown, c.unknown,
                   t.if0Exclusive, t.if0Client, t.if1Valid, t.if1Exclusive, t.if1Client);
    qcom_macos_radio_note("[q8b-bt] system=usb_pm dev=%u dev0=%u dev1=%u dev2=%u dev3=%u dev_low=%u dev_changes=%u "
                   "port=%u port0=%u port1=%u port2=%u port3=%u port_low=%u port_changes=%u "
                   "connected=%u enabled=%u suspended=%u resetting=%u",
                   d.known, d.states[0], d.states[1], d.states[2], d.states[3], d.belowMax, d.changes,
                   p.known, p.states[0], p.states[1], p.states[2], p.states[3], p.belowMax, p.changes,
                   t.connected, t.enabled, t.suspended, t.resetting);
}

// Discard diagnostics and keep the profiler's report in memory.
static int command(NSString *path, NSArray<NSString *> *arguments, NSMutableData *capture,
                   uint64_t limit, const atomic_bool *stop)
{
    if (atomic_load(stop) || now_ms() >= limit) return -ECANCELED;
    NSPipe *pipe = capture ? [NSPipe pipe] : nil;
    NSTask *task = [[NSTask alloc] init];
    task.executableURL = [NSURL fileURLWithPath:path];
    task.arguments = arguments;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    task.standardOutput = pipe ?: NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    int fd = -1;
    if (capture) {
        fd = pipe.fileHandleForReading.fileDescriptor;
        if (fcntl(fd, F_SETFL, O_NONBLOCK) < 0) return -errno;
    }
    NSError *error = nil;
    if (![task launchAndReturnError:&error]) return -(int)error.code;
    int rc = 0;
    for (;;) {
        if (atomic_load(stop) || now_ms() >= limit) {
            rc = atomic_load(stop) ? -ECANCELED : -ETIMEDOUT;
            break;
        }
        bool running = task.running;
        if (capture) {
            uint8_t chunk[4096];
            ssize_t n = read(fd, chunk, sizeof chunk);
            if (n > 0) {
                if (capture.length + (size_t)n > 512 * 1024) { rc = -EOVERFLOW; break; }
                [capture appendBytes:chunk length:(NSUInteger)n];
                continue;
            }
            if (n < 0 && errno != EINTR && errno != EAGAIN) { rc = -errno; break; }
        }
        if (!running) break;
        uint64_t now = now_ms();
        if (now < limit) usleep((useconds_t)(MIN(limit - now, 50) * 1000));
    }
    // NSTask reaps its child asynchronously. Never wait for a wedged profiler.
    if (rc && task.running) [task terminate];
    return rc ?: task.terminationStatus;
}

static void controller(uint64_t deadline, const volatile sig_atomic_t *cancel)
{
    __block int rc = 0;
    __block bool present = false, on = false, off = false, usb = false, uart = false, owned = false;
    uint64_t limit = MIN(deadline - 2000, now_ms() + 13000);
    bool done = bounded(limit, cancel, ^(const atomic_bool *stop) {
        NSMutableData *data = [NSMutableData data];
        rc = command(@"/usr/sbin/system_profiler", @[@"SPBluetoothDataType", @"-json", @"-timeout", @"8"],
                     data, limit, stop);
        if (atomic_load(stop) || now_ms() >= limit) return;
        id report = !rc ? [NSJSONSerialization JSONObjectWithData:data options:0 error:nil] : nil;
        id rows = [report isKindOfClass:NSDictionary.class] ? report[@"SPBluetoothDataType"] : nil;
        id properties = nil;
        if ([rows isKindOfClass:NSArray.class]) {
            for (id row in rows) {
                if (![row isKindOfClass:NSDictionary.class]) continue;
                if ([row[@"controller_properties"] isKindOfClass:NSDictionary.class]) {
                    properties = row[@"controller_properties"];
                    break;
                }
            }
        }
        id state = properties[@"controller_state"];
        id transport = properties[@"controller_transport"];
        present = properties != nil;
        on = [state isEqual:@"attrib_on"];
        off = [state isEqual:@"attrib_off"];
        usb = [transport isEqual:@"USB"];
        uart = [transport isEqual:@"UART"];
        if (!atomic_load(stop) && now_ms() < limit)
            owned = (usb_snapshot().interfaceOwners & daemon_owner) != 0;
    });
    if (*cancel || now_ms() >= deadline) return;
    qcom_macos_radio_note("[q8b-bt] system=profiler rc=%d controller=%u on=%u off=%u usb=%u uart=%u owner=%u",
                   done ? rc : -ETIMEDOUT, done && present, done && on, done && off,
                   done && usb, done && uart, done && owned);
}

// Only positive, operation-specific failures enter the first-failure record.
// Missing matches during enumeration, timer settings and successful retries
// are common even on a healthy boot.
enum failure {
    none, usbOpen, usbConfigure, usbStart, usbControl, usbInterrupt, usbBulk, usbInit, usbOther,
    uartIO, hciInit, stackInit, powerOn, failureCount
};

struct failure_detail {
    enum failure stage;
    bool timeout, stalled, unresponsive, exclusive, restart;
};

struct log_counts {
    unsigned count, vm, usb, h4, found, absent, unsupported, opened, ready, failed, serial, virtual;
    unsigned pcie, override, missing, busy, match, hci, tool, booting;
    unsigned tools, waiting, unavailable, firmware, issued, failures;
    unsigned skipped, toolFailures, usbEvents, powerOff, powerFail, timeouts;
    unsigned toolUart, toolUsb, toolPcie, toolOther, tree, board, uartOpen, noFirmware;
    unsigned bootScript, initScript, lpmScript, scriptFailure, scriptDone, scriptTimeout, lpmFailure;
    unsigned external, internal, defaultChip, never, switched, resetSent, expired, resetExpired, initFailed;
    unsigned switchSeen, switchAlways, noOptions, noSwitch, noInternal, deviceSeen, interfaceFound, interfaceMiss;
    unsigned profileMissing, bootResult, bootResults, mtUnsupported;
    unsigned registered, configuring, runloop, version, commands, features, address;
    unsigned stackLock, stackTimeout, xpcTimeout, rxTimeout, heartbeatLost;
    unsigned heartbeatStart, heartbeatReceived, setupFailure, managerExpired, fatal, orphan;
    bool complete;
    unsigned errors[failureCount], restarts, pidChanges, timeout, stalled, unresponsive, exclusive;
    pid_t firstPID, lastPID;
    struct failure_detail first, firstAfter;
    bool valid;
};

static enum failure classify(NSString *f, bool bm3)
{
    // The pipe restart format and completion callbacks lack a bm3_usb tag.
    bool failed = [f containsString:@"failed"];
    if (failed && ([f containsString:@"USB Control Pipe"] ||
                   [f containsString:@"DeviceRequestAsync failed"] ||
                   [f containsString:@"DeviceRequestTO failed"] ||
                   (bm3 && ([f containsString:@"DeviceRequest"] || [f containsString:@"ControlRequest"]))))
        return usbControl;
    if (failed && ([f containsString:@"InterruptPipeRead"] || [f containsString:@"USB Interrupt Pipe"]))
        return usbInterrupt;
    if (failed && ([f containsString:@"BulkPipeRead"] || [f containsString:@"USB Bulk Pipe"]))
        return usbBulk;
    if ([f containsString:@"USBDeviceOpenSeize failed"] || [f containsString:@"BTDeviceOpen failed"] ||
        (bm3 && [f containsString:@"Bluetooth device already in use"])) return usbOpen;
    if (bm3) {
        if ([f containsString:@"error in BTDeviceConfigure"] ||
            (failed && ([f containsString:@"BTDeviceConfigure"] || [f containsString:@"SetConfiguration"] ||
                        [f containsString:@"ConfigureInterfaces"] || [f containsString:@"GetDeviceSpeed"] ||
                        [f containsString:@"GetNumberOfConfigurations"] ||
                        [f containsString:@"GetConfigurationDescriptorPtr"]))) return usbConfigure;
        if (failed && ([f containsString:@"BTDeviceStart"] || [f containsString:@"BTDeviceSetPipeIdlePolicy"] ||
                       [f containsString:@"CreateInterfaceAsyncEventSource"] ||
                       [f containsString:@"PacketBufferCreate"])) return usbStart;
        if ([f containsString:@"Initialization failed"] || [f containsString:@"ETIMEOUT"] ||
            [f containsString:@"Timed out waiting for bluetooth devices"] ||
            [f containsString:@"Still cannot find USB Bluetooth Controller"] ||
            (failed && [f containsString:@"RegisterBTDevice"])) return usbInit;
    }
    if ([f containsString:@"USB "] && [f containsString:@"Restart bluetoothd"] && failed) return usbOther;
    if (failed && ([f containsString:@"UART open"] || [f containsString:@"BM3UART"])) return uartIO;
    if ([f containsString:@"HCI initialization failed"] || [f containsString:@"HCI Reset failed"] ||
        [f containsString:@"HCI event timeout"] || [f containsString:@"OI_HCICMD_Reset failed"] ||
        ([f containsString:@"HCI expected event"] && [f containsString:@"timedout"])) return hciInit;
    if ([f containsString:@"Stack_Init failed"]) return stackInit;
    if ([f localizedCaseInsensitiveContainsString:@"power on failed"]) return powerOn;
    return none;
}

static void count_failure(struct log_counts *s, NSString *f, enum failure cause, bool after)
{
    if (!cause) return;
    ++s->errors[cause];
    struct failure_detail detail = {.stage = cause};
    if (cause <= usbOther) {
        NSString *lower = f.lowercaseString;
        detail.restart = [lower containsString:@"restart bluetoothd"];
        detail.timeout = [lower containsString:@"timeout"] || [lower containsString:@"timed out"] ||
                         [lower containsString:@"0xe00002d6"] || [lower containsString:@"0xe0004051"];
        detail.stalled = [lower containsString:@"pipestalled"] || [lower containsString:@"0xe000404f"] ||
                         [lower containsString:@"0xe0005000"];
        detail.unresponsive = [lower containsString:@"notresponding"] || [lower containsString:@"0xe00002ed"];
        detail.exclusive = [lower containsString:@"already in use"] || [lower containsString:@"exclusiveaccess"] ||
                           [lower containsString:@"0xe00002c5"] || [lower containsString:@"-536870203"];
        s->restarts += detail.restart;
        s->timeout += detail.timeout;
        s->stalled += detail.stalled;
        s->unresponsive += detail.unresponsive;
        s->exclusive += detail.exclusive;
    }
    if (!s->first.stage) s->first = detail;
    if (after && !s->firstAfter.stage) s->firstAfter = detail;
}

static void count_event(struct log_counts *s, NSString *f, bool blueTool, pid_t pid, bool after)
{
    if (blueTool) {
        ++s->tools;
        s->toolUart += [f containsString:@"UART Transport"];
        s->toolUsb += [f containsString:@"USB Transport"];
        s->toolPcie += [f containsString:@"PCIe Transport"] || [f containsString:@"transport is APPLE PCIE"];
        s->toolOther += [f containsString:@"transport is other types"];
        s->tree += [f containsString:@"DeviceTree transport"];
        s->board += [f containsString:@"Could not get board-id"];
        s->uartOpen += [f containsString:@"uart_open_device"] || [f containsString:@"/dev/cu.BLTH"];
        s->noFirmware += [f containsString:@"no firmware for this platform"] ||
                         [f containsString:@"No init script"] || [f containsString:@"No boot script"];
        s->waiting += [f containsString:@"waiting Bluetooth USB Host Controller"];
        s->unavailable += [f containsString:@"Could not get Bluetooth USB"] ||
                          [f containsString:@"Could not get USB Bluetooth"];
        s->firmware += [f containsString:@"Firmware Version"];
        s->issued += [f containsString:@"Issued HCI Reset"];
        s->skipped += [f containsString:@"Skip Bluetooth automatic firmware update"];
        s->failures += [f localizedCaseInsensitiveContainsString:@"fail"] ||
                       [f localizedCaseInsensitiveContainsString:@"error"];
        if ([f containsString:@"HCI Reset failed"]) count_failure(s, f, hciInit, after);
        return;
    }
    if (pid > 0) {
        if (!s->firstPID) s->firstPID = pid;
        s->pidChanges += s->lastPID && pid != s->lastPID;
        s->lastPID = pid;
    }
    ++s->count;
    // Keep only fixed transport milestones and watchdog categories. The
    // message arguments can contain device identifiers and user content.
    s->registered += [f containsString:@"[RegisterBTDevice] exited"];
    s->configuring += [f containsString:@"Configuring bluetooth device"];
    s->runloop += [f containsString:@"[IOThreadFunc] calling CFRunLoopRun"];
    s->version += [f containsString:@"READ_LOCAL_VERSION"] || [f containsString:@"ReadLocalVersion"];
    s->commands += [f containsString:@"READ_LOCAL_SUP_CMDS"] || [f containsString:@"initCmdReadSupportedCommandsCB"];
    s->features += [f containsString:@"READ_LOCAL_SUPPORTED_FEATURES"] || [f containsString:@"ReadLocalSupportedFeatures"];
    s->address += [f containsString:@"READ_BD_ADDR"] || [f containsString:@"ReadBD_ADDR"];
    s->stackLock += [f containsString:@"Stack Mutex try lock failed"];
    s->stackTimeout += [f containsString:@"Stack watchdog timeout"];
    s->xpcTimeout += [f containsString:@"XPC watchdog timeout"];
    s->rxTimeout += [f containsString:@"complete_rx watchdog fired"];
    s->heartbeatStart += [f containsString:@"30 seconds heart beat notification"];
    s->heartbeatReceived += [f containsString:@"Received Heart Beat notification"];
    s->heartbeatLost += [f containsString:@"Did not receive heart beat notification"] ||
                        [f containsString:@"Missed heart beat notification"];
    s->setupFailure += [f containsString:@"SetupAsyncNotification failed"] ||
                       [f containsString:@"Failed to start the Bluetooth Kernel UserClient"] ||
                       ([f containsString:@"[StartHeartBeatTrap]"] && [f containsString:@"error"]);
    s->managerExpired += [f containsString:@"ManagerStateWatchdog is expired"];
    s->fatal += [f containsString:@"Bluetooth fatal error - crashing"];
    s->orphan += [f containsString:@"Command Complete, orphan event"];
    s->vm += [f containsString:@"skipping chip initialization"];
    s->usb += [f containsString:@"HCI Transport is set to USB"];
    s->h4 += [f containsString:@"HCI Transport is set to H4"] || [f containsString:@"H4:POSIX"];
    s->virtual += [f containsString:@"HCI Transport is set to virtual"];
    s->found += [f containsString:@"Found external Bluetooth dongle"];
    s->absent += [f containsString:@"External Bluetooth dongle not found"] ||
                 [f containsString:@"External Bluetooth dongle was not found"];
    s->external += [f containsString:@"Use external Bluetooth USB Host Controller"];
    s->internal += [f containsString:@"Use internal Bluetooth USB Host Controller"];
    if ([f containsString:@"GetExternalDongleSwitchBehavior"]) {
        s->switchSeen += [f containsString:@"externalDongleSwitchBehavior ="];
        s->switchAlways += [f containsString:@"(always)"];
        s->noOptions += [f containsString:@"Unable to access IODeviceTree Options"];
        s->noSwitch += [f containsString:@"Unable to get bluetoothHostControllerSwitchBehavior"];
    }
    s->noInternal += [f containsString:@"Internal controller info missing"];
    s->deviceSeen += [f containsString:@"Found USB Device"];
    if ([f containsString:@"FoundBluetoothInterfaces()"]) {
        s->interfaceFound += [f containsString:@"returned true"];
        s->interfaceMiss += [f containsString:@"returned false"];
    }
    s->defaultChip += [f containsString:@"setting chipset to default"];
    s->never += [f containsString:@"switching to external Bluetooth dongle is set to 'never'"];
    s->switched += [f containsString:@"Switching to internal Bluetooth module"] ||
                   [f containsString:@"Switch to internal Bluetooth module"];
    s->initFailed += [f containsString:@"Transport layer initialization failed"];
    s->resetSent += [f containsString:@"Sending HCI reset"];
    if ([f containsString:@"HCI expected event"] &&
        ([f containsString:@"timedout"] || [f containsString:@"timed out"])) {
        ++s->expired;
        s->resetExpired += [f containsString:@"OI_DHCI_RESET_OPCODE"];
    }
    if ([f containsString:@"Not in supported list"]) {
        ++s->unsupported;
        NSString *lower = f.lowercaseString;
        s->mtUnsupported += [lower containsString:@"idvendor = 0x0e8d"] &&
                            [lower containsString:@"idproduct = 0x7925"];
    }
    s->profileMissing += [f containsString:@"Couldn't find a platform / chipset / firmware combination"] ||
                         [f containsString:@"Unknown platform/chipset/manufacturer combination"];
    NSRange failure = [f rangeOfString:@"BlueTool failed to run boot script with result "];
    if (failure.location != NSNotFound) {
        NSScanner *scanner = [NSScanner scannerWithString:[f substringFromIndex:NSMaxRange(failure)]];
        int code = 0;
        if ([scanner scanInt:&code] && code >= 0 && code <= 255) {
            ++s->bootResults;
            s->bootResult = (unsigned)code;
        }
    }
    s->serial += [f containsString:@"UART open"] || [f containsString:@"BM3UART"];
    s->opened += [f containsString:@"[BTDeviceOpen] exited"];
    s->pcie += [f containsString:@"HCI Transport is set to APPLE PCIE"] ||
               [f containsString:@"ACIPCInterface not found"];
    s->override += [f containsString:@"transport override from boot-arg:"];
    s->missing += [f containsString:@"No matching services found"] || [f containsString:@"cannot find USB"];
    s->busy += [f containsString:@"USBDeviceOpenSeize failed"] || [f containsString:@"BTDeviceOpen failed"];
    s->match += [f containsString:@"Matching services found after"];
    s->hci += [f containsString:@"HCI Reset"] || [f containsString:@"HCI_RESET"];
    s->tool += [f containsString:@"BlueTool"];
    if ([f containsString:@"BlueTool"] && [f containsString:@"script"]) {
        s->bootScript += [f localizedCaseInsensitiveContainsString:@"boot script"];
        s->initScript += [f localizedCaseInsensitiveContainsString:@"init script"];
        s->lpmScript += [f localizedCaseInsensitiveContainsString:@"lpm script"];
        s->scriptFailure += [f containsString:@"failed to run"];
        s->scriptDone += [f containsString:@"finished running"];
        s->scriptTimeout += [f containsString:@"timed out"];
    }
    s->lpmFailure += [f containsString:@"LPMConfig(BlueTool)Failed"];
    s->toolFailures += [f containsString:@"BlueTool"] &&
                       ([f localizedCaseInsensitiveContainsString:@"fail"] ||
                        [f localizedCaseInsensitiveContainsString:@"error"]);
    bool bm3 = [f containsString:@"bm3_usb"];
    s->usbEvents += bm3;
    s->powerOff += [f localizedCaseInsensitiveContainsString:@"power off"];
    s->powerFail += [f localizedCaseInsensitiveContainsString:@"power on failed"];
    s->timeouts += [f localizedCaseInsensitiveContainsString:@"timeout"];
    s->booting += [f containsString:@"StackManager::initTransport"];
    if (after) {
        s->ready += [f containsString:@"Done starting up stack"] || [f hasSuffix:@"Stack Did Start"] ||
                    [f containsString:@"Stack initialization complete"] || [f containsString:@"Stack ready"];
        s->failed += [f containsString:@"HCI initialization failed"] || [f containsString:@"Stack_Init failed"];
    }
    count_failure(s, f, classify(f, bm3), after);
}

static void read_log(struct log_counts *s, uint64_t start, uint64_t limit, const atomic_bool *stop)
{
    OSLogStore *store = [OSLogStore localStoreAndReturnError:nil];
    if (!store || atomic_load(stop) || now_ms() >= limit) return;
    OSLogPosition *bootPosition = [store positionWithTimeIntervalSinceLatestBoot:0];
    NSPredicate *filter = [NSPredicate predicateWithFormat:@"process == 'bluetoothd' OR process == 'BlueTool'"];
    OSLogEnumerator *events = [store entriesEnumeratorWithOptions:0 position:bootPosition predicate:filter error:nil];
    s->valid = events != nil;
    NSTimeInterval boot = NSDate.date.timeIntervalSince1970 - NSProcessInfo.processInfo.systemUptime;
    for (unsigned i = 0; i < 30000 && !atomic_load(stop) && now_ms() < limit; ++i) {
        @autoreleasepool {
            OSLogEntryLog *item = [events nextObject];
            if (!item) {
                s->complete = s->valid;
                break;
            }
            if (![item isKindOfClass:OSLogEntryLog.class]) continue;
            NSTimeInterval time = item.date.timeIntervalSince1970 - boot;
            if (time < 0) continue;
            bool blueTool = [item.process isEqual:@"BlueTool"];
            if (!blueTool && ![item.process isEqual:@"bluetoothd"]) continue;
            count_event(s, item.composedMessage, blueTool, item.processIdentifier, time >= start / 1000.0);
        }
    }
}

// One-hot counts, first since boot and first since this observation began.
static void first_failure(struct failure_detail detail, bool window)
{
    enum failure cause = detail.stage;
    qcom_macos_radio_note("[q8b-bt] system=first window=%u open=%u config=%u start=%u control=%u interrupt=%u "
                   "bulk=%u usb_init=%u usb_other=%u uart=%u hci=%u stack=%u power=%u "
                   "timeout=%u stall=%u no_response=%u exclusive=%u restart=%u",
                   window, cause == usbOpen, cause == usbConfigure, cause == usbStart, cause == usbControl,
                   cause == usbInterrupt, cause == usbBulk, cause == usbInit, cause == usbOther,
                   cause == uartIO, cause == hciInit, cause == stackInit, cause == powerOn,
                   detail.timeout, detail.stalled, detail.unresponsive, detail.exclusive, detail.restart);
}

static void report_log(const struct log_counts *s)
{
    qcom_macos_radio_note("[q8b-bt] system=log valid=%u count=%u vm=%u virtual=%u usb=%u h4=%u found=%u absent=%u "
                   "unsupported=%u open=%u serial=%u ready=%u failed=%u",
                   s->valid, s->count, s->vm, s->virtual, s->usb, s->h4, s->found, s->absent,
                   s->unsupported, s->opened, s->serial, s->ready, s->failed);
    qcom_macos_radio_note("[q8b-bt] transport=log override=%u pcie=%u missing=%u busy=%u match=%u reset=%u tool=%u init=%u",
                   s->override, s->pcie, s->missing, s->busy, s->match, s->hci, s->tool, s->booting);
    qcom_macos_radio_note("[q8b-bt] system=route ext=%u int=%u default=%u never=%u switched=%u init_failed=%u "
                   "reset_sent=%u expired=%u reset_expired=%u", s->external, s->internal, s->defaultChip,
                   s->never, s->switched, s->initFailed, s->resetSent, s->expired, s->resetExpired);
    qcom_macos_radio_note("[q8b-bt] system=policy switch=%u always=%u no_options=%u no_switch=%u no_internal=%u "
                   "seen=%u matched=%u rejected=%u", s->switchSeen, s->switchAlways, s->noOptions,
                   s->noSwitch, s->noInternal, s->deviceSeen, s->interfaceFound, s->interfaceMiss);
    qcom_macos_radio_note("[q8b-bt] system=bluetool count=%u waiting=%u unavailable=%u firmware=%u reset=%u errors=%u skip=%u",
                   s->tools, s->waiting, s->unavailable, s->firmware, s->issued, s->failures, s->skipped);
    qcom_macos_radio_note("[q8b-bt] system=compat profile_missing=%u boot_errors=%u last=%u mt_unsupported=%u",
                   s->profileMissing, s->bootResults, s->bootResult, s->mtUnsupported);
    qcom_macos_radio_note("[q8b-bt] system=power off=%u failed=%u timeouts=%u tool_errors=%u usb_events=%u",
                   s->powerOff, s->powerFail, s->timeouts, s->toolFailures, s->usbEvents);
    qcom_macos_radio_note("[q8b-bt] system=progress registered=%u configured=%u runloop=%u version=%u commands=%u "
                   "features=%u address=%u stack_lock=%u stack_timeout=%u xpc_timeout=%u rx_timeout=%u heartbeat_lost=%u",
                   s->registered, s->configuring, s->runloop, s->version, s->commands, s->features, s->address,
                   s->stackLock, s->stackTimeout, s->xpcTimeout, s->rxTimeout, s->heartbeatLost);
    qcom_macos_radio_note("[q8b-bt] system=heartbeat start=%u received=%u setup_failed=%u manager_expired=%u "
                   "fatal=%u orphan=%u complete=%u", s->heartbeatStart, s->heartbeatReceived,
                   s->setupFailure, s->managerExpired, s->fatal, s->orphan, s->complete);
    qcom_macos_radio_note("[q8b-bt] system=tool uart=%u usb=%u pcie=%u other=%u tree=%u board=%u open=%u no_fw=%u",
                   s->toolUart, s->toolUsb, s->toolPcie, s->toolOther, s->tree, s->board, s->uartOpen, s->noFirmware);
    qcom_macos_radio_note("[q8b-bt] system=scripts boot=%u init=%u lpm=%u fail=%u done=%u timeout=%u lpm_fail=%u",
                   s->bootScript, s->initScript, s->lpmScript, s->scriptFailure, s->scriptDone, s->scriptTimeout,
                   s->lpmFailure);
    qcom_macos_radio_note("[q8b-bt] system=bm3_usb open=%u config=%u start=%u control=%u interrupt=%u bulk=%u "
                   "init=%u other=%u restart=%u pid_changes=%u timeout=%u stall=%u no_response=%u exclusive=%u",
                   s->errors[usbOpen], s->errors[usbConfigure], s->errors[usbStart], s->errors[usbControl],
                   s->errors[usbInterrupt], s->errors[usbBulk], s->errors[usbInit], s->errors[usbOther],
                   s->restarts, s->pidChanges, s->timeout, s->stalled, s->unresponsive, s->exclusive);
    first_failure(s->first, false);
    first_failure(s->firstAfter, true);
}

static void request_power(uint64_t deadline, const volatile sig_atomic_t *cancel)
{
    __block int available = 0, before = -1, after = -1;
    __block bool requested = false;
    uint64_t limit = MIN(deadline, now_ms() + 7000);
    bool done = bounded(limit, cancel, ^(const atomic_bool *stop) {
        available = IOBluetoothPreferencesAvailable();
        if (!available || atomic_load(stop) || now_ms() >= limit) return;
        before = IOBluetoothPreferenceGetControllerPowerState();
        if (!before && !atomic_load(stop) && now_ms() < limit) {
            requested = true;
            IOBluetoothPreferenceSetControllerPowerState(1);
        }
        if (!atomic_load(stop) && now_ms() < limit)
            after = IOBluetoothPreferenceGetControllerPowerState();
    });
    if (!*cancel && now_ms() < deadline)
        qcom_macos_radio_note("[q8b-bt] system=request done=%u available=%d before=%d asked=%u after=%d",
                       done, done ? available : 0, done ? before : -1, done && requested, done ? after : -1);
}

// Only inspect a report for the first observed daemon after a real
// restart. Keep the report local to the RAM trial and export counts
// and image-relative call sites only.
static void report_restart(pid_t pid, uint64_t deadline, const volatile sig_atomic_t *cancel)
{
    __block struct qcom_macos_bt_crash summary = {0};
    __block int rc = -ETIMEDOUT;
    bool done = bounded(MIN(deadline, now_ms() + 3000), cancel, ^(const atomic_bool *stop) {
        if (!atomic_load(stop)) rc = qcom_macos_bt_crash_summary(pid, &summary);
    });
    if (!done || *cancel || now_ms() >= deadline) return;
    qcom_macos_radio_note("[q8b-bt] system=crash pid=%d rc=%d threads=%u usb=%u xpc=%u lock=%u "
                   "calibration=%u io=%u wait=%u samples=%u", pid, rc, summary.threads, summary.usb,
                   summary.xpc_sync, summary.lock, summary.calibration, summary.io, summary.wait, summary.samples);
    for (unsigned i = 0; !rc && i < summary.samples && i < QCOM_MACOS_BT_CRASH_SAMPLES; ++i) {
        const struct qcom_macos_bt_crash_sample *s = &summary.sample[i];
        qcom_macos_radio_note("[q8b-bt] system=frame flags=%u count=%u offsets=%x/%x/%x/%x",
                       s->flags, s->count, s->offsets[0], s->offsets[1], s->offsets[2], s->offsets[3]);
    }
}

void qcom_macos_bt_observe(unsigned seconds, const volatile sig_atomic_t *cancel, uint64_t ready_ms)
{
    io_registry_entry_t options = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options");
    if (options) {
        id behavior = property(options, CFSTR("bluetoothHostControllerSwitchBehavior"));
        id internal = property(options, CFSTR("bluetoothInternalControllerInfo"));
        id prior = property(options, CFSTR("bluetoothExternalDongleFailed"));
        IOObjectRelease(options);
        bool selected = [behavior isEqual:@"always"] || [behavior isEqual:[NSData dataWithBytes:"always" length:6]];
        qcom_macos_radio_note("[q8b-bt] system=options always=%u builtin_record=%u status_record=%u",
                       selected, [internal isKindOfClass:NSData.class] && [internal length] == 14,
                       [prior isKindOfClass:NSData.class] && [prior length] == 1);
    }
    uint64_t start = now_ms(), deadline = report_deadline(seconds);
    if (!cancel || *cancel || start >= deadline) return;
    request_power(deadline, cancel);
    takeover_window(start, deadline, cancel);
    if (*cancel || now_ms() >= deadline) return;
    // Reserve time for log collection even when system_profiler stalls.
    if (now_ms() + 2000 < deadline) controller(deadline, cancel);
    if (*cancel || now_ms() >= deadline) return;
    __block struct log_counts counts = {0};
    uint64_t limit = MIN(deadline, now_ms() + 8000);
    bool done = bounded(limit, cancel, ^(const atomic_bool *stop) {
        read_log(&counts, ready_ms ?: start, limit, stop);
    });
    if (*cancel || now_ms() >= deadline) return;
    report_log(done ? &counts : &(struct log_counts){0});
    if (done && counts.pidChanges && counts.firstPID > 1) report_restart(counts.firstPID, deadline, cancel);
}

int qcom_macos_bt_publish(uint64_t interface_id)
{
    // Let the stock launchd job handle device notifications. A firmware
    // probe must relinquish all pipes before it can claim the interface.
    bool owned = qcom_macos_btusb_system_owner();
    int rc = 0;
    if (!owned && sysctlbyname("kern.q8b_bt_handoff", NULL, NULL, &interface_id, sizeof interface_id))
        rc = -errno;
    bool wmt = access("/etc/bluetool/SkipBluetoothAutomaticFirmwareUpdate", F_OK) == 0;
    qcom_macos_radio_note("[q8b-bt] system=handoff owner=%u rc=%d wmt=%u", owned, rc, wmt);
    return rc;
}
