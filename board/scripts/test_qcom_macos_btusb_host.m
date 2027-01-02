// SPDX-License-Identifier: MIT
// Compile with the two protocol C files. Substitute the registry and USB
// interface before including the backend so this test never opens a device.
#import <IOUSBHost/IOUSBHost.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#import <IOKit/usb/USB.h>
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "../runtime/qcom_macos_btusb.h"
#include "../runtime/qcom_macos_radio_trial.h"

enum test_case {
    Missing, Attached, Duplicate, WrongDevice, WrongClass, WrongEndpoint, InterruptFailure,
    CancelOnAck, CancelOnClose, FailedAck, FailedStart, OpenException, TransferException,
    InvalidSessionID, ChangedID, ZeroID, LostID, ChangedAfterOpen, InvalidIterator, ExclusiveOwner, CancelOnOpen
};
enum close_fault { Clean, FailedAbort, BusyAbort, AbortException, DestroyException };
static enum test_case scenario;
static enum close_fault fault;
static unsigned lookups, notes;
static unsigned remaining, refs, opens, destroys, aborts, enables, clears;
static volatile sig_atomic_t cancel;
static char lines[8][256];
static const uint64_t registry_id = 0x123456789ULL;
static const uint8_t fw[161] = {[44] = 1, [100] = 160, [104] = 1, [112] = 1};

@interface OfflineInterface : NSObject
@property(readonly) io_service_t ioService;
@property(readonly) const IOUSBDeviceDescriptor *deviceDescriptor;
@property(readonly) const IOUSBConfigurationDescriptor *configurationDescriptor;
@property(readonly) const IOUSBInterfaceDescriptor *interfaceDescriptor;
- (instancetype)initWithIOService:(io_service_t)service options:(IOUSBHostObjectInitOptions)options
                            queue:(dispatch_queue_t)queue error:(NSError **)error
                  interestHandler:(IOUSBHostInterestHandler)handler;
- (IOUSBHostPipe *)copyPipeWithAddress:(NSUInteger)address error:(NSError **)error;
- (BOOL)sendDeviceRequest:(IOUSBDeviceRequest)request data:(NSMutableData *)data
         bytesTransferred:(NSUInteger *)done completionTimeout:(NSTimeInterval)timeout error:(NSError **)error;
- (void)destroy;
@end

static kern_return_t offline_match(mach_port_t port, CFDictionaryRef matching, io_iterator_t *out)
{
    assert(port == kIOMainPortDefault);
    assert(!refs && opens == destroys);
    NSDictionary *match = CFBridgingRelease(matching);
    assert([match[@"IOProviderClass"] isEqual:@"IOUSBHostInterface"]);
    assert(!match[@"idVendor"] && !match[@"idProduct"]);
    ++lookups;
    if (scenario != Missing) {
        *out = 1;
        ++refs;
        remaining = scenario == Duplicate ? 2 : 1;
        return KERN_SUCCESS;
    }
    *out = IO_OBJECT_NULL;
    return kIOReturnNotFound;
}

static io_service_t offline_next(io_iterator_t iterator)
{
    assert(iterator == 1);
    if (!remaining) return IO_OBJECT_NULL;
    ++refs;
    return 1 + remaining--;
}

static kern_return_t offline_parent(io_service_t item, const char *plane, io_service_t *parent)
{
    assert((item == 2 || item == 3) && !strcmp(plane, kIOServicePlane));
    ++refs;
    *parent = 4;
    return KERN_SUCCESS;
}

static CFTypeRef offline_property(io_service_t item, CFStringRef property, CFAllocatorRef alloc, IOOptionBits options)
{
    assert(alloc == kCFAllocatorDefault && !options);
    if (item == 2 || item == 3) {
        assert(CFEqual(property, CFSTR("bInterfaceNumber")));
        return CFBridgingRetain(@0);
    }
    assert(item == 4);
    if (CFEqual(property, CFSTR("idVendor"))) return CFBridgingRetain(@0x0e8d);
    assert(CFEqual(property, CFSTR("idProduct")));
    return CFBridgingRetain(scenario == WrongDevice ? @0x7922 : @0x7925);
}

static kern_return_t offline_id(io_service_t item, uint64_t *identifier)
{
    // The retained user client can expose a different handle for the same entry.
    assert((item == 2 && refs == 1) || (item == 5 && !refs && opens == destroys + 1));
    if (scenario == LostID) return kIOReturnNoDevice;
    *identifier = scenario == ZeroID ? 0 : registry_id;
    if (scenario == ChangedID || (item == 5 && scenario == ChangedAfterOpen))
        *identifier ^= UINT64_C(1) << 32;
    return KERN_SUCCESS;
}

static void offline_release(io_object_t item)
{
    assert(item && refs);
    --refs;
}

// Inject the protocol outcome at the host boundary. The C protocol tests
// cover scanning and ATT, while this test owns the entire USB lifetime.
static int probe_rc;
static int offline_probe(struct qcom_macos_btusb *bt, const uint8_t *image, size_t length,
                         struct qcom_macos_btusb_result *out)
{
    assert(bt->io.context && image == fw && length == sizeof fw);
    assert(!refs && opens == 1 && !destroys);
    if (scenario == TransferException) return qcom_macos_btusb_probe(bt, image, length, out);
    *out = (struct qcom_macos_btusb_result){.scan.stopped = 1, .stage = "done"};
    if (probe_rc) out->stage = probe_rc == -ENOENT ? "scan" : "att-read";
    return probe_rc;
}

#define IOServiceGetMatchingServices offline_match
#define IOIteratorNext offline_next
#define IOIteratorIsValid(iterator) ((iterator) == 1 && scenario != InvalidIterator)
#define IORegistryEntryGetParentEntry offline_parent
#define IORegistryEntryCreateCFProperty offline_property
#define IORegistryEntryGetRegistryEntryID offline_id
#define IOObjectConformsTo(item, name) ((item) == 4 && !strcmp(name, kIOUSBHostDeviceClassName))
#define IOObjectRelease offline_release
#define IOUSBHostInterface OfflineInterface
#define qcom_macos_btusb_probe offline_probe
#import "../runtime/qcom_macos_btusb_host.m"
#undef qcom_macos_btusb_probe
#undef IOUSBHostInterface
#undef IOObjectRelease
#undef IOObjectConformsTo
#undef IORegistryEntryGetRegistryEntryID
#undef IORegistryEntryCreateCFProperty
#undef IORegistryEntryGetParentEntry
#undef IOIteratorIsValid
#undef IOIteratorNext
#undef IOServiceGetMatchingServices

void qcom_macos_radio_note(const char *format, ...)
{
    assert(!strncmp(format, "[q8b-btusb] ", 12));
    if (strstr(format, "load=") || strstr(format, "stage=")) assert(!refs && opens == destroys);
    assert(notes < sizeof lines / sizeof lines[0]);
    va_list args;
    va_start(args, format);
    int n = vsnprintf(lines[notes], sizeof lines[notes], format, args);
    va_end(args);
    assert(n > 0 && (size_t)n < sizeof lines[notes]);
    ++notes;
}

@interface PacketPipe : NSObject {
    IOUSBHostIOSourceDescriptors _descriptors;
    NSMutableData *_packet;
    IOUSBHostCompletionHandler _completion;
}
@property BOOL fail;
@property BOOL completeOnEnqueue;
@property unsigned aborts;
@property uint8_t address;
- (void)complete:(IOReturn)status bytes:(NSUInteger)length;
@end

@implementation PacketPipe
- (const IOUSBHostIOSourceDescriptors *)descriptors
{
    _descriptors.descriptor.wMaxPacketSize = 16;
    _descriptors.descriptor.bEndpointAddress = _address ?: 0x81;
    _descriptors.descriptor.bmAttributes = !_address || _address == 0x81 ? 3 : 2;
    return &_descriptors;
}

- (BOOL)enqueueIORequestWithData:(NSMutableData *)data completionTimeout:(NSTimeInterval)timeout
                          error:(NSError **)error completionHandler:(IOUSBHostCompletionHandler)handler
{
    assert(!_completion && timeout == 0 && data.length == 16);
    if (_fail) {
        *error = [NSError errorWithDomain:IOUSBHostErrorDomain code:kIOReturnNoDevice userInfo:nil];
        return NO;
    }
    _packet = data;
    _completion = [handler copy];
    if (_completeOnEnqueue) {
        _completeOnEnqueue = NO;
        [self complete:kIOReturnSuccess bytes:7];
    }
    return YES;
}

- (void)complete:(IOReturn)status bytes:(NSUInteger)length
{
    assert(_completion);
    memset(_packet.mutableBytes, 0x5a, _packet.length);
    IOUSBHostCompletionHandler handler = _completion;
    _completion = nil;
    handler(status, length);
}

- (BOOL)abortWithOption:(IOUSBHostAbortOption)option error:(NSError **)error
{
    assert(option == IOUSBHostAbortOptionSynchronous);
    if (_completion) [self complete:kIOReturnAborted bytes:0];
    assert(!_completion);
    ++_aborts;
    ++aborts;
    if (fault == AbortException) [NSException raise:NSInternalInconsistencyException format:@"abort"];
    if (fault == FailedAbort || fault == BusyAbort) {
        IOReturn code = fault == BusyAbort ? kIOReturnBusy : kIOReturnNoDevice;
        *error = [NSError errorWithDomain:IOUSBHostErrorDomain code:code userInfo:nil];
        return NO;
    }
    return YES;
}

- (BOOL)clearStallWithError:(NSError **)error
{
    assert(error && aborts == 1);
    ++clears;
    return YES;
}
@end

@implementation OfflineInterface {
    uint8_t _op;
    PacketPipe *_events;
    BOOL _wrongEndpoint;
}
- (instancetype)initWithIOService:(io_service_t)service options:(IOUSBHostObjectInitOptions)options
                            queue:(dispatch_queue_t)queue error:(NSError **)error
                  interestHandler:(IOUSBHostInterestHandler)handler
{
    assert(service == 2 && options == IOUSBHostObjectInitOptionsNone && !queue && error && !handler);
    if (scenario == OpenException) [NSException raise:NSInternalInconsistencyException format:@"open"];
    if (scenario == ExclusiveOwner) {
        *error = [NSError errorWithDomain:IOUSBHostErrorDomain code:kIOReturnExclusiveAccess userInfo:nil];
        return nil;
    }
    if (scenario == CancelOnOpen) cancel = 1;
    ++opens;
    return [super init];
}

- (io_service_t)ioService
{
    return 5;
}

- (const IOUSBDeviceDescriptor *)deviceDescriptor
{
    static const IOUSBDeviceDescriptor device = {
        .bDeviceClass = 0xef, .bDeviceSubClass = 2, .bDeviceProtocol = 1,
        .idVendor = 0x0e8d, .idProduct = 0x7925, .bNumConfigurations = 1
    };
    return &device;
}

- (const IOUSBConfigurationDescriptor *)configurationDescriptor
{
    static const uint8_t config[] = {
        9, 2, 44, 0, 3, 1, 0, 0xe0, 0,
        8, 11, 0, 3, 0xe0, 1, 1, 0,
        9, 4, 0, 0, 3, 0xe0, 1, 1, 0,
        9, 4, 1, 0, 2, 0xe0, 1, 1, 0,
        9, 4, 2, 0, 2, 0xe0, 1, 1, 0
    };
    return (const IOUSBConfigurationDescriptor *)config;
}

- (const IOUSBInterfaceDescriptor *)interfaceDescriptor
{
    static const IOUSBInterfaceDescriptor other = {.bInterfaceClass = 0xff};
    static const IOUSBInterfaceDescriptor desc = {
        .bInterfaceNumber = 0, .bInterfaceClass = 0xe0, .bInterfaceSubClass = 1, .bInterfaceProtocol = 1
    };
    return scenario == WrongClass ? &other : &desc;
}

- (IOUSBHostPipe *)copyPipeWithAddress:(NSUInteger)address error:(NSError **)error
{
    assert(error && (address == 0x81 || address == 0x82 || address == 2));
    PacketPipe *pipe = [PacketPipe new];
    _wrongEndpoint = scenario == WrongEndpoint;
    pipe.address = _wrongEndpoint && address == 2 ? 3 : address;
    if (address == 0x81) {
        _events = pipe;
        pipe.fail = scenario == FailedStart;
    }
    return (IOUSBHostPipe *)pipe;
}

- (BOOL)sendDeviceRequest:(IOUSBDeviceRequest)request data:(NSMutableData *)data
         bytesTransferred:(NSUInteger *)done completionTimeout:(NSTimeInterval)timeout error:(NSError **)error
{
    assert(!refs && error && data.length == request.wLength && timeout > 0 && timeout <= 1);
    if (scenario == TransferException) [NSException raise:NSInternalInconsistencyException format:@"offline"];
    *done = data.length;
    uint8_t *bytes = data.mutableBytes;
    if (request.bmRequestType == 0xc0 && request.bRequest == 0x63) {
        assert(data.length == 4);
        if (request.wValue == 0x7001) {
            bytes[0] = 0x25;
            bytes[1] = 0x79;
        }
    } else if (request.bmRequestType == 0x20) {
        assert(!_op && data.length >= 9 && bytes[0] == 0x6f && bytes[1] == 0xfc);
        _op = bytes[4];
        assert(_op == 1 || _op == 6);
        if (_op == 6) {
            assert(!bytes[7] && bytes[8] == 1);
            ++enables;
        }
    } else if (request.bmRequestType == 0xc0 && request.bRequest == 1) {
        assert(_op && data.length == 64 && request.wValue == 0x30);
        uint8_t ack[] = {0xe4, 5, 2, _op, 1, 0, 0};
        if (_op == 6) {
            if (scenario == CancelOnAck) cancel = 1;
            if (scenario == FailedAck) ack[6] = 1;
            if (scenario == InterruptFailure) [_events complete:kIOReturnNoDevice bytes:0];
        }
        memcpy(bytes, ack, sizeof ack);
        *done = sizeof ack;
        _op = 0;
    } else {
        assert(request.bmRequestType == 0x5e && request.wValue == 0x7401 && request.wIndex == 0x1890);
    }
    return YES;
}

- (void)destroy
{
    assert(!_events || _events.aborts == (!_wrongEndpoint) + (clears == 3));
    if (scenario == CancelOnClose) cancel = 1;
    ++destroys;
    if (fault == DestroyException) [NSException raise:NSInternalInconsistencyException format:@"destroy"];
}
@end

static void start_case(enum test_case mode, enum close_fault failure)
{
    assert(!refs && opens == destroys);
    scenario = mode;
    fault = failure;
    notes = opens = destroys = aborts = enables = clears = 0;
    cancel = 0;
}

static void check_load(enum test_case mode, enum close_fault failure, int expected)
{
    start_case(mode, failure);
    struct qcom_macos_btusb_result result = {.interface_id = 42};
    assert(qcom_macos_btusb_load(fw, sizeof fw, &result, &cancel) == expected);
    assert(!refs && opens == destroys && result.interface_id == (expected ? 0 : registry_id));
    assert(!result.setup.resets && !result.setup.versions && !result.scan.events && !result.connected);
    if (!expected) assert(result.bluetooth_only);
    char end[64];
    snprintf(end, sizeof end, "[q8b-btusb] load=%u rc=%d", !expected, expected);
    assert(notes >= 2 && !strcmp(lines[notes - 1], end));
    if (mode == Duplicate || mode == WrongDevice || mode == OpenException) {
        assert(!opens && !aborts && !enables && !strcmp(result.stage, "usb-open"));
    } else if (mode == WrongClass || mode == WrongEndpoint) {
        assert(opens == 1 && !aborts && !enables);
    } else if (mode == FailedStart) {
        assert(opens == 1 && aborts == 1 && !enables);
        assert(!strcmp(result.stage, failure == Clean ? "usb-open" : "usb-close"));
    } else {
        assert(opens == 1 && aborts == 1 && notes == 4);
        assert(!strcmp(lines[0], "[q8b-btusb] interfaces=1 matches=1 valid=1"));
        assert(!strcmp(lines[1], "[q8b-btusb] interrupt=0"));
        if (!expected) assert(!strcmp(result.stage, "done"));
        if (mode == FailedAck || mode == CancelOnAck) assert(!strcmp(result.stage, "function-on"));
        if (mode == InterruptFailure || (mode == Attached && failure != Clean))
            assert(!strcmp(result.stage, "usb-close"));
        if (mode != TransferException) {
            assert(enables == 1);
            assert(!strcmp(lines[2], "[q8b-btusb] queries=1 sections=1 skipped=0 blocks=1 bytes=1 "
                                     "retries=0 warm=0 resets=0 versions=0"));
        }
    }
}

static void check_probe(int protocol, enum close_fault failure, int expected, const char *stage)
{
    start_case(Attached, failure);
    probe_rc = protocol;
    struct qcom_macos_btusb_result result = {.interface_id = 42};
    int rc = qcom_macos_btusb_run_cancelable(fw, sizeof fw, &result, &cancel);
    assert(rc == expected && !strcmp(result.stage, stage));
    assert(!refs && opens == 1 && destroys == 1 && aborts == 1 && result.scan.stopped == 1);
    assert(result.interface_id == ((!rc || rc == -ENOENT) ? registry_id : 0));
    char prefix[80];
    snprintf(prefix, sizeof prefix, "[q8b-btusb] stage=%s rc=%d ", stage, expected);
    assert(notes == 4 && !strncmp(lines[3], prefix, strlen(prefix)));
}

static void check_first_bulk_read(void)
{
    start_case(Attached, Clean);
    struct qcom_macos_btusb bt = {0};
    assert(!qcom_macos_btusb_open(&bt));
    QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)bt.io.context;
    PacketPipe *acl = (PacketPipe *)host->aclIn;
    acl.completeOnEnqueue = YES;
    uint8_t packet[QCOM_MACOS_BTUSB_PACKET] = {0};
    assert(bt.io.bulk(bt.io.context, true, packet, sizeof packet, 0) == 7 && packet[6] == 0x5a);
    assert(bt.io.bulk(bt.io.context, true, packet, sizeof packet, 0) == -ETIMEDOUT);
    [acl complete:kIOReturnSuccess bytes:9];
    assert(bt.io.bulk(bt.io.context, true, packet, sizeof packet, 0) == 9 && packet[8] == 0x5a);
    assert(!qcom_macos_btusb_close(&bt) && acl.aborts == 1 && aborts == 2);
}

static void check_close(enum close_fault failure, bool resync_first, int expected)
{
    start_case(Attached, failure);
    struct qcom_macos_btusb bt = {0};
    assert(!qcom_macos_btusb_open(&bt) && bt.io.context && !bt.open_cleanup_error);
    bt.cancel = &cancel;
    if (resync_first) {
        assert(bt.io.resync(bt.io.context) == expected);
        assert(clears == (expected ? 0u : 3u));
    }
    assert(qcom_macos_btusb_close(&bt) == expected);
    assert(!bt.io.context && !bt.io.interrupt && !bt.cancel);
    assert(!qcom_macos_btusb_close(&bt));
    assert(!refs && opens == 1 && destroys == 1 && aborts == (clears ? 2u : 1u));
}

static void check_reopen(enum test_case mode, enum close_fault failure, int expected, unsigned expected_opens)
{
    start_case(Attached, failure);
    struct qcom_macos_btusb bt = {0};
    assert(!qcom_macos_btusb_open(&bt));
    bt.cancel = &cancel;
    bt.pending[0] = 0xff;
    bt.buffered = 1;
    QcomMacosBluetoothUSB *old = (__bridge QcomMacosBluetoothUSB *)bt.io.context;
    QcomMacosEventReader *previous = old->reader;
    assert(old->interfaceID == registry_id && previous);
    if (mode == InvalidSessionID) old->interfaceID = 0;
    scenario = mode;
    unsigned before = lookups;
    assert(qcom_macos_btusb_reopen(&bt) == expected);
    bool enumerated = failure == Clean && mode != CancelOnClose && mode != InvalidSessionID;
    assert(lookups == before + enumerated && !refs && opens == expected_opens);
    assert(!old->interface && !old->reader && !bt.buffered && !bt.pending[0]);
    assert(bt.open_cleanup_error == (failure == Clean ? 0 : expected));
    if (!expected) {
        QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)bt.io.context;
        assert(host && host->interfaceID == registry_id && host->reader && host->reader != previous);
        assert(bt.cancel == &cancel && destroys == 1 && aborts == 1);
        PacketPipe *events = (PacketPipe *)host->events;
        [events complete:kIOReturnSuccess bytes:7];
        bt.io.begin_hci(bt.io.context);
        [events complete:kIOReturnSuccess bytes:9];
        uint8_t packet[QCOM_MACOS_BTUSB_PACKET];
        assert(bt.io.interrupt(bt.io.context, packet, 20) == 9 && packet[8] == 0x5a);
    } else {
        assert(!bt.io.context && !bt.io.interrupt && !bt.cancel && destroys == opens);
    }
    assert(!qcom_macos_btusb_close(&bt) && destroys == opens && !refs);
    bool second_reader = !expected || mode == FailedStart || mode == CancelOnOpen;
    assert(aborts == (second_reader ? 2u : 1u));
    assert(qcom_macos_btusb_reopen(&bt) == -EINVAL && lookups == before + enumerated);
}

int main(void)
{
    @autoreleasepool {
        char enabled[] = "q8b-radio=1\tother=1 q8b-usb=1";
        char repeated[] = "q8b-usb=1 q8b-radio=1 q8b-usb=0";
        char snapshot[] = "q8s=1 q8b-radio=1 q8b-usb=1";
        char native[] = "bt-transport-override=0 q8b-usb=1 q8b-wlan=1 q8b-radio=1 q8b-lan=1";
        char resident[] = "q8b-commission=1 q8b-usb=1 q8b-wlan=1 q8b-radio=1 q8b-lan=1";
        char duplicate[] = "q8b-usb=1 q8b-radio=1 q8b-commission=1 q8b-commission=1";
        char repeated_lan[] = "q8b-usb=1 q8b-radio=1 q8b-lan=1 q8b-lan=1";
        char invalid_lan[] = "q8b-usb=1 q8b-radio=1 q8b-lan=2";
        char unknown[] = "q8b-usb=1 q8b-radio=1 bt-transport-override=8";
        char automatic[] = "q8b-usb=1 q8b-radio=1 q8b-wmt=1";
        char forced[] = "q8b-wmt=1 bt-transport-override=0 q8b-radio=1 q8b-usb=1";
        char mixed[] = "q8b-wmt=1 bt-transport-override=1 q8b-radio=1 q8b-usb=1";
        struct qcom_macos_radio_options options;
        assert(qcom_macos_radio_args(enabled, &options) && !options.system_bt && !options.wlan && !options.lan);
        assert(qcom_macos_radio_args(native, &options) && options.system_bt && options.wlan && options.lan);
        assert(!options.commissioning);
        assert(qcom_macos_radio_args(resident, &options) && options.commissioning && options.wlan && options.lan);
        assert(!qcom_macos_radio_args(duplicate, &options));
        assert(!qcom_macos_radio_args(repeated_lan, &options) && !qcom_macos_radio_args(invalid_lan, &options));
        assert(qcom_macos_radio_args(automatic, &options) && options.system_bt && options.auto_usb && options.wmt_only);
        assert(qcom_macos_radio_args(forced, &options) && options.system_bt && !options.auto_usb && options.wmt_only);
        assert(!qcom_macos_radio_args(mixed, &options));
        assert(!qcom_macos_radio_args(repeated, &options) && !qcom_macos_radio_args(snapshot, &options));
        assert(!qcom_macos_radio_args(unknown, &options));
        OfflineInterface *sample = [OfflineInterface new];
        uint8_t descriptors[44];
        const IOUSBConfigurationDescriptor *config = (const IOUSBConfigurationDescriptor *)descriptors;
        const unsigned invalid[] = {4, 10, 11, 12, 13, 14, 15, 19, 22, 28, 31, 37, 40};
        for (unsigned i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
            memcpy(descriptors, sample.configurationDescriptor, sizeof descriptors);
            descriptors[invalid[i]] = 0xff;
            assert(!bluetooth_function(sample.deviceDescriptor, config));
        }
        const IOUSBDeviceDescriptor ax210_dev = {
            .bDeviceClass = 0xe0, .bDeviceSubClass = 1, .bDeviceProtocol = 1,
            .idVendor = 0x8087, .idProduct = 0x0032, .bNumConfigurations = 1
        };
        const uint8_t ax210_cfg[] = {
            9, 2, 27, 0, 2, 1, 0, 0xe0, 0,
            9, 4, 0, 0, 3, 0xe0, 1, 1, 0,
            9, 4, 1, 0, 2, 0xe0, 1, 1, 0
        };
        assert(bluetooth_function(&ax210_dev, (const IOUSBConfigurationDescriptor *)ax210_cfg));
        uint8_t ax210_bad[sizeof ax210_cfg];
        memcpy(ax210_bad, ax210_cfg, sizeof ax210_cfg);
        ax210_bad[4] = 3;
        assert(!bluetooth_function(&ax210_dev, (const IOUSBConfigurationDescriptor *)ax210_bad));
        struct qcom_macos_btusb_result result;
        assert(qcom_macos_btusb_run(fw, 160, &result) == -EINVAL && !lookups);
        assert(qcom_macos_btusb_run(fw, sizeof fw, &result) == -ENODEV && lookups == 1);
        assert(notes == 5 && !strcmp(result.stage, "usb-open"));
        assert(usb_error(kIOUSBTransactionTimeout) == -ETIMEDOUT);
        assert(!qcom_macos_btusb_system_owner() && lookups == 2);

        uint8_t packet[QCOM_MACOS_BTUSB_PACKET];
        PacketPipe *pipe = [PacketPipe new];
        IOUSBHostPipe *usb = (IOUSBHostPipe *)pipe;
        assert(valid_pipe(usb, 0x81, 3));
        assert(!valid_pipe(usb, 0x82, 3) && !valid_pipe(usb, 0x81, 2));
        QcomMacosEventReader *reader = [QcomMacosEventReader new];
        assert(![reader start:usb]);
        [pipe complete:kIOReturnSuccess bytes:7];
        [reader listen];
        [pipe complete:kIOReturnSuccess bytes:0];
        assert([reader receive:packet timeout:1] == -ETIMEDOUT);
        [pipe complete:kIOReturnSuccess bytes:16];
        assert([reader receive:packet timeout:20] == 16 && packet[15] == 0x5a);
        assert(![reader stop]);
        assert(pipe.aborts == 1);

        reader = [QcomMacosEventReader new];
        assert(![reader start:usb]);
        [reader listen];
        [pipe complete:kIOReturnSuccess bytes:6];
        pipe.fail = YES;
        assert([reader receive:packet timeout:20] == 6);
        assert([reader receive:packet timeout:20] == -ENODEV);
        assert([reader stop] == -ENODEV);
        assert(pipe.aborts == 2);
        puts("PASS offline USB match, interrupt drain, timeout, abort and failed rearm");
        notes = 0;
        cancel = 1;
        assert(qcom_macos_btusb_load(fw, sizeof fw, &result, &cancel) == -ECANCELED && lookups == 2);
        assert(qcom_macos_btusb_load(fw, 160, &result, NULL) == -EINVAL && lookups == 2);
        assert(qcom_macos_btusb_load(fw, sizeof fw, NULL, NULL) == -EINVAL && lookups == 2);
        assert(qcom_macos_btusb_load(fw, sizeof fw, &result, NULL) == -ENODEV && lookups == 3);
        check_load(Attached, Clean, 0);
        check_load(Duplicate, Clean, -ENODEV);
        check_load(WrongDevice, Clean, -ENODEV);
        check_load(WrongClass, Clean, -ENODEV);
        check_load(WrongEndpoint, Clean, -EPROTO);
        check_load(InterruptFailure, Clean, -ENODEV);
        check_load(InterruptFailure, BusyAbort, -ENODEV);
        check_load(InterruptFailure, AbortException, -ENODEV);
        check_load(InterruptFailure, DestroyException, -ENODEV);
        check_load(CancelOnAck, Clean, -ECANCELED);
        check_load(CancelOnAck, FailedAbort, -ECANCELED);
        check_load(CancelOnClose, Clean, -ECANCELED);
        check_load(FailedAck, Clean, -EIO);
        check_load(FailedAck, FailedAbort, -EIO);
        check_load(FailedStart, Clean, -ENODEV);
        check_load(FailedStart, BusyAbort, -ENODEV);
        check_load(Attached, FailedAbort, -ENODEV);
        check_load(OpenException, Clean, -EIO);
        check_load(TransferException, Clean, -EIO);
        check_load(Attached, AbortException, -EIO);
        check_load(Attached, DestroyException, -EIO);
        puts("PASS offline load matching, WMT-only commands, close, cancellation, interface ID and logs");

        check_probe(0, Clean, 0, "done");
        check_probe(-ENOENT, Clean, -ENOENT, "scan");
        check_probe(0, FailedAbort, -ENODEV, "usb-close");
        check_probe(-ENOENT, BusyAbort, -EBUSY, "usb-close");
        check_probe(-ENOENT, AbortException, -EIO, "usb-close");
        check_probe(0, DestroyException, -EIO, "usb-close");
        check_probe(-EPROTO, FailedAbort, -EPROTO, "att-read");
        start_case(TransferException, BusyAbort);
        assert(qcom_macos_btusb_run(fw, sizeof fw, &result) == -EIO);
        assert(!strcmp(result.stage, "identify") && !result.interface_id && aborts == 1);
        start_case(CancelOnClose, Clean);
        probe_rc = -ENOENT;
        assert(qcom_macos_btusb_run_cancelable(fw, sizeof fw, &result, &cancel) == -ECANCELED);
        assert(!strcmp(result.stage, "usb-close") && !result.interface_id && cancel);
        start_case(FailedStart, BusyAbort);
        assert(qcom_macos_btusb_run(fw, sizeof fw, &result) == -ENODEV);
        assert(!strcmp(result.stage, "usb-close") && !result.interface_id);
        puts("PASS offline probe and USB handoff require clean close, preserve earlier errors");

        struct qcom_macos_btusb bt = {0};
        start_case(FailedStart, BusyAbort);
        assert(qcom_macos_btusb_open(&bt) == -ENODEV && bt.open_cleanup_error == -EBUSY);
        assert(!bt.io.context && opens == 1 && destroys == 1 && aborts == 1);
        start_case(Missing, Clean);
        assert(qcom_macos_btusb_open(&bt) == -ENODEV && !bt.open_cleanup_error);
        check_first_bulk_read();
        check_close(Clean, false, 0);
        check_close(FailedAbort, false, -ENODEV);
        check_close(AbortException, false, -EIO);
        check_close(DestroyException, false, -EIO);
        check_close(Clean, true, 0);
        check_close(BusyAbort, true, -EBUSY);
        check_close(AbortException, true, -EIO);
        puts("PASS offline public close, partial open cleanup, resync and single teardown");

        assert(qcom_macos_btusb_reopen(NULL) == -EINVAL);
        check_reopen(Attached, Clean, 0, 2);
        check_reopen(Attached, BusyAbort, -EBUSY, 1);
        check_reopen(Attached, DestroyException, -EIO, 1);
        check_reopen(CancelOnClose, Clean, -ECANCELED, 1);
        check_reopen(CancelOnOpen, Clean, -ECANCELED, 2);
        check_reopen(InvalidSessionID, Clean, -ENODEV, 1);
        check_reopen(Missing, Clean, -ENODEV, 1);
        check_reopen(Duplicate, Clean, -ENODEV, 1);
        check_reopen(InvalidIterator, Clean, -ENODEV, 1);
        check_reopen(WrongDevice, Clean, -ENODEV, 1);
        check_reopen(ChangedID, Clean, -ENODEV, 1);
        check_reopen(ZeroID, Clean, -ENODEV, 1);
        check_reopen(LostID, Clean, -ENODEV, 1);
        check_reopen(ChangedAfterOpen, Clean, -ENODEV, 2);
        check_reopen(WrongClass, Clean, -ENODEV, 2);
        check_reopen(WrongEndpoint, Clean, -EPROTO, 2);
        check_reopen(ExclusiveOwner, Clean, -EBUSY, 1);
        check_reopen(OpenException, Clean, -EIO, 1);
        check_reopen(FailedStart, Clean, -ENODEV, 2);
        puts("PASS offline same-interface reopen, ownership, fresh reader, cancellation and cleanup");
    }
    return 0;
}
