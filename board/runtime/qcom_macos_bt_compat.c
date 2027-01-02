// SPDX-License-Identifier: MIT
#include "qcom_macos_bt_compat.h"
#include "qcom_macos_btusb_internal.h"
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#include <IOKit/usb/IOUSBLib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>

enum { DrainMs = 200, SupportedCommandsSize = 64 };
enum hci_command { Reset, ReadVersion, ReadCommands };

static const struct command_spec {
    uint16_t opcode;
    size_t complete_size;
    enum qcom_macos_bt_compat_stage read, control, event;
} commands[] = {
    [Reset] = {0x0c03, 6, QCOM_MACOS_BT_COMPAT_RESET_READ, QCOM_MACOS_BT_COMPAT_RESET_CONTROL,
               QCOM_MACOS_BT_COMPAT_RESET_EVENT},
    [ReadVersion] = {0x1001, 14, QCOM_MACOS_BT_COMPAT_VERSION_READ, QCOM_MACOS_BT_COMPAT_VERSION_CONTROL,
                     QCOM_MACOS_BT_COMPAT_VERSION_EVENT},
    [ReadCommands] = {0x1002, 6 + SupportedCommandsSize, QCOM_MACOS_BT_COMPAT_COMMANDS_READ,
                      QCOM_MACOS_BT_COMPAT_COMMANDS_CONTROL, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT},
};

struct transfer {
    bool pending;
    IOReturn status;
    uintptr_t length;
};

struct probe {
    uint64_t interface_id, deadline;
    const volatile sig_atomic_t *cancel;
    int stop;
    atomic_int stage;
    struct qcom_macos_bt_compat_result result;
    IOUSBInterfaceInterface942 **iface, **sco;
    IOUSBDeviceInterface942 **device;
    bool device_open, iface_open, sco_open, restore_sco;
    CFRunLoopSourceRef control_source, event_source;
    UInt8 pipe;
    UInt16 packet;
    struct transfer control, event;
    IOUSBDevRequest request;
    uint8_t command[3], bytes[QCOM_MACOS_BTUSB_EVENT + QCOM_MACOS_BTUSB_PACKET];
};

// A synchronous plug-in call or an abort completion can outlive the caller.
// Keep a single slot until the worker has drained and released both clients.
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t finished = PTHREAD_COND_INITIALIZER;
static enum { Idle, Running, Late, Done } state;

static uint64_t ticks(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) / 1000000;
}

static int stop_locked(struct probe *p)
{
    if (!p->stop && p->cancel && *p->cancel) p->stop = -ECANCELED;
    if (!p->stop && ticks() >= p->deadline) p->stop = -ETIMEDOUT;
    return p->stop;
}

static int check(struct probe *p)
{
    pthread_mutex_lock(&lock);
    int rc = stop_locked(p);
    pthread_mutex_unlock(&lock);
    return rc;
}

static int usb_error(struct probe *p, IOReturn status)
{
    if (!status) return 0;
    if (!p->result.usb_status) p->result.usb_status = status;
    if (status == kIOReturnExclusiveAccess || status == kIOReturnBusy) return -EBUSY;
    if (status == kIOReturnNoDevice || status == kIOReturnNotAttached) return -ENODEV;
    if (status == kIOReturnNotPrivileged || status == kIOReturnNotPermitted) return -EACCES;
    if (status == kIOReturnTimeout || status == kIOUSBTransactionTimeout) return -ETIMEDOUT;
    return -EIO;
}

static int query(struct probe *p, io_service_t service, CFUUIDRef type, CFUUIDRef uuid, void **out)
{
    IOCFPlugInInterface **plugin = NULL;
    SInt32 score;
    IOReturn status = IOCreatePlugInInterfaceForService(service, type, kIOCFPlugInInterfaceID,
                                                         &plugin, &score);
    if (status) return usb_error(p, status);
    if (!plugin || !*plugin) return -ENOTSUP;
    HRESULT hr = (*plugin)->QueryInterface(plugin, CFUUIDGetUUIDBytes(uuid), out);
    (*plugin)->Release(plugin);
    return hr == S_OK ? 0 : -ENOTSUP;
}

static bool owned(io_service_t service)
{
    CFTypeRef owner = IORegistryEntryCreateCFProperty(service, CFSTR(kUSBHostPropertyExclusiveOwner),
                                                      kCFAllocatorDefault, 0);
    if (!owner) return false;
    bool busy = CFGetTypeID(owner) != CFStringGetTypeID() || CFStringGetLength(owner) != 0;
    CFRelease(owner);
    return busy;
}

// Stop at the first device, allowing an intervening composite driver.
static bool same_device(io_service_t service, io_service_t device)
{
    io_registry_entry_t entry = service;
    for (unsigned depth = 0; depth < 5; ++depth) {
        io_registry_entry_t parent = IO_OBJECT_NULL;
        kern_return_t kr = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        if (entry != service) IOObjectRelease(entry);
        if (kr || !parent) return false;
        entry = parent;
        if (IOObjectConformsTo(entry, kIOUSBHostDeviceClassName)) {
            bool same = IOObjectIsEqualTo(entry, device);
            IOObjectRelease(entry);
            return same;
        }
    }
    IOObjectRelease(entry);
    return false;
}

static int bind_clients(struct probe *p, io_service_t service)
{
    uint64_t id = 0;
    if (!IOObjectConformsTo(service, kIOUSBHostInterfaceClassName) ||
        IORegistryEntryGetRegistryEntryID(service, &id) || id != p->interface_id) return -ENODEV;
    if (owned(service)) return -EBUSY;
    p->stage = QCOM_MACOS_BT_COMPAT_INTERFACE;
    void *client = NULL;
    int rc = query(p, service, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID942, &client);
    if (rc) return rc;
    IOUSBInterfaceInterface942 **iface = client;
    if (!iface || !*iface) return -ENOTSUP;
    p->iface = iface;
    UInt8 number, cls, sub, protocol;
    io_service_t device = IO_OBJECT_NULL; // GetDevice borrows from the interface.
    if ((*iface)->GetInterfaceNumber(iface, &number) || number ||
        (*iface)->GetInterfaceClass(iface, &cls) || cls != 0xe0 ||
        (*iface)->GetInterfaceSubClass(iface, &sub) || sub != 1 ||
        (*iface)->GetInterfaceProtocol(iface, &protocol) || protocol != 1 ||
        (*iface)->GetDevice(iface, &device) || !device || !same_device(service, device)) return -ENODEV;

    p->stage = QCOM_MACOS_BT_COMPAT_DEVICE;
    rc = check(p);
    if (rc) return rc;
    if (owned(device)) return -EBUSY;
    client = NULL;
    rc = query(p, device, kIOUSBDeviceUserClientTypeID, kIOUSBDeviceInterfaceID942, &client);
    if (rc) return rc;
    IOUSBDeviceInterface942 **dev = client;
    if (!dev || !*dev) return -ENOTSUP;
    p->device = dev;
    UInt16 vid, pid;
    if ((*dev)->GetDeviceVendor(dev, &vid) || vid != 0x0e8d ||
        (*dev)->GetDeviceProduct(dev, &pid) || pid != 0x7925) return -ENODEV;
    return 0;
}

static int open_usb(struct probe *p)
{
    CFMutableDictionaryRef match = IORegistryEntryIDMatching(p->interface_id);
    if (!match) return -ENOMEM;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!service) return -ENODEV;
    int rc = check(p);
    if (!rc) rc = bind_clients(p, service);
    IOObjectRelease(service);
    if (rc) return rc;

    IOUSBDeviceInterface942 **dev = p->device;
    IOUSBInterfaceInterface942 **iface = p->iface;
    p->stage = QCOM_MACOS_BT_COMPAT_OPEN_DEVICE;
    rc = check(p);
    if (rc) return rc;
    IOReturn status = (*dev)->USBDeviceOpen(dev);
    if (status) return usb_error(p, status);
    p->device_open = true;
    p->stage = QCOM_MACOS_BT_COMPAT_OPEN_INTERFACE;
    rc = check(p);
    if (rc) return rc;
    status = (*iface)->USBInterfaceOpen(iface);
    if (status) return usb_error(p, status);
    p->iface_open = true;

    p->stage = QCOM_MACOS_BT_COMPAT_PIPE;
    rc = check(p);
    if (rc) return rc;
    UInt8 count;
    status = (*iface)->GetNumEndpoints(iface, &count);
    if (status) return usb_error(p, status);
    for (unsigned i = 1; i <= count; ++i) {
        UInt8 dir, number, type, interval;
        UInt16 size;
        status = (*iface)->GetPipeProperties(iface, i, &dir, &number, &type, &size, &interval);
        if (status) return usb_error(p, status);
        if (dir != kUSBIn || number != 1) continue;
        if (type != kUSBInterrupt || p->pipe || !size || size > QCOM_MACOS_BTUSB_PACKET) return -EPROTO;
        p->pipe = i;
        p->packet = size;
    }
    if (!p->pipe) return -ENODEV;

    p->stage = QCOM_MACOS_BT_COMPAT_SOURCES;
    rc = check(p);
    if (rc) return rc;
    status = (*dev)->CreateDeviceAsyncEventSource(dev, &p->control_source);
    if (!status) status = (*iface)->CreateInterfaceAsyncEventSource(iface, &p->event_source);
    if (status) return usb_error(p, status);
    if (!p->control_source || !p->event_source) return -EIO;
    CFRunLoopAddSource(CFRunLoopGetCurrent(), p->control_source, kCFRunLoopDefaultMode);
    CFRunLoopAddSource(CFRunLoopGetCurrent(), p->event_source, kCFRunLoopDefaultMode);
    return 0;
}

// Both event sources run only on the worker. Never rearm from a callback.
static void completed(void *context, IOReturn status, void *length)
{
    struct transfer *io = context;
    io->status = status;
    io->length = (uintptr_t)length;
    io->pending = false;
}

static int arm(struct probe *p, size_t offset)
{
    p->event = (struct transfer){.pending = true};
    IOReturn status = (*p->iface)->ReadPipeAsync(p->iface, p->pipe, p->bytes + offset,
                                               p->packet, completed, &p->event);
    if (status) p->event.pending = false;
    return usb_error(p, status);
}

// Match IF1 under the exact parent of the original HCI interface. Multiple
// identical USB adapters and a re-enumeration must never change this target.
static io_service_t sco_service(io_service_t device)
{
    io_iterator_t children = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(device, kIOServicePlane, &children) || !children)
        return IO_OBJECT_NULL;
    io_service_t selected = IO_OBJECT_NULL;
    unsigned matches = 0;
    for (io_service_t child; (child = IOIteratorNext(children)); ) {
        if (IOObjectConformsTo(child, kIOUSBHostInterfaceClassName)) {
            CFTypeRef prop = IORegistryEntryCreateCFProperty(child, CFSTR("bInterfaceNumber"),
                                                            kCFAllocatorDefault, 0);
            int number = -1;
            bool match = prop && CFGetTypeID(prop) == CFNumberGetTypeID() &&
                         CFNumberGetValue(prop, kCFNumberIntType, &number) && number == 1;
            if (prop) CFRelease(prop);
            if (match) ++matches;
            if (match && matches == 1) {
                selected = child;
                continue;
            }
        }
        IOObjectRelease(child);
    }
    bool valid = IOIteratorIsValid(children);
    IOObjectRelease(children);
    if (selected && (!valid || matches != 1)) {
        IOObjectRelease(selected);
        return IO_OBJECT_NULL;
    }
    return selected;
}

static const UInt16 sco_bytes[] = {0, 9, 17, 25, 33, 49, 63};

static int open_sco(struct probe *p)
{
    p->stage = QCOM_MACOS_BT_COMPAT_SCO_MATCH;
    int rc = check(p);
    if (rc) return rc;
    io_service_t device = IO_OBJECT_NULL, parent = IO_OBJECT_NULL;
    if ((*p->iface)->GetDevice(p->iface, &device) || !device) return -ENODEV;
    io_service_t service = sco_service(device);
    if (!service) return -ENODEV;
    void *client = NULL;
    rc = owned(service) ? -EBUSY :
         query(p, service, kIOUSBInterfaceUserClientTypeID, kIOUSBInterfaceInterfaceID942, &client);
    IOObjectRelease(service);
    if (rc) return rc;
    IOUSBInterfaceInterface942 **sco = client;
    if (!sco || !*sco) return -ENOTSUP;
    p->sco = sco;
    UInt8 number, cls, sub, protocol, alt;
    if ((*sco)->GetDevice(sco, &parent) || !parent || !IOObjectIsEqualTo(parent, device) ||
        (*sco)->GetInterfaceNumber(sco, &number) || number != 1 ||
        (*sco)->GetInterfaceClass(sco, &cls) || cls != 0xe0 ||
        (*sco)->GetInterfaceSubClass(sco, &sub) || sub != 1 ||
        (*sco)->GetInterfaceProtocol(sco, &protocol) || protocol != 1) return -ENODEV;
    p->stage = QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS;
    for (UInt8 setting = 1; setting < sizeof sco_bytes / sizeof *sco_bytes; ++setting) {
        for (UInt8 dir = kUSBOut; dir <= kUSBIn; ++dir) {
            UInt8 type, interval;
            UInt16 bytes;
            IOReturn status = (*sco)->GetEndpointProperties(sco, setting, 3, dir, &type, &bytes, &interval);
            if (status) return usb_error(p, status);
            if (type != kUSBIsoc || bytes != sco_bytes[setting] || interval != 4) return -EPROTO;
        }
    }
    p->stage = QCOM_MACOS_BT_COMPAT_SCO_OPEN;
    rc = check(p);
    if (rc) return rc;
    IOReturn status = (*sco)->USBInterfaceOpen(sco);
    if (status) return usb_error(p, status);
    p->sco_open = true;
    status = (*sco)->GetAlternateSetting(sco, &alt);
    if (status) return usb_error(p, status);
    return alt ? -EBUSY : 0;
}

static int select_sco(struct probe *p, UInt8 setting)
{
    IOUSBInterfaceInterface942 **sco = p->sco;
    uint64_t start = ticks();
    if (setting) p->restore_sco = true;
    IOReturn status = (*sco)->SetAlternateInterface(sco, setting);
    uint64_t ms = ticks() - start;
    if (ms > p->result.max_ms) p->result.max_ms = (unsigned)ms;
    if (status) return usb_error(p, status);
    UInt8 actual;
    status = (*sco)->GetAlternateSetting(sco, &actual);
    if (status) return usb_error(p, status);
    if (actual != setting) return -EPROTO;
    if (!setting) {
        p->restore_sco = false;
        return 0;
    }
    // SET_INTERFACE closes old pipes. Reacquire both directions every time.
    UInt8 count;
    status = (*sco)->GetNumEndpoints(sco, &count);
    if (status) return usb_error(p, status);
    if (count != 2) return -EPROTO;
    unsigned mask = 0;
    for (UInt8 i = 1; i <= count; ++i) {
        UInt8 dir, number, type, interval;
        UInt16 bytes;
        status = (*sco)->GetPipeProperties(sco, i, &dir, &number, &type, &bytes, &interval);
        if (status) return usb_error(p, status);
        if (number != 3 || type != kUSBIsoc || dir > 1 || bytes != sco_bytes[setting] ||
            interval != 4) return -EPROTO;
        mask |= 1u << dir;
    }
    return mask == 3 ? 0 : -EPROTO;
}

static int exercise_sco(struct probe *p, bool active)
{
    if (active) {
        p->stage = QCOM_MACOS_BT_COMPAT_SCO_ARM;
        int rc = check(p);
        if (!rc) rc = arm(p, 0);
        if (rc) return rc;
        if (!p->event.pending) return -EPROTO;
    }
    const UInt8 settings[] = {0, 1, 2, 3, 4, 5, 6, 0};
    for (unsigned i = 0; i < sizeof settings; ++i) {
        int rc = check(p);
        if (rc) return rc;
        p->stage = active ? QCOM_MACOS_BT_COMPAT_SCO_ACTIVE : QCOM_MACOS_BT_COMPAT_SCO_IDLE;
        if (!active && i == 0) p->stage = QCOM_MACOS_BT_COMPAT_SCO_ZERO;
        rc = select_sco(p, settings[i]);
        if (rc) return rc;
        if (active) ++p->result.active;
        else ++p->result.idle;
    }
    return check(p);
}

static bool valid_commands(const uint8_t *supported)
{
    // Core Vol 4, Part E, 6.27: the two commands just completed must be
    // advertised (Reset and Read Local Version Information). Reject fill data.
    if (!(supported[5] & 0x80) || !(supported[14] & 0x08)) return false;
    for (size_t i = 0; i < SupportedCommandsSize; ++i)
        if (supported[i] != 0xff) return true;
    return false;
}

// Consume complete USB HCI events, retaining at most one partial event.
// A reply read before the next command must never satisfy that command.
static int consume(struct probe *p, enum hci_command id, size_t *used)
{
    const uint16_t opcode = commands[id].opcode;
    if (p->event.length > p->packet) return -EOVERFLOW;
    *used += p->event.length;
    uint8_t *event = p->bytes;
    while (*used >= 2 && *used >= 2u + event[1]) {
        size_t n = 2u + event[1];
        if (event[0] == 0x10) return -EIO;
        if (event[0] == 0x0f && n == 6 && get_le16(event + 4) == opcode && event[2]) return -EIO;
        if (event[0] == 0x0e && n >= 5 && get_le16(event + 3) == opcode) {
            if (n < 6) return -EPROTO;
            if (event[5]) return -EIO;
            if (n != commands[id].complete_size || !event[2]) return -EPROTO;
            if (id == ReadVersion) {
                p->result.hci = event[6];
                p->result.vendor = get_le16(event + 10);
                if (p->result.hci != 13 || p->result.vendor != 70) return -EPROTO;
            }
            if (id == ReadCommands && !valid_commands(event + 6)) return -EPROTO;
            return 1;
        }
        *used -= n;
        event += n;
    }
    memmove(p->bytes, event, *used);
    return 0;
}

static int command(struct probe *p, enum hci_command id)
{
    const struct command_spec *cmd = &commands[id];
    p->stage = cmd->read;
    int rc = check(p);
    if (rc) return rc;
    rc = arm(p, 0);
    if (rc) return rc;
    // Anything already delivered at this point predates the command.
    if (!p->event.pending) return p->event.status ? usb_error(p, p->event.status) : -EPROTO;
    p->stage = cmd->control;
    rc = check(p);
    if (rc) return rc;
    put_le16(p->command, cmd->opcode);
    p->command[2] = 0;
    p->request = (IOUSBDevRequest){
        .bmRequestType = 0x21, .bRequest = 0, .wValue = 0, .wIndex = 0,
        .wLength = sizeof p->command, .pData = p->command
    };
    p->control = (struct transfer){.pending = true};
    IOReturn status = (*p->device)->DeviceRequestAsync(p->device, &p->request, completed, &p->control);
    if (status) {
        p->control.pending = false;
        return usb_error(p, status);
    }

    size_t used = 0;
    bool matched = false;
    for (;;) {
        rc = check(p);
        if (rc) return rc;
        if (!p->control.pending) {
            if (p->control.status) return usb_error(p, p->control.status);
            if (p->control.length != sizeof p->command) return -EIO;
        }
        if (!matched && !p->event.pending) {
            p->stage = cmd->event;
            if (p->event.status) return usb_error(p, p->event.status);
            rc = consume(p, id, &used);
            if (rc < 0) return rc;
            matched = rc == 1;
            if (!matched) {
                rc = arm(p, used);
                if (rc) return rc;
            }
        }
        if (!p->control.pending && matched) return 0;
        p->stage = p->control.pending ? cmd->control : cmd->event;
        if (CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true) == kCFRunLoopRunFinished)
            return -ENODEV;
    }
}

static void cleanup_status(struct probe *p, IOReturn status)
{
    if (status && !p->result.cleanup_rc) p->result.cleanup_rc = usb_error(p, status);
}

static bool close_usb(struct probe *p)
{
    if (p->restore_sco) {
        int rc = select_sco(p, 0);
        if (rc) p->result.cleanup_rc = rc;
    }
    if (p->sco_open) cleanup_status(p, (*p->sco)->USBInterfaceClose(p->sco));
    if (p->control.pending) cleanup_status(p, (*p->device)->USBDeviceAbortPipeZero(p->device));
    if (p->event.pending) cleanup_status(p, (*p->iface)->AbortPipe(p->iface, p->pipe));
    while (p->control.pending || p->event.pending) {
        // If all sources were invalidated, the outstanding buffer cannot
        // safely be recycled. Leave the slot unavailable, without spinning.
        SInt32 reason = CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, true);
        if (reason == kCFRunLoopRunFinished && (p->control.pending || p->event.pending)) return false;
    }

    CFRunLoopSourceRef sources[] = {p->event_source, p->control_source};
    for (unsigned i = 0; i < 2; ++i) {
        if (!sources[i]) continue;
        CFRunLoopRemoveSource(CFRunLoopGetCurrent(), sources[i], kCFRunLoopDefaultMode);
        CFRelease(sources[i]);
    }
    if (p->iface_open) cleanup_status(p, (*p->iface)->USBInterfaceClose(p->iface));
    if (p->device_open) cleanup_status(p, (*p->device)->USBDeviceClose(p->device));
    if (p->sco) (*p->sco)->Release(p->sco);
    if (p->device) (*p->device)->Release(p->device);
    if (p->iface) (*p->iface)->Release(p->iface);
    return true;
}

static void *worker(void *context)
{
    struct probe *p = context;
    pthread_detach(pthread_self());
    int rc = check(p);
    if (!rc) rc = open_usb(p);
    if (!rc) rc = command(p, Reset);
    if (!rc) {
        p->result.reset = 1;
        rc = command(p, ReadVersion);
    }
    if (!rc) {
        p->result.version = 1;
        rc = command(p, ReadCommands);
    }
    if (!rc) {
        p->result.commands = 1;
        rc = open_sco(p);
    }
    if (!rc) rc = exercise_sco(p, false);
    if (!rc) rc = exercise_sco(p, true);
    if (!rc) p->stage = QCOM_MACOS_BT_COMPAT_CLOSE;
    if (rc) {
        pthread_mutex_lock(&lock);
        if (!p->stop) p->stop = rc;
        pthread_mutex_unlock(&lock);
    }
    if (!close_usb(p)) return NULL;
    pthread_mutex_lock(&lock);
    if (!p->stop) p->stop = p->result.cleanup_rc;
    p->result.stage = stop_locked(p) ? p->stage : QCOM_MACOS_BT_COMPAT_DONE;
    state = state == Late ? Idle : Done;
    pthread_cond_signal(&finished);
    pthread_mutex_unlock(&lock);
    return NULL;
}

int qcom_macos_bt_compat(uint64_t interface_id, const volatile sig_atomic_t *cancel,
                  unsigned timeout_ms, struct qcom_macos_bt_compat_result *out)
{
    static struct probe slot;
    if (!out) return -EINVAL;
    *out = (struct qcom_macos_bt_compat_result){.stage = QCOM_MACOS_BT_COMPAT_MATCH};
    if (!interface_id || !timeout_ms) return -EINVAL;
    if (cancel && *cancel) return -ECANCELED;
    pthread_mutex_lock(&lock);
    if (state != Idle) {
        pthread_mutex_unlock(&lock);
        return -EBUSY;
    }
    slot = (struct probe){.interface_id = interface_id, .cancel = cancel,
                          .deadline = ticks() + timeout_ms, .stage = QCOM_MACOS_BT_COMPAT_MATCH};
    pthread_t thread;
    int rc = pthread_create(&thread, NULL, worker, &slot);
    if (rc) {
        slot.cancel = NULL;
        pthread_mutex_unlock(&lock);
        return -rc;
    }
    state = Running;
    uint64_t limit = slot.deadline + DrainMs;
    while (state == Running) {
        int stop = stop_locked(&slot);
        uint64_t now = ticks();
        if (stop && now + DrainMs < limit) limit = now + DrainMs;
        if (now >= limit) break;
        unsigned ms = limit - now < 5 ? (unsigned)(limit - now) : 5;
        const struct timespec slice = {.tv_nsec = ms * 1000000L};
        pthread_cond_timedwait_relative_np(&finished, &lock, &slice);
    }
    slot.cancel = NULL;
    if (state == Done) {
        *out = slot.result;
        state = Idle;
    } else {
        if (!slot.stop) slot.stop = -ETIMEDOUT;
        out->stage = slot.stage;
        out->cleanup_rc = -ETIMEDOUT;
        state = Late;
    }
    rc = slot.stop;
    pthread_mutex_unlock(&lock);
    return rc;
}
