// SPDX-License-Identifier: MIT
// Standalone C11 test. Replace the registry and USB plug-ins before including
// the implementation. Completions still use real CoreFoundation run loops.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOCFPlugIn.h>
#include <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#include <IOKit/usb/IOUSBLib.h>
#include <assert.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

enum scenario {
    Normal, EventFirst, Split, WholeCommands, Missing, WrongID, OtherInterface, WrongClass, OtherDevice,
    WrongVID, WrongPID, No942, NullDevice, OwnedDevice, OwnedInterface, BusyDevice, BusyInterface,
    WrongPipe, BadSize, SourceFailure,
    ArmFailure, EarlyRead, CancelArmed, SubmitFailure, ShortControl, FailedControl, FailedRead, Oversize,
    BadStatus, HardwareError, BadLength, WrongHCI, WrongVendor, StaleVersion, OnlyStatus,
    CommandsArmFailure, CommandsSubmitFailure, CommandsShortControl, CommandsTailFailure,
    CommandsCompleteError, CommandsLongError, CommandsStatusError, CommandsStatusOnly,
    CommandsBadLength, CommandsNoCredit, CommandsEmpty, CommandsFilled, CommandsNoReset,
    CommandsNoVersion, CommandsWrongOpcode, CommandsTimeout, CommandsDeadline, CommandsLateAbort,
    Timeout, CancelBoth, LateOpen, LateAbort, BadAbort, BadClose,
    ScoMissing, ScoDuplicate, ScoInvalidIterator, ScoOwned, ScoNo942, ScoNull, ScoOtherDevice,
    ScoWrongNumber, ScoWrongClass, ScoWrongSubclass, ScoWrongProtocol,
    ScoDescriptorError, ScoDescriptorType, ScoDescriptorSize, ScoDescriptorInterval,
    ScoBusy, ScoAlreadyActive, ScoInitialError, ScoZeroError, ScoIdleError, ScoAltMismatch,
    ScoAltError, ScoCountError, ScoPipeError, ScoPipeNumber, ScoPipeType, ScoPipeSize,
    ScoPipeInterval, ScoDuplicateDirection, ScoBadDirection, ScoArmError, ScoEarlyRead,
    ScoCancelArmed, ScoCancelActive, ScoDeadline, ScoRestoreError, ScoRestoreMismatch,
    ScoFinalZeroError, ScoCloseError, ScoAbortError, ScoLateSelect, ScoLateRestore, ScoLateAbort, ScoLateDrain
};
static enum scenario test;
static const uint64_t original = UINT64_C(0x100005678);
enum { HciService = 1, Composite, DeviceService, ForeignDevice, ScoService, DuplicateService,
       IsoService, MalformedService, ChildIterator, ServiceCount };
static unsigned refs[ServiceCount], clients, opens, reads, sends, aborts, child_index;
static io_service_t plugin_service;
static size_t commands_offset;
static atomic_uint elapsed_ms;
static IOCFPlugInInterface *plugin;
static kern_return_t create_plugin(io_service_t service, CFUUIDRef type, CFUUIDRef uuid,
                                   IOCFPlugInInterface ***out, SInt32 *score);

static CFMutableDictionaryRef match_id(uint64_t id)
{
    assert(id == original);
    return CFDictionaryCreateMutable(NULL, 0, NULL, NULL);
}

static io_service_t lookup(CFDictionaryRef match)
{
    CFRelease(match);
    if (test == Missing) return IO_OBJECT_NULL;
    ++refs[HciService];
    return HciService;
}

static CFTypeRef property(io_service_t item, CFStringRef name, CFAllocatorRef alloc, IOOptionBits options)
{
    assert(alloc == kCFAllocatorDefault && !options);
    if (CFEqual(name, CFSTR("bInterfaceNumber"))) {
        assert(item < ServiceCount && refs[item]);
        assert(item != Composite);
        if (item == MalformedService) return CFRetain(CFSTR("1"));
        int number = item == HciService ? 0 : 1;
        if (item == IsoService) number = 2;
        return CFNumberCreate(NULL, kCFNumberIntType, &number);
    }
    assert(CFEqual(name, CFSTR(kUSBHostPropertyExclusiveOwner)));
    assert(item == HciService || item == DeviceService || item == ScoService);
    if ((item == HciService && test == OwnedInterface) || (item == DeviceService && test == OwnedDevice) ||
        (item == ScoService && test == ScoOwned))
        return CFRetain(CFSTR("busy"));
    return NULL;
}

static kern_return_t parent_entry(io_service_t item, const char *plane, io_service_t *parent)
{
    assert((item == HciService || item == Composite) && !strcmp(plane, kIOServicePlane));
    *parent = item + 1;
    ++refs[*parent];
    return 0;
}

static bool conforms(io_service_t item, const char *cls)
{
    if (!strcmp(cls, kIOUSBHostDeviceClassName)) return item == DeviceService || item == ForeignDevice;
    assert(!strcmp(cls, kIOUSBHostInterfaceClassName));
    return item == HciService || item == ScoService || item == DuplicateService ||
           item == IsoService || item == MalformedService;
}

static kern_return_t children_of(io_service_t item, const char *plane, io_iterator_t *iterator)
{
    assert(item == DeviceService && !strcmp(plane, kIOServicePlane));
    assert(opens == 2 && sends == 3 && commands_offset == 70 && !child_index);
    *iterator = ChildIterator;
    ++refs[ChildIterator];
    return 0;
}

static io_service_t next_child(io_iterator_t iterator)
{
    assert(iterator == ChildIterator && refs[iterator]);
    const io_service_t children[] = {
        Composite, HciService, ScoService, IsoService, MalformedService, DuplicateService
    };
    while (child_index < sizeof children / sizeof *children) {
        io_service_t item = children[child_index++];
        if (item == ScoService && test == ScoMissing) continue;
        if (item == DuplicateService && test != ScoDuplicate) continue;
        ++refs[item];
        return item;
    }
    return IO_OBJECT_NULL;
}

static bool valid_iterator(io_iterator_t iterator)
{
    assert(iterator == ChildIterator && refs[iterator]);
    return test != ScoInvalidIterator;
}

static void release_object(io_object_t item)
{
    assert(item < ServiceCount && refs[item]);
    --refs[item];
}

// Advance the shared deadline without scheduling sleeps.
static uint64_t test_clock(clockid_t id)
{
    return clock_gettime_nsec_np(id) + UINT64_C(1000000) * atomic_load(&elapsed_ms);
}

#define clock_gettime_nsec_np test_clock
#define IORegistryEntryIDMatching match_id
#define IOServiceGetMatchingService(port, match) lookup(match)
#define IORegistryEntryCreateCFProperty property
#define IORegistryEntryGetRegistryEntryID(item, id) (*(id) = original + (test == WrongID), 0)
#define IOObjectConformsTo conforms
#define IORegistryEntryGetParentEntry parent_entry
#define IORegistryEntryGetChildIterator children_of
#define IOIteratorNext next_child
#define IOIteratorIsValid valid_iterator
#define IOObjectIsEqualTo(a, b) ((a) == (b))
#define IOObjectRelease release_object
#define IOCreatePlugInInterfaceForService create_plugin
#include "../runtime/qcom_macos_bt_compat.c"
#undef clock_gettime_nsec_np

_Static_assert(QCOM_MACOS_BT_COMPAT_CLOSE == 14 && QCOM_MACOS_BT_COMPAT_DONE == 15 &&
               QCOM_MACOS_BT_COMPAT_COMMANDS_READ == 16 && QCOM_MACOS_BT_COMPAT_COMMANDS_CONTROL == 17 &&
               QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT == 18 && QCOM_MACOS_BT_COMPAT_SCO_MATCH == 19 &&
               QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS == 20 && QCOM_MACOS_BT_COMPAT_SCO_OPEN == 21 &&
               QCOM_MACOS_BT_COMPAT_SCO_ZERO == 22 && QCOM_MACOS_BT_COMPAT_SCO_IDLE == 23 &&
               QCOM_MACOS_BT_COMPAT_SCO_ARM == 24 && QCOM_MACOS_BT_COMPAT_SCO_ACTIVE == 25,
               "USB 942 diagnostic stage numbers");

struct endpoint {
    CFRunLoopSourceRef source;
    IOAsyncCallback1 callback;
    void *context;
    bool aborted;
};
static struct endpoint tx, rx;
static uint8_t *buffer;
static bool more;
static volatile sig_atomic_t cancel;
static atomic_bool allow_late;
static IOUSBInterfaceInterface942 *iface, *sco;
static IOUSBDeviceInterface942 *dev;

static const UInt16 packet_bytes[] = {0, 9, 17, 25, 33, 49, 63};
static const UInt8 pass[] = {0, 1, 2, 3, 4, 5, 6, 0};
static struct sco_trace {
    unsigned descriptors, selections, readbacks, counts, pipes, arms, drains;
    UInt8 alt;
    bool restoring, restore_read;
} trace;

static void cancel_probe(void)
{
    pthread_mutex_lock(&lock);
    cancel = 1;
    pthread_mutex_unlock(&lock);
}

static void wait_for_return(void)
{
    uint64_t limit = ticks() + 3000;
    while (!atomic_load(&allow_late) && ticks() < limit)
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    assert(atomic_load(&allow_late));
}

static unsigned packet_size(void)
{
    return test == WholeCommands ? 128 : 64;
}

static size_t commands_packet(void)
{
    uint8_t event[70] = {0x0e, 68, 1, 2, 0x10, 0, [6 + 5] = 0x80, [6 + 14] = 0x08};
    if (test == CommandsStatusError || test == CommandsStatusOnly || (test == Split && !commands_offset)) {
        const uint8_t status[] = {0x0f, 4, test == CommandsStatusError, 1, 2, 0x10};
        memcpy(buffer, status, sizeof status);
        if (test != Split) return sizeof status;
        // Coalesce Command Status with just the first byte of Command Complete.
        buffer[sizeof status] = event[commands_offset++];
        more = true;
        return sizeof status + 1;
    }
    if (test == CommandsCompleteError) event[1] = 4;
    if (test == CommandsCompleteError || test == CommandsLongError) event[5] = 1;
    if (test == CommandsBadLength) --event[1];
    if (test == CommandsNoCredit) event[2] = 0;
    if (test == CommandsEmpty) memset(event + 6, 0, 64);
    if (test == CommandsFilled) memset(event + 6, 0xff, 64);
    if (test == CommandsNoReset) event[6 + 5] = 0;
    if (test == CommandsNoVersion) event[6 + 14] = 0;
    if (test == CommandsWrongOpcode) event[3] = 3;

    size_t total = 2u + event[1];
    assert(commands_offset < total);
    size_t n = total - commands_offset;
    if (n > packet_size()) n = packet_size();
    // Put the two required capability bits in different fragments.
    if (test == Split && commands_offset == 1) n = 12;
    memcpy(buffer, event + commands_offset, n);
    commands_offset += n;
    more = commands_offset < total && test != CommandsTimeout;
    if (test == CommandsDeadline && !more) atomic_store(&elapsed_ms, 1050);
    return n;
}

static size_t packet(void)
{
    const uint8_t reset[] = {0x0e, 4, 1, 3, 0x0c, 0};
    const uint8_t version[] = {0x0e, 12, 1, 1, 0x10, 0, 13, 1, 2, 13, 70, 0, 3, 4};
    const uint8_t status[] = {0x0f, 4, 0, 1, 3, 0x0c};
    if (test == Oversize) return 65;
    if (test == OnlyStatus) {
        memcpy(buffer, status, sizeof status);
        return sizeof status;
    }
    if (sends == 1) {
        if (test == Split && reads == 1) {
            buffer[0] = 0x0e;
            more = true;
            return 1;
        }
        if (test == Split) {
            // Finish an unrelated completion, then deliver the requested one.
            memcpy(buffer, version + 1, sizeof version - 1);
            memcpy(buffer + sizeof version - 1, reset, sizeof reset);
            return sizeof version - 1 + sizeof reset;
        }
        memcpy(buffer, reset, sizeof reset);
        if (test == BadStatus) buffer[5] = 1;
        if (test == HardwareError) buffer[0] = 0x10;
        if (test == BadLength) buffer[1] = 3;
        if (test == StaleVersion) {
            memcpy(buffer + sizeof reset, version, sizeof version);
            return sizeof reset + sizeof version;
        }
        return sizeof reset;
    }
    if (sends == 3) return commands_packet();
    assert(sends == 2);
    if (test == CommandsDeadline || test == ScoDeadline) atomic_store(&elapsed_ms, 600);
    memcpy(buffer, version, sizeof version);
    if (test == WrongHCI) buffer[6] = 12;
    if (test == WrongVendor) buffer[11] = 1;
    return sizeof version;
}

static void deliver(void *context)
{
    struct endpoint *ep = context;
    IOAsyncCallback1 callback = ep->callback;
    assert(callback && opens == 2);
    ep->callback = NULL;
    if (ep->aborted) {
        if (test == ScoLateDrain) {
            assert(ep == &rx && trace.selections == 16 && !trace.alt);
            atomic_store(&elapsed_ms, 1050);
            wait_for_return();
        }
        if (test == LateAbort || test == CommandsLateAbort || test == ScoLateAbort) wait_for_return();
        callback(ep->context, kIOReturnAborted, NULL);
        ++trace.drains;
        return;
    }
    if (ep == &tx) {
        IOReturn status = test == FailedControl ? kIOReturnNoDevice : 0;
        bool short_write = test == ShortControl || (test == CommandsShortControl && sends == 3);
        callback(ep->context, status, (void *)(uintptr_t)(short_write ? 2 : 3));
        if (rx.callback && !(test == StaleVersion && sends == 2)) CFRunLoopSourceSignal(rx.source);
    } else {
        bool failed = test == FailedRead || (test == CommandsTailFailure && commands_offset);
        if (failed) callback(ep->context, kIOReturnNoDevice, NULL);
        else callback(ep->context, 0, (void *)(uintptr_t)packet());
        if (tx.callback && !more) CFRunLoopSourceSignal(tx.source);
    }
}

static IOReturn source(void *self, CFRunLoopSourceRef *out)
{
    if (test == SourceFailure && self == &iface) return kIOReturnNoMemory;
    struct endpoint *ep = self == &iface ? &rx : &tx;
    CFRunLoopSourceContext ctx = {.info = ep, .perform = deliver};
    *out = ep->source = CFRunLoopSourceCreate(NULL, 0, &ctx);
    return 0;
}

static IOReturn read_async(void *self, UInt8 pipe, void *data, UInt32 size,
                           IOAsyncCallback1 callback, void *context)
{
    assert(self == &iface && pipe == 2 && size == packet_size() && !rx.callback);
    assert(CFRunLoopContainsSource(CFRunLoopGetCurrent(), rx.source, kCFRunLoopDefaultMode));
    if (opens == 3) {
        assert(!tx.callback && sends == 3 && commands_offset == 70 && !trace.arms);
        assert(trace.selections == sizeof pass && !trace.alt && trace.readbacks == 9);
        assert(trace.counts == 6 && trace.pipes == 12);
        ++trace.arms;
        if (test == ScoArmError) return kIOReturnNoDevice;
        if (test == ScoEarlyRead) {
            callback(context, 0, NULL);
            return 0;
        }
        if (test == ScoCancelArmed) cancel_probe();
    } else {
        assert(opens == 2);
    }
    ++reads;
    if (test == ArmFailure || (test == CommandsArmFailure && sends == 2)) return kIOReturnNoDevice;
    if (test == EarlyRead) {
        callback(context, 0, NULL);
        return 0;
    }
    buffer = data;
    rx.callback = callback;
    rx.context = context;
    if (test == CancelArmed || (test == CommandsLateAbort && commands_offset)) cancel_probe();
    else if (more) CFRunLoopSourceSignal(rx.source);
    more = false;
    return 0;
}

static IOReturn send_async(void *self, IOUSBDevRequest *request, IOAsyncCallback1 callback, void *context)
{
    assert(self == &dev && rx.callback && !tx.callback && sends < 3);
    assert(CFRunLoopContainsSource(CFRunLoopGetCurrent(), tx.source, kCFRunLoopDefaultMode));
    assert(request->bmRequestType == 0x21 && !request->bRequest && !request->wValue &&
           !request->wIndex && request->wLength == 3);
    const uint8_t expected[][3] = {{3, 0x0c, 0}, {1, 0x10, 0}, {2, 0x10, 0}};
    assert(!memcmp(request->pData, expected[sends], 3));
    ++sends;
    if (test == SubmitFailure || test == BadAbort || (test == CommandsSubmitFailure && sends == 3))
        return kIOReturnNotPermitted;
    tx.callback = callback;
    tx.context = context;
    if (test == CancelBoth || test == LateAbort) cancel_probe();
    else if (test == EventFirst || test == FailedControl || test == FailedRead ||
             (test == CommandsShortControl && sends == 3)) CFRunLoopSourceSignal(rx.source);
    else if (test != Timeout) CFRunLoopSourceSignal(tx.source);
    return 0;
}

static IOReturn abort_transfer(struct endpoint *ep)
{
    assert(ep->callback && !ep->aborted && opens == 2);
    ep->aborted = true;
    ++aborts;
    CFRunLoopSourceSignal(ep->source);
    return test == BadAbort || test == ScoAbortError ? kIOReturnNoDevice : 0;
}

static IOReturn abort_zero(void *self)
{
    assert(self == &dev);
    return abort_transfer(&tx);
}

static IOReturn abort_read(void *self, UInt8 pipe)
{
    assert(self == &iface && pipe == 2);
    return abort_transfer(&rx);
}

static IOReturn open_client(void *self)
{
    if (self == &sco) {
        assert(opens == 2 && trace.descriptors == 0xfff && !rx.callback && !tx.callback);
        if (test == ScoBusy) return kIOReturnExclusiveAccess;
        ++opens;
        return 0;
    }
    assert(self == (opens ? (void *)&iface : (void *)&dev));
    if ((!opens && test == BusyDevice) || (opens && test == BusyInterface)) return kIOReturnExclusiveAccess;
    if (test == LateOpen) {
        assert(self == &dev);
        wait_for_return();
    }
    ++opens;
    return 0;
}

static IOReturn close_client(void *self)
{
    if (self == &sco) {
        assert(opens == 3 && !tx.callback);
        assert(!trace.alt || test == ScoAlreadyActive || test == ScoRestoreError || test == ScoRestoreMismatch);
        --opens;
        return test == ScoCloseError ? kIOReturnNotPermitted : 0;
    }
    assert(!rx.callback && !tx.callback && opens && trace.drains == aborts);
    assert(self == (opens == 2 ? (void *)&iface : (void *)&dev));
    --opens;
    return test == BadClose ? kIOReturnNoDevice : 0;
}

static IOReturn pipes(void *self, UInt8 i, UInt8 *dir, UInt8 *number, UInt8 *type,
                      UInt16 *size, UInt8 *interval)
{
    assert(self == &iface && i && i <= 3);
    *dir = i == 3 ? kUSBOut : kUSBIn;
    *number = i == 2 ? 1 : 2;
    *type = i == 2 && test != WrongPipe ? kUSBInterrupt : kUSBBulk;
    *size = test == BadSize ? 1025 : packet_size();
    *interval = 1;
    return 0;
}

static IOReturn number(void *self, UInt8 *n) { assert(self == &iface); *n = test == OtherInterface; return 0; }
static IOReturn cls(void *self, UInt8 *n) { assert(self == &iface); *n = test == WrongClass ? 0 : 0xe0; return 0; }
static IOReturn one(void *self, UInt8 *n) { assert(self == &iface); *n = 1; return 0; }
static IOReturn count(void *self, UInt8 *n) { assert(self == &iface); *n = 3; return 0; }
static IOReturn device(void *self, io_service_t *n)
{
    assert(self == &iface || self == &sco);
    bool foreign = self == &iface ? test == OtherDevice : test == ScoOtherDevice;
    *n = foreign ? ForeignDevice : DeviceService;
    return 0;
}
static IOReturn vid(void *self, UInt16 *n) { assert(self == &dev); *n = test == WrongVID ? 0 : 0x0e8d; return 0; }
static IOReturn pid(void *self, UInt16 *n) { assert(self == &dev); *n = test == WrongPID ? 0 : 0x7925; return 0; }

static IOReturn sco_number(void *self, UInt8 *n) { assert(self == &sco); *n = test != ScoWrongNumber; return 0; }
static IOReturn sco_class(void *self, UInt8 *n) { assert(self == &sco); *n = test == ScoWrongClass ? 0 : 0xe0; return 0; }
static IOReturn sco_subclass(void *self, UInt8 *n) { assert(self == &sco); *n = test != ScoWrongSubclass; return 0; }
static IOReturn sco_protocol(void *self, UInt8 *n) { assert(self == &sco); *n = test != ScoWrongProtocol; return 0; }

static IOReturn descriptor(void *self, UInt8 alt, UInt8 endpoint, UInt8 dir,
                           UInt8 *type, UInt16 *size, UInt8 *interval)
{
    assert(self == &sco && opens == 2 && endpoint == 3 && dir <= 1 && alt >= 1 && alt <= 6);
    unsigned bit = 1u << (2 * (alt - 1) + dir);
    assert(!(trace.descriptors & bit));
    trace.descriptors |= bit;
    *type = kUSBIsoc;
    *size = packet_bytes[alt];
    *interval = 4;
    if (alt == 6 && dir == kUSBIn) {
        if (test == ScoDescriptorError) return kIOReturnNoDevice;
        if (test == ScoDescriptorType) *type = kUSBBulk;
        if (test == ScoDescriptorSize) --*size;
        if (test == ScoDescriptorInterval) --*interval;
    }
    return 0;
}

static IOReturn get_alt(void *self, UInt8 *alt)
{
    assert(self == &sco && opens == 3);
    if (trace.restoring) {
        assert(!trace.restore_read);
        trace.restore_read = true;
    } else {
        assert(trace.readbacks == trace.selections);
        ++trace.readbacks;
        if (!trace.selections && test == ScoInitialError) return kIOReturnNoDevice;
        if (!trace.selections && test == ScoAlreadyActive) trace.alt = 2;
        if (trace.alt == 3 && test == ScoAltError) return kIOReturnNoDevice;
        if (trace.alt == 3 && test == ScoAltMismatch) trace.alt = 2;
    }
    *alt = trace.alt;
    return 0;
}

static IOReturn set_alt(void *self, UInt8 alt)
{
    assert(self == &sco && opens == 3 && !tx.callback && !trace.restoring);
    unsigned index = trace.selections % sizeof pass;
    bool active = trace.selections >= sizeof pass;
    assert((rx.callback != NULL) == active && trace.arms == (unsigned)active);
    // A failed selection can leave hardware at the requested alternate. The
    // extra zero must be read back, but must never advance either pass.
    if (!alt && trace.alt && index != sizeof pass - 1) {
        trace.restoring = true;
        if (test == ScoLateRestore) wait_for_return();
        if (test == ScoRestoreError) return kIOReturnNoDevice;
        if (test != ScoRestoreMismatch) trace.alt = 0;
        return 0;
    }
    assert(trace.selections < 2 * sizeof pass && alt == pass[index]);
    assert(trace.readbacks == trace.selections + 1 && trace.pipes == 2 * trace.counts);
    ++trace.selections;
    if (test == ScoZeroError && trace.selections == 1) return kIOReturnNotPermitted;
    if (test == ScoFinalZeroError && trace.selections == 16) return kIOReturnBusy;
    trace.alt = alt;
    if (alt == 2) atomic_fetch_add(&elapsed_ms, active ? 23 : 7);
    if (alt == 3 && !active && test == ScoIdleError) return kIOReturnNotPermitted;
    if (alt == 3 && active) {
        if (test == ScoRestoreError || test == ScoLateRestore) return kIOReturnNotPermitted;
        if (test == ScoCancelActive || test == ScoLateAbort) cancel_probe();
        if (test == ScoDeadline || test == ScoLateSelect) atomic_store(&elapsed_ms, 1050);
        if (test == ScoLateSelect) wait_for_return();
    }
    return 0;
}

static IOReturn sco_count(void *self, UInt8 *n)
{
    assert(self == &sco && opens == 3 && trace.alt && trace.readbacks == trace.selections + 1);
    assert(trace.counts == 6 * trace.arms + trace.alt - 1);
    assert(trace.pipes == 2 * trace.counts);
    ++trace.counts;
    *n = test == ScoCountError && trace.alt == 3 ? 1 : 2;
    return 0;
}

static IOReturn sco_pipes(void *self, UInt8 i, UInt8 *dir, UInt8 *number, UInt8 *type,
                          UInt16 *size, UInt8 *interval)
{
    assert(self == &sco && opens == 3 && trace.alt && i == 1 + trace.pipes % 2);
    assert(trace.pipes < 2 * trace.counts);
    ++trace.pipes;
    // Change pipe order across alternates and passes to expose cached directions.
    *dir = (trace.alt + i + trace.arms) % 2;
    *number = 3;
    *type = kUSBIsoc;
    *size = packet_bytes[trace.alt];
    *interval = 4;
    if (trace.arms && trace.alt == 3 && i == 2) {
        if (test == ScoPipeError) return kIOReturnNoDevice;
        if (test == ScoPipeNumber) *number = 2;
        if (test == ScoPipeType) *type = kUSBInterrupt;
        if (test == ScoPipeSize || test == ScoRestoreMismatch) ++*size;
        if (test == ScoPipeInterval) ++*interval;
        if (test == ScoDuplicateDirection) *dir ^= 1;
        if (test == ScoBadDirection) *dir = 2;
    }
    return 0;
}

static ULONG release(void *self)
{
    assert(self && clients);
    if (self == &plugin) {
        assert(plugin_service);
        plugin_service = IO_OBJECT_NULL;
    } else {
        assert(!opens);
    }
    return --clients;
}

static HRESULT query_client(void *self, REFIID uuid, LPVOID *out)
{
    assert(self == &plugin);
    bool is_device = plugin_service == DeviceService;
    CFUUIDBytes expected = CFUUIDGetUUIDBytes(is_device ? kIOUSBDeviceInterfaceID942 : kIOUSBInterfaceInterfaceID942);
    assert(!memcmp(&uuid, &expected, sizeof uuid));
    if (test == No942 || (test == ScoNo942 && plugin_service == ScoService)) return E_NOINTERFACE;
    if ((is_device && test == NullDevice) || (plugin_service == ScoService && test == ScoNull)) return S_OK;
    if (is_device) *out = &dev;
    else *out = plugin_service == ScoService ? &sco : &iface;
    ++clients;
    return S_OK;
}

static kern_return_t create_plugin(io_service_t service, CFUUIDRef type, CFUUIDRef uuid,
                                   IOCFPlugInInterface ***out, SInt32 *score)
{
    const io_service_t order[] = {HciService, DeviceService, ScoService};
    assert(clients < 3 && service == order[clients] && !plugin_service);
    assert(service == DeviceService || refs[service]);
    assert(CFEqual(uuid, kIOCFPlugInInterfaceID));
    assert(CFEqual(type, service == DeviceService ? kIOUSBDeviceUserClientTypeID : kIOUSBInterfaceUserClientTypeID));
    plugin_service = service;
    *score = 1;
    *out = &plugin;
    ++clients;
    return 0;
}

static struct qcom_macos_bt_compat_result run_case(enum scenario scenario, int expected, int stage,
                                             unsigned sent, unsigned cancelled, int cleanup)
{
    test = scenario;
    tx = rx = (struct endpoint){0};
    trace = (struct sco_trace){0};
    child_index = 0;
    atomic_store(&allow_late, false);
    atomic_store(&elapsed_ms, 0);
    cancel = 0;
    reads = sends = aborts = 0;
    commands_offset = 0;
    more = false;
    bool late = cleanup == -ETIMEDOUT;
    bool simulated_deadline = test == CommandsDeadline || test == ScoDeadline ||
                              test == ScoLateSelect || test == ScoLateDrain;
    unsigned ms = expected == -ETIMEDOUT && !simulated_deadline ? 60 : 1000;
    struct qcom_macos_bt_compat_result out;
    uint64_t begin = ticks();
    int rc = qcom_macos_bt_compat(original, &cancel, ms, &out);
    assert(rc == expected && out.stage == stage && ticks() - begin < ms + 500);
    assert(out.cleanup_rc == cleanup);
    if (late) {
        assert(!out.usb_status);
        assert(!out.reset && !out.version && !out.hci && !out.vendor && !out.commands);
        assert(!out.idle && !out.active && !out.max_ms);
        struct qcom_macos_bt_compat_result busy;
        assert(qcom_macos_bt_compat(original, NULL, ms, &busy) == -EBUSY);
        assert(busy.stage == QCOM_MACOS_BT_COMPAT_MATCH && !busy.cleanup_rc && !busy.usb_status);
        assert(!busy.reset && !busy.version && !busy.hci && !busy.vendor && !busy.commands);
        assert(!busy.idle && !busy.active && !busy.max_ms);
        atomic_store(&allow_late, true);
        pthread_mutex_lock(&lock);
        while (state != Idle) {
            struct timespec wait = {.tv_sec = 2};
            assert(!pthread_cond_timedwait_relative_np(&finished, &lock, &wait));
        }
        pthread_mutex_unlock(&lock);
    }
    for (unsigned i = 0; i < ServiceCount; ++i) assert(!refs[i]);
    assert(!plugin_service && !clients && !opens && !tx.callback && !rx.callback);
    assert(sends == sent && aborts == cancelled && trace.drains == cancelled);
    bool reached_sco = stage == QCOM_MACOS_BT_COMPAT_DONE || stage == QCOM_MACOS_BT_COMPAT_CLOSE ||
                       stage >= QCOM_MACOS_BT_COMPAT_SCO_MATCH;
    assert((child_index != 0) == reached_sco && out.commands == (reached_sco && !late));
    assert(out.reset == (sent >= 2 && !late));
    assert(out.version == ((stage == QCOM_MACOS_BT_COMPAT_COMMANDS_READ || sent == 3) && !late));
    if (out.version) assert(out.hci == 13 && out.vendor == 70);
    else if (test == WrongHCI) assert(out.hci == 12 && out.vendor == 70);
    else if (test == WrongVendor) assert(out.hci == 13 && out.vendor == 326);
    else assert(!out.hci && !out.vendor);
    if (!reached_sco) assert(!out.idle && !out.active && !out.max_ms && !trace.descriptors);
    if (stage == QCOM_MACOS_BT_COMPAT_DONE || stage == QCOM_MACOS_BT_COMPAT_CLOSE) {
        if (!late) assert(out.idle == 8 && out.active == 8 && out.max_ms >= 23);
        assert(trace.selections == 16 && trace.readbacks == 17 && trace.counts == 12 && trace.pipes == 24);
        assert(trace.arms == 1 && !trace.alt && !trace.restoring);
    }
    if (test == Normal || test == EventFirst) assert(reads == 5 && commands_offset == 70);
    if (test == Split) assert(reads == 7 && commands_offset == 70);
    if (test == WholeCommands) assert(reads == 4 && commands_offset == 70);
    if (test == CommandsTimeout || test == CommandsLateAbort) assert(reads == 4 && commands_offset == 64);
    if (test == CommandsDeadline) assert(commands_offset == 70 && !out.cleanup_rc);
    return out;
}

static void run(enum scenario scenario, int expected, int stage, unsigned sent, unsigned cancelled)
{
    int cleanup = 0;
    if (scenario == BadAbort || scenario == BadClose) cleanup = -ENODEV;
    if (scenario == LateAbort || scenario == LateOpen || scenario == CommandsLateAbort) cleanup = -ETIMEDOUT;
    struct qcom_macos_bt_compat_result out = run_case(scenario, expected, stage, sent, cancelled, cleanup);
    IOReturn status = 0;
    if (scenario == BusyDevice || scenario == BusyInterface) status = kIOReturnExclusiveAccess;
    if (scenario == SourceFailure) status = kIOReturnNoMemory;
    if (scenario == SubmitFailure || scenario == CommandsSubmitFailure || scenario == BadAbort)
        status = kIOReturnNotPermitted;
    if (scenario == ArmFailure || scenario == FailedControl || scenario == FailedRead ||
        scenario == CommandsArmFailure || scenario == CommandsTailFailure || scenario == BadClose)
        status = kIOReturnNoDevice;
    assert(out.usb_status == status);
}

static void run_sco(enum scenario scenario, int expected, int stage, IOReturn status,
                    unsigned idle, unsigned active, int cleanup)
{
    bool armed = stage == QCOM_MACOS_BT_COMPAT_SCO_ACTIVE || stage == QCOM_MACOS_BT_COMPAT_CLOSE ||
                 scenario == ScoCancelArmed;
    struct qcom_macos_bt_compat_result out = run_case(scenario, expected, stage, 3, armed, cleanup);
    assert(out.usb_status == status && out.idle == idle && out.active == active);
    assert(trace.arms == (armed || stage == QCOM_MACOS_BT_COMPAT_SCO_ARM));
    if (stage == QCOM_MACOS_BT_COMPAT_SCO_MATCH) assert(!trace.descriptors);
    if (stage == QCOM_MACOS_BT_COMPAT_SCO_OPEN || stage == QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS)
        assert(trace.descriptors == 0xfff);
    if (stage == QCOM_MACOS_BT_COMPAT_SCO_IDLE || stage == QCOM_MACOS_BT_COMPAT_SCO_ACTIVE) {
        unsigned attempts = stage == QCOM_MACOS_BT_COMPAT_SCO_IDLE ? 4 : 12;
        if (scenario == ScoFinalZeroError) attempts = 16;
        assert(trace.selections == attempts && trace.restoring);
        assert(trace.restore_read == (scenario != ScoRestoreError));
    } else if (stage == QCOM_MACOS_BT_COMPAT_SCO_ARM) {
        assert(trace.selections == 8 && !trace.restoring);
    } else if (stage != QCOM_MACOS_BT_COMPAT_CLOSE) {
        assert(trace.selections == (stage == QCOM_MACOS_BT_COMPAT_SCO_ZERO) && !trace.restoring);
    }
    if (!trace.selections) assert(!out.max_ms);
    if (idle >= 3) assert(out.max_ms >= 7);
    if (active >= 3) assert(out.max_ms >= 23);
    // Version consumed 600 ms, the two earlier selections 7 and 23 ms.
    if (scenario == ScoDeadline) assert(out.max_ms >= 420);
}

int main(void)
{
    plugin = &(IOCFPlugInInterface){.QueryInterface = query_client, .Release = release};
    iface = &(IOUSBInterfaceInterface942){
        .GetInterfaceNumber = number, .GetInterfaceClass = cls, .GetInterfaceSubClass = one,
        .GetInterfaceProtocol = one, .GetDevice = device, .USBInterfaceOpen = open_client,
        .GetNumEndpoints = count, .GetPipeProperties = pipes, .CreateInterfaceAsyncEventSource = source,
        .ReadPipeAsync = read_async, .AbortPipe = abort_read, .USBInterfaceClose = close_client, .Release = release
    };
    sco = &(IOUSBInterfaceInterface942){
        .GetInterfaceNumber = sco_number, .GetInterfaceClass = sco_class,
        .GetInterfaceSubClass = sco_subclass, .GetInterfaceProtocol = sco_protocol, .GetDevice = device,
        .GetEndpointProperties = descriptor, .USBInterfaceOpen = open_client,
        .GetAlternateSetting = get_alt, .SetAlternateInterface = set_alt,
        .GetNumEndpoints = sco_count, .GetPipeProperties = sco_pipes,
        .USBInterfaceClose = close_client, .Release = release
    };
    dev = &(IOUSBDeviceInterface942){
        .GetDeviceVendor = vid, .GetDeviceProduct = pid, .USBDeviceOpen = open_client,
        .CreateDeviceAsyncEventSource = source, .DeviceRequestAsync = send_async,
        .USBDeviceAbortPipeZero = abort_zero, .USBDeviceClose = close_client, .Release = release
    };
    struct qcom_macos_bt_compat_result out;
    assert(qcom_macos_bt_compat(0, NULL, 100, &out) == -EINVAL);
    assert(qcom_macos_bt_compat(original, NULL, 0, &out) == -EINVAL);
    assert(qcom_macos_bt_compat(original, NULL, 1, NULL) == -EINVAL);
    cancel = 1;
    assert(qcom_macos_bt_compat(original, &cancel, 100, &out) == -ECANCELED);
    run(Missing, -ENODEV, QCOM_MACOS_BT_COMPAT_MATCH, 0, 0);
    run(WrongID, -ENODEV, QCOM_MACOS_BT_COMPAT_MATCH, 0, 0);
    run(OtherInterface, -ENODEV, QCOM_MACOS_BT_COMPAT_INTERFACE, 0, 0);
    run(WrongClass, -ENODEV, QCOM_MACOS_BT_COMPAT_INTERFACE, 0, 0);
    run(OtherDevice, -ENODEV, QCOM_MACOS_BT_COMPAT_INTERFACE, 0, 0);
    run(WrongVID, -ENODEV, QCOM_MACOS_BT_COMPAT_DEVICE, 0, 0);
    run(WrongPID, -ENODEV, QCOM_MACOS_BT_COMPAT_DEVICE, 0, 0);
    run(No942, -ENOTSUP, QCOM_MACOS_BT_COMPAT_INTERFACE, 0, 0);
    run(NullDevice, -ENOTSUP, QCOM_MACOS_BT_COMPAT_DEVICE, 0, 0);
    run(OwnedInterface, -EBUSY, QCOM_MACOS_BT_COMPAT_MATCH, 0, 0);
    run(OwnedDevice, -EBUSY, QCOM_MACOS_BT_COMPAT_DEVICE, 0, 0);
    run(BusyDevice, -EBUSY, QCOM_MACOS_BT_COMPAT_OPEN_DEVICE, 0, 0);
    run(BusyInterface, -EBUSY, QCOM_MACOS_BT_COMPAT_OPEN_INTERFACE, 0, 0);
    run(WrongPipe, -EPROTO, QCOM_MACOS_BT_COMPAT_PIPE, 0, 0);
    run(BadSize, -EPROTO, QCOM_MACOS_BT_COMPAT_PIPE, 0, 0);
    run(SourceFailure, -EIO, QCOM_MACOS_BT_COMPAT_SOURCES, 0, 0);
    puts("PASS registry, same device, 942, exclusive opens, interrupt pipe and partial cleanup");
    run(Normal, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    run(EventFirst, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    run(Split, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    run(WholeCommands, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    run(ArmFailure, -ENODEV, QCOM_MACOS_BT_COMPAT_RESET_READ, 0, 0);
    run(EarlyRead, -EPROTO, QCOM_MACOS_BT_COMPAT_RESET_READ, 0, 0);
    run(SubmitFailure, -EACCES, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 1);
    run(ShortControl, -EIO, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 1);
    run(FailedControl, -ENODEV, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 0);
    run(FailedRead, -ENODEV, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 1);
    run(Oversize, -EOVERFLOW, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 0);
    run(BadStatus, -EIO, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 0);
    run(HardwareError, -EIO, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 0);
    run(BadLength, -EPROTO, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 0);
    run(WrongHCI, -EPROTO, QCOM_MACOS_BT_COMPAT_VERSION_EVENT, 2, 0);
    run(WrongVendor, -EPROTO, QCOM_MACOS_BT_COMPAT_VERSION_EVENT, 2, 0);
    run(StaleVersion, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_VERSION_EVENT, 2, 1);
    run(OnlyStatus, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_RESET_EVENT, 1, 1);
    puts("PASS pre-armed 0x21 commands, completion order, framing and strict HCI validation");
    run(CommandsArmFailure, -ENODEV, QCOM_MACOS_BT_COMPAT_COMMANDS_READ, 2, 0);
    run(CommandsSubmitFailure, -EACCES, QCOM_MACOS_BT_COMPAT_COMMANDS_CONTROL, 3, 1);
    run(CommandsShortControl, -EIO, QCOM_MACOS_BT_COMPAT_COMMANDS_CONTROL, 3, 0);
    run(CommandsTailFailure, -ENODEV, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsCompleteError, -EIO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsLongError, -EIO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsStatusError, -EIO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsStatusOnly, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 1);
    run(CommandsBadLength, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsNoCredit, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsEmpty, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsFilled, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsNoReset, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsNoVersion, -EPROTO, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsWrongOpcode, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 1);
    run(CommandsTimeout, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 1);
    run(CommandsDeadline, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 0);
    run(CommandsLateAbort, -ECANCELED, QCOM_MACOS_BT_COMPAT_COMMANDS_EVENT, 3, 1);
    puts("PASS 0x1002 70-byte completion, fragments, status, capabilities, shared deadline and cleanup");
    const enum scenario no_match[] = {
        ScoMissing, ScoDuplicate, ScoInvalidIterator, ScoOtherDevice, ScoWrongNumber,
        ScoWrongClass, ScoWrongSubclass, ScoWrongProtocol
    };
    for (size_t i = 0; i < sizeof no_match / sizeof *no_match; ++i)
        run_sco(no_match[i], -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_MATCH, 0, 0, 0, 0);
    run_sco(ScoOwned, -EBUSY, QCOM_MACOS_BT_COMPAT_SCO_MATCH, 0, 0, 0, 0);
    run_sco(ScoNo942, -ENOTSUP, QCOM_MACOS_BT_COMPAT_SCO_MATCH, 0, 0, 0, 0);
    run_sco(ScoNull, -ENOTSUP, QCOM_MACOS_BT_COMPAT_SCO_MATCH, 0, 0, 0, 0);
    run_sco(ScoDescriptorError, -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS, kIOReturnNoDevice, 0, 0, 0);
    run_sco(ScoDescriptorType, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS, 0, 0, 0, 0);
    run_sco(ScoDescriptorSize, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS, 0, 0, 0, 0);
    run_sco(ScoDescriptorInterval, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_DESCRIPTORS, 0, 0, 0, 0);
    run_sco(ScoBusy, -EBUSY, QCOM_MACOS_BT_COMPAT_SCO_OPEN, kIOReturnExclusiveAccess, 0, 0, 0);
    run_sco(ScoAlreadyActive, -EBUSY, QCOM_MACOS_BT_COMPAT_SCO_OPEN, 0, 0, 0, 0);
    run_sco(ScoInitialError, -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_OPEN, kIOReturnNoDevice, 0, 0, 0);
    puts("PASS unique IF1 on the HCI device, 942 identity, bidirectional descriptors and exclusive open");
    run_sco(ScoZeroError, -EACCES, QCOM_MACOS_BT_COMPAT_SCO_ZERO, kIOReturnNotPermitted, 0, 0, 0);
    run_sco(ScoIdleError, -EACCES, QCOM_MACOS_BT_COMPAT_SCO_IDLE, kIOReturnNotPermitted, 3, 0, 0);
    run_sco(ScoAltMismatch, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_IDLE, 0, 3, 0, 0);
    run_sco(ScoAltError, -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_IDLE, kIOReturnNoDevice, 3, 0, 0);
    run_sco(ScoCountError, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_IDLE, 0, 3, 0, 0);
    run_sco(ScoArmError, -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_ARM, kIOReturnNoDevice, 8, 0, 0);
    run_sco(ScoEarlyRead, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_ARM, 0, 8, 0, 0);
    run_sco(ScoPipeError, -ENODEV, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, kIOReturnNoDevice, 8, 3, 0);
    const enum scenario bad_pipe[] = {
        ScoPipeNumber, ScoPipeType, ScoPipeSize, ScoPipeInterval, ScoDuplicateDirection, ScoBadDirection
    };
    for (size_t i = 0; i < sizeof bad_pipe / sizeof *bad_pipe; ++i)
        run_sco(bad_pipe[i], -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 8, 3, 0);
    puts("PASS idle and IF0-armed 0..6..0 passes, alternate readback and live IN/OUT pipes");
    run_sco(ScoFinalZeroError, -EBUSY, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, kIOReturnBusy, 8, 7, 0);
    run_sco(ScoRestoreError, -EACCES, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, kIOReturnNotPermitted, 8, 3, -ENODEV);
    run_sco(ScoRestoreMismatch, -EPROTO, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 8, 3, -EPROTO);
    run_sco(ScoCloseError, -EACCES, QCOM_MACOS_BT_COMPAT_CLOSE, kIOReturnNotPermitted, 8, 8, -EACCES);
    run_sco(ScoAbortError, -ENODEV, QCOM_MACOS_BT_COMPAT_CLOSE, kIOReturnNoDevice, 8, 8, -ENODEV);
    run_sco(ScoCancelArmed, -ECANCELED, QCOM_MACOS_BT_COMPAT_SCO_ARM, 0, 8, 0, 0);
    run_sco(ScoCancelActive, -ECANCELED, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 8, 4, 0);
    run_sco(ScoDeadline, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 8, 4, 0);
    run_sco(ScoLateSelect, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 0, 0, -ETIMEDOUT);
    run_sco(ScoLateRestore, -EACCES, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 0, 0, -ETIMEDOUT);
    run_sco(ScoLateAbort, -ECANCELED, QCOM_MACOS_BT_COMPAT_SCO_ACTIVE, 0, 0, 0, -ETIMEDOUT);
    run_sco(ScoLateDrain, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_CLOSE, 0, 0, 0, -ETIMEDOUT);
    run(Normal, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    puts("PASS SCO restore, first USB error, shared deadline, late selection, IF0 drain and retry");
    run(Timeout, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 2);
    run(CancelArmed, -ECANCELED, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 0, 1);
    run(CancelBoth, -ECANCELED, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 2);
    run(BadAbort, -EACCES, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 1);
    run(BadClose, -ENODEV, QCOM_MACOS_BT_COMPAT_CLOSE, 3, 1);
    run(LateOpen, -ETIMEDOUT, QCOM_MACOS_BT_COMPAT_OPEN_DEVICE, 0, 0);
    run(LateAbort, -ECANCELED, QCOM_MACOS_BT_COMPAT_RESET_CONTROL, 1, 2);
    run(Normal, 0, QCOM_MACOS_BT_COMPAT_DONE, 3, 1);
    puts("PASS deadline, cancellation, abort, delayed drain, blocked reuse and clean retry");
    return 0;
}
