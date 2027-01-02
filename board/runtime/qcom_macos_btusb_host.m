// SPDX-License-Identifier: MIT
#import <IOUSBHost/IOUSBHost.h>
#import <IOUSBHost/AppleUSBDescriptorParsing.h>
#import <IOKit/IOKitLib.h>
#import <IOKit/usb/IOUSBHostFamilyDefinitions.h>
#import <IOKit/usb/USB.h>
#include <errno.h>
#include <time.h>
#include "qcom_macos_btusb.h"

extern void qcom_macos_radio_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

static int usb_error(IOReturn code)
{
    if (code == kIOReturnTimeout || code == kIOUSBTransactionTimeout) return -ETIMEDOUT;
    if (code == kIOReturnExclusiveAccess || code == kIOReturnBusy) return -EBUSY;
    if (code == kIOReturnNotPermitted || code == kIOReturnNotPrivileged) return -EACCES;
    if (code == kIOReturnNoDevice || code == kIOReturnNotAttached) return -ENODEV;
    return -EIO;
}

// IOUSBHost requires zero completionTimeout on interrupt pipes. Keep a
// single read armed and time out the waiter, leaving the next packet intact.
@interface QcomMacosEventReader : NSObject {
    IOUSBHostPipe *_pipe;
    NSMutableData *_packet;
    dispatch_semaphore_t _ready;
    BOOL _deliver, _stopped;
    int _received, _stopError;
}
- (int)start:(IOUSBHostPipe *)pipe;
- (void)listen;
- (int)receive:(uint8_t *)bytes capacity:(size_t)capacity timeout:(unsigned)ms;
- (int)receive:(uint8_t *)bytes timeout:(unsigned)ms;
- (int)stop;
@end

@implementation QcomMacosEventReader
- (int)arm
{
    __weak QcomMacosEventReader *reader = self;
    NSError *error = nil;
    BOOL ok = [_pipe enqueueIORequestWithData:_packet completionTimeout:0 error:&error
                             completionHandler:^(IOReturn status, NSUInteger length) {
        [reader completed:status length:length];
    }];
    return ok ? 0 : usb_error((IOReturn)error.code);
}

- (int)start:(IOUSBHostPipe *)pipe
{
    _pipe = pipe;
    const IOUSBHostIOSourceDescriptors *desc = pipe.descriptors;
    if (!desc) return -ENODEV;
    NSUInteger size = desc->descriptor.wMaxPacketSize & 0x7ff;
    if (!size || size > QCOM_MACOS_BTUSB_PACKET) return -EPROTO;
    _packet = [NSMutableData dataWithLength:size];
    _ready = dispatch_semaphore_create(0);
    return [self arm];
}

- (void)completed:(IOReturn)status length:(NSUInteger)length
{
    @synchronized (self) {
        if (_stopped) return;
        if (status != kIOReturnSuccess) _received = usb_error(status);
        else if (length > _packet.length) _received = -EOVERFLOW;
        else if (_deliver && length) _received = (int)length;
        else _received = [self arm]; // discard chatter during WMT
        if (_received) dispatch_semaphore_signal(_ready);
    }
}

- (void)listen
{
    @synchronized (self) {
        _deliver = YES;
    }
}

- (int)receive:(uint8_t *)bytes capacity:(size_t)capacity timeout:(unsigned)ms
{
    dispatch_time_t limit = ms ? dispatch_time(DISPATCH_TIME_NOW, ms * (int64_t)NSEC_PER_MSEC) : DISPATCH_TIME_NOW;
    if (dispatch_semaphore_wait(_ready, limit))
        return -ETIMEDOUT;
    @synchronized (self) {
        int n = _received;
        if (n > 0) {
            if ((size_t)n > capacity) {
                _received = -EOVERFLOW;
                dispatch_semaphore_signal(_ready);
                return -EOVERFLOW;
            }
            memcpy(bytes, _packet.bytes, (size_t)n);
            _received = [self arm];
        }
        if (_received < 0) dispatch_semaphore_signal(_ready);
        return n;
    }
}

- (int)receive:(uint8_t *)bytes timeout:(unsigned)ms
{
    return [self receive:bytes capacity:QCOM_MACOS_BTUSB_PACKET timeout:ms];
}

- (int)stop
{
    @synchronized (self) {
        if (_stopped) return _stopError;
        _stopped = YES;
        if (_received < 0) _stopError = _received;
    }
    // An abort completion can run synchronously and take the same lock.
    @try {
        NSError *error = nil;
        if (![_pipe abortWithOption:IOUSBHostAbortOptionSynchronous error:&error] && !_stopError)
            _stopError = usb_error((IOReturn)error.code);
    } @catch (NSException *exception) {
        if (!_stopError) _stopError = -EIO;
    }
    return _stopError;
}
@end

@interface QcomMacosBluetoothUSB : NSObject {
@public
    IOUSBHostInterface *interface;
    uint64_t interfaceID;
    uint16_t vendorID, productID;
    IOUSBHostPipe *events, *aclIn, *aclOut;
    QcomMacosEventReader *reader, *aclReader;
}
- (int)openRequiringHCI:(bool)requireHCI expectedID:(uint64_t)expectedID;
- (int)close;
@end

#if !QCOM_MACOS_H4_RELAY_ONLY
// The Q8B card's sole function spans the HCI, SCO and (on MT7925) ISO interfaces.
// Do not expose a function-level match for a multi-function composite.
static bool bluetooth_function(const IOUSBDeviceDescriptor *device, const IOUSBConfigurationDescriptor *config)
{
    if (!device || device->bNumConfigurations != 1 || !config) return false;
    if (device->idVendor == 0x8087 && device->idProduct == 0x0032) {
        if (device->bDeviceClass != 0xe0 || device->bDeviceSubClass != 1 ||
            device->bDeviceProtocol != 1 || config->bNumInterfaces != 2) return false;
        unsigned defaults = 0;
        const IOUSBInterfaceDescriptor *desc = IOUSBGetNextInterfaceDescriptor(config, NULL);
        while (desc) {
            if (desc->bLength < sizeof(*desc) || desc->bInterfaceNumber >= 2 ||
                desc->bInterfaceClass != 0xe0 || desc->bInterfaceSubClass != 1 ||
                desc->bInterfaceProtocol != 1) return false;
            if (!desc->bAlternateSetting) {
                unsigned bit = 1u << desc->bInterfaceNumber;
                if (defaults & bit) return false;
                defaults |= bit;
            }
            desc = IOUSBGetNextInterfaceDescriptor(config, (const IOUSBDescriptorHeader *)desc);
        }
        return defaults == 3;
    }
    if (device->bDeviceClass != 0xef || device->bDeviceSubClass != 2 ||
        device->bDeviceProtocol != 1 || config->bNumInterfaces != 3) return false;
    const IOUSBInterfaceAssociationDescriptor *iad = IOUSBGetNextInterfaceAssociationDescriptor(config, NULL);
    if (!iad || iad->bLength < sizeof(*iad) || iad->bFirstInterface || iad->bInterfaceCount != 3 ||
        iad->bFunctionClass != 0xe0 || iad->bFunctionSubClass != 1 || iad->bFunctionProtocol != 1 ||
        IOUSBGetNextInterfaceAssociationDescriptor(config, (const IOUSBDescriptorHeader *)iad)) return false;
    unsigned defaults = 0;
    const IOUSBInterfaceDescriptor *desc = IOUSBGetNextInterfaceDescriptor(config, NULL);
    while (desc) {
        if (desc->bLength < sizeof(*desc) || desc->bInterfaceNumber >= 3 ||
            desc->bInterfaceClass != iad->bFunctionClass || desc->bInterfaceSubClass != iad->bFunctionSubClass ||
            desc->bInterfaceProtocol != iad->bFunctionProtocol) return false;
        if (!desc->bAlternateSetting) {
            unsigned bit = 1u << desc->bInterfaceNumber;
            if (defaults & bit) return false;
            defaults |= bit;
        }
        desc = IOUSBGetNextInterfaceDescriptor(config, (const IOUSBDescriptorHeader *)desc);
    }
    return defaults == 7;
}
#endif

static bool valid_pipe(IOUSBHostPipe *pipe, uint8_t address, uint8_t type)
{
    const IOUSBHostIOSourceDescriptors *desc = pipe.descriptors;
    return desc && desc->descriptor.bEndpointAddress == address &&
           (desc->descriptor.bmAttributes & 3) == type;
}

static bool usb_number(io_registry_entry_t entry, CFStringRef name, int expected)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    if (!value) return false;
    int result = -1;
    bool ok = CFGetTypeID(value) == CFNumberGetTypeID() &&
              CFNumberGetValue(value, kCFNumberIntType, &result) && result == expected;
    CFRelease(value);
    return ok;
}

static bool on_card(io_service_t interface)
{
    if (!usb_number(interface, CFSTR("bInterfaceNumber"), 0)) return false;
    io_registry_entry_t entry = interface;
    for (unsigned depth = 0; depth < 5; ++depth) {
        io_registry_entry_t parent = IO_OBJECT_NULL;
        kern_return_t rc = IORegistryEntryGetParentEntry(entry, kIOServicePlane, &parent);
        if (entry != interface) IOObjectRelease(entry);
        if (rc || !parent) return false;
        entry = parent;
        if (IOObjectConformsTo(entry, kIOUSBHostDeviceClassName)) {
            bool target = (usb_number(entry, CFSTR("idVendor"), 0x0e8d) &&
                           usb_number(entry, CFSTR("idProduct"), 0x7925)) ||
                          (usb_number(entry, CFSTR("idVendor"), 0x8087) &&
                           usb_number(entry, CFSTR("idProduct"), 0x0032));
            IOObjectRelease(entry);
            return target;
        }
    }
    IOObjectRelease(entry);
    return false;
}

#ifndef IOUSBHostInterface
static int usb_prop_int(io_registry_entry_t entry, CFStringRef name)
{
    CFTypeRef value = IORegistryEntryCreateCFProperty(entry, name, kCFAllocatorDefault, 0);
    if (!value) return -1;
    int result = -1;
    if (CFGetTypeID(value) == CFNumberGetTypeID())
        CFNumberGetValue(value, kCFNumberIntType, &result);
    CFRelease(value);
    return result;
}

// Intel AX210 BT (8087:0032) uses bDeviceClass=0xE0 (Wireless Controller)
// rather than 0xEF Composite. With bt-transport-override=1 macOS does not
// bind IOBluetoothHostControllerUSBTransport, leaving the device unconfigured
// with zero IOUSBHostInterface children until we send SET_CONFIGURATION(1).
static bool configure_intel_bt_device(bool report)
{
    static unsigned log_count = 0;
    io_iterator_t iterator = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(kIOMainPortDefault,
            IOServiceMatching(kIOUSBHostDeviceClassName), &iterator) || !iterator)
        return false;
    char summary[160] = {0};
    size_t used = 0;
    unsigned count = 0;
    bool configured = false;
    for (io_service_t dev; (dev = IOIteratorNext(iterator)); ) {
        int vid = usb_prop_int(dev, CFSTR("idVendor"));
        int pid = usb_prop_int(dev, CFSTR("idProduct"));
        int cls = usb_prop_int(dev, CFSTR("bDeviceClass"));
        ++count;
        if (used + 24 < sizeof summary) {
            int n = snprintf(summary + used, sizeof summary - used, "%s%04x:%04x/%02x",
                             used ? "," : "", vid & 0xffff, pid & 0xffff, cls & 0xff);
            if (n > 0) used += (size_t)n;
        }
        if (vid == 0x8087 && pid == 0x0032) {
            NSError *error = nil;
            IOUSBHostDevice *usbDev = nil;
            @try {
                usbDev = [[IOUSBHostDevice alloc] initWithIOService:dev
                    options:IOUSBHostObjectInitOptionsNone queue:nil error:&error interestHandler:nil];
                if (usbDev) {
                    BOOL hasCfg = (usbDev.configurationDescriptor != NULL);
                    BOOL ok = hasCfg ? YES : [usbDev configureWithValue:1 matchInterfaces:YES error:&error];
                    qcom_macos_radio_note("[q8b-btusb] intel-cfg has=%u ok=%u err=%x",
                                   (unsigned)hasCfg, (unsigned)ok, (unsigned)error.code);
                    if (ok) configured = true;
                } else {
                    qcom_macos_radio_note("[q8b-btusb] intel-dev open err=%x", (unsigned)error.code);
                }
            } @catch (NSException *exception) {
                qcom_macos_radio_note("[q8b-btusb] intel-cfg exception");
            } @finally {
                if (usbDev) {
                    @try { [usbDev destroy]; } @catch (NSException *exception) {}
                }
            }
        }
        IOObjectRelease(dev);
    }
    IOObjectRelease(iterator);
    if (report && log_count < 4) {
        ++log_count;
        qcom_macos_radio_note("[q8b-btusb] devs=%u %s", count, summary[0] ? summary : "none");
    }
    if (configured) usleep(150000);
    return configured;
}
#endif

static io_service_t bluetooth_interface(bool report)
{
    for (unsigned pass = 0; pass < 2; ++pass) {
        // Match the device identity on its parent. Not all composite drivers
        // publish idVendor/idProduct on the interface itself.
        io_iterator_t iterator = IO_OBJECT_NULL;
        kern_return_t rc = IOServiceGetMatchingServices(kIOMainPortDefault,
            IOServiceMatching(kIOUSBHostInterfaceClassName), &iterator);
        if (rc || !iterator) {
            qcom_macos_radio_note("[q8b-btusb] enumerate=%x", rc);
            return IO_OBJECT_NULL;
        }
        unsigned interfaces = 0, matches = 0;
        io_service_t selected = IO_OBJECT_NULL;
        for (io_service_t item; (item = IOIteratorNext(iterator)); ) {
            interfaces++;
            if (on_card(item)) {
                ++matches;
                if (!selected) { selected = item; continue; }
            }
            IOObjectRelease(item);
        }
        bool valid = IOIteratorIsValid(iterator);
        IOObjectRelease(iterator);
        if (report)
            qcom_macos_radio_note("[q8b-btusb] interfaces=%u matches=%u valid=%u", interfaces, matches, valid);
        if (selected) {
            if (matches != 1 || !valid) {
                IOObjectRelease(selected);
                return IO_OBJECT_NULL;
            }
            return selected;
        }
#ifndef IOUSBHostInterface
        if (pass == 0 && matches == 0 && configure_intel_bt_device(report))
            continue;
#endif
        break;
    }
    return IO_OBJECT_NULL;
}

// Restrict ownership checks to interface zero on this card. A bluetoothd
// process alone can also exist with the controller completely offline.
static bool daemon_owner(io_registry_entry_t item, CFStringRef property)
{
    id value = CFBridgingRelease(IORegistryEntryCreateCFProperty(item, property, kCFAllocatorDefault, 0));
    return [value isKindOfClass:NSString.class] && [value hasSuffix:@", bluetoothd"];
}

bool qcom_macos_btusb_system_owner(void)
{
    io_service_t service = bluetooth_interface(false);
    if (!service) return false;
    bool owned = daemon_owner(service, CFSTR("UsbExclusiveOwner"));
    io_iterator_t children = IO_OBJECT_NULL;
    if (!owned && !IORegistryEntryGetChildIterator(service, kIOServicePlane, &children)) {
        for (io_service_t item; (item = IOIteratorNext(children)); ) {
            owned = IOObjectConformsTo(item, "IOUserClient") && daemon_owner(item, CFSTR("IOUserClientCreator"));
            IOObjectRelease(item);
            if (owned) break;
        }
        IOObjectRelease(children);
    }
    IOObjectRelease(service);
    return owned;
}

@implementation QcomMacosBluetoothUSB
- (int)openRequiringHCI:(bool)requireHCI expectedID:(uint64_t)expectedID
{
    io_service_t service = bluetooth_interface(true);
    if (!service) return -ENODEV;
    // Reject a replacement card before requesting exclusive access.
    if (IORegistryEntryGetRegistryEntryID(service, &interfaceID) || !interfaceID ||
        (expectedID && interfaceID != expectedID)) {
        IOObjectRelease(service);
        return -ENODEV;
    }
    NSError *error = nil;
    @try {
        interface = [[IOUSBHostInterface alloc] initWithIOService:service
            options:IOUSBHostObjectInitOptionsNone queue:nil error:&error interestHandler:nil];
    } @finally {
        IOObjectRelease(service);
    }
    if (!interface) {
        qcom_macos_radio_note("[q8b-btusb] userclient=%x", (unsigned)error.code);
        return usb_error((IOReturn)error.code);
    }
    if (expectedID) {
        uint64_t openedID = 0;
        if (IORegistryEntryGetRegistryEntryID(interface.ioService, &openedID) ||
            openedID != expectedID) return -ENODEV;
    }
    const IOUSBDeviceDescriptor *device = interface.deviceDescriptor;
    const IOUSBInterfaceDescriptor *desc = interface.interfaceDescriptor;
    const bool known = device && ((device->idVendor == 0x0e8d && device->idProduct == 0x7925) ||
                                  (device->idVendor == 0x8087 && device->idProduct == 0x0032));
    // Both publication and reopening require the USB Bluetooth HCI class tuple.
    if (!known ||
        !desc || desc->bInterfaceNumber != 0 ||
        (requireHCI && (desc->bInterfaceClass != 0xe0 || desc->bInterfaceSubClass != 1 ||
                        desc->bInterfaceProtocol != 1))) {
        qcom_macos_radio_note("[q8b-btusb] descriptor=%u/%u", !!device, !!desc);
        return -ENODEV;
    }
    vendorID = device->idVendor;
    productID = device->idProduct;

    events = [interface copyPipeWithAddress:0x81 error:&error];
    aclIn = [interface copyPipeWithAddress:0x82 error:&error];
    aclOut = [interface copyPipeWithAddress:0x02 error:&error];
    if (!events || !aclIn || !aclOut) {
        qcom_macos_radio_note("[q8b-btusb] pipes=%u/%u/%u rc=%x", !!events, !!aclIn, !!aclOut, (unsigned)error.code);
        return usb_error((IOReturn)error.code);
    }
    if (!valid_pipe(events, 0x81, kIOUSBEndpointTypeInterrupt) ||
        !valid_pipe(aclIn, 0x82, kIOUSBEndpointTypeBulk) ||
        !valid_pipe(aclOut, 0x02, kIOUSBEndpointTypeBulk)) return -EPROTO;
    reader = [QcomMacosEventReader new];
    if (!reader) return -ENOMEM;
    int rc = [reader start:events];
    qcom_macos_radio_note("[q8b-btusb] interrupt=%d", rc);
    return rc;
}

- (int)close
{
    // Both async readers (events and optional ACL IN) must be aborted
    // before destroying the interface, preserving the first error.
    int rc;
    @try {
        rc = [reader stop];
    } @catch (NSException *exception) {
        rc = -EIO;
    }
    if (aclReader) {
        @try {
            int acl_rc = [aclReader stop];
            if (!rc) rc = acl_rc;
        } @catch (NSException *exception) {
            if (!rc) rc = -EIO;
        }
    }
    reader = aclReader = nil;
    events = aclIn = aclOut = nil;
    @try {
        [interface destroy];
    } @catch (NSException *exception) {
        if (!rc) rc = -EIO;
    }
    interface = nil;
    return rc;
}
@end

static int control(void *ctx, uint8_t type, uint8_t request, uint16_t value,
                   uint16_t index, uint8_t *data, uint16_t length, unsigned ms)
{
    @autoreleasepool {
        QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)ctx;
        IOUSBDeviceRequest setup = {type, request, value, index, length};
        NSMutableData *buffer = [NSMutableData dataWithLength:length];
        if (!(type & 0x80)) memcpy(buffer.mutableBytes, data, length);
        NSUInteger done = 0;
        NSError *error = nil;
        if (![host->interface sendDeviceRequest:setup data:buffer bytesTransferred:&done
                              completionTimeout:ms / 1000.0 error:&error])
            return usb_error((IOReturn)error.code);
        if (done > length) return -EOVERFLOW;
        if (type & 0x80) memcpy(data, buffer.bytes, done);
        return (int)done;
    }
}

static int bulk(void *ctx, bool input, uint8_t *data, uint16_t length, unsigned ms)
{
    @autoreleasepool {
        QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)ctx;
        if (input) {
            // Keep Bulk IN continuously armed asynchronously instead of
            // issuing short synchronous reads that trigger xHCI timeout aborts.
            if (!host->aclReader) {
                QcomMacosEventReader *acl = [QcomMacosEventReader new];
                if (!acl) return -ENOMEM;
                // Bulk IN can complete during the first enqueue, even for Intel firmware replies.
                [acl listen];
                int rc = [acl start:host->aclIn];
                if (rc) return rc;
                host->aclReader = acl;
            }
            return [host->aclReader receive:data capacity:length timeout:ms];
        }
        IOUSBHostPipe *pipe = host->aclOut;
        NSMutableData *buffer = [NSMutableData dataWithLength:length];
        memcpy(buffer.mutableBytes, data, length);
        NSUInteger done = 0;
        NSError *error = nil;
        if (![pipe sendIORequestWithData:buffer bytesTransferred:&done
                       completionTimeout:ms / 1000.0 error:&error])
            return usb_error((IOReturn)error.code);
        if (done > length) return -EOVERFLOW;
        return (int)done;
    }
}

static int interrupt_in(void *ctx, uint8_t *packet, unsigned ms)
{
    QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)ctx;
    return [host->reader receive:packet timeout:ms];
}

static void begin_hci(void *ctx)
{
    QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)ctx;
    [host->reader listen];
}

static int resync(void *ctx)
{
    QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)ctx;
    int rc = [host->reader stop];
    if (host->aclReader) {
        int acl_rc = [host->aclReader stop];
        host->aclReader = nil;
        if (!rc) rc = acl_rc;
    }
    if (rc) return rc;
    for (IOUSBHostPipe *pipe in @[host->events, host->aclIn, host->aclOut]) {
        NSError *error = nil;
        if (![pipe clearStallWithError:&error]) return usb_error((IOReturn)error.code);
    }
    host->reader = [QcomMacosEventReader new];
    return [host->reader start:host->events];
}

static uint64_t monotonic_ms(void *ctx)
{
    (void)ctx;
    return clock_gettime_nsec_np(CLOCK_MONOTONIC) / NSEC_PER_MSEC;
}

static void delay_ms(void *ctx, unsigned ms)
{
    (void)ctx;
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static int open_session(struct qcom_macos_btusb *bt, bool require_hci, uint64_t expected_id)
{
    if (!bt) return -EINVAL;
    *bt = (struct qcom_macos_btusb){0};
    QcomMacosBluetoothUSB *host = [QcomMacosBluetoothUSB new];
    if (!host) return -ENOMEM;
    int rc;
    @try {
        rc = [host openRequiringHCI:require_hci expectedID:expected_id];
    } @catch (NSException *exception) {
        rc = -EIO;
    }
    if (rc) {
        bt->open_cleanup_error = [host close];
        return rc;
    }
    bt->vendor_id = host->vendorID;
    bt->product_id = host->productID;
    bt->chip = (host->vendorID == 0x8087 && host->productID == 0x0032) ? QCOM_MACOS_BT_AX210 : QCOM_MACOS_BT_MT7925;
    bt->io = (struct qcom_macos_btusb_transport){
        .context = (__bridge_retained void *)host, .control = control, .bulk = bulk,
        .interrupt = interrupt_in, .begin_hci = begin_hci, .resync = resync,
        .now_ms = monotonic_ms, .delay_ms = delay_ms,
    };
    return 0;
}

int qcom_macos_btusb_open(struct qcom_macos_btusb *bt)
{
    return open_session(bt, false, 0);
}

int qcom_macos_btusb_close(struct qcom_macos_btusb *bt)
{
    if (!bt) return -EINVAL;
    QcomMacosBluetoothUSB *host = (__bridge_transfer QcomMacosBluetoothUSB *)bt->io.context;
    *bt = (struct qcom_macos_btusb){0};
    return [host close];
}

int qcom_macos_btusb_reopen(struct qcom_macos_btusb *bt)
{
    if (!bt || !bt->io.context || bt->io.control != control) return -EINVAL;
    QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)bt->io.context;
    uint64_t interface_id = host->interfaceID;
    const bool was_intel = bt->chip == QCOM_MACOS_BT_AX210;
    const volatile sig_atomic_t *cancel = bt->cancel;
    int rc = qcom_macos_btusb_close(bt);
    if (rc) {
        bt->open_cleanup_error = rc;
        return rc;
    }
    if (!interface_id) return -ENODEV;
    if (cancel && *cancel) return -ECANCELED;

    rc = open_session(bt, true, interface_id);
    if (rc == -ENODEV && was_intel && !(cancel && *cancel)) {
        usleep(250000);
        rc = open_session(bt, true, 0);
    }
    if (rc) return rc;
    if (cancel && *cancel) {
        bt->open_cleanup_error = qcom_macos_btusb_close(bt);
        return -ECANCELED;
    }
    bt->cancel = cancel;
    return 0;
}

#if !QCOM_MACOS_H4_RELAY_ONLY
static int run_session(const uint8_t *fw, size_t length, struct qcom_macos_btusb_result *result,
                       const volatile sig_atomic_t *cancel, bool handoff)
{
    if (!result) return -EINVAL;
    @autoreleasepool {
        *result = (struct qcom_macos_btusb_result){.stage = "firmware"};
        int rc = qcom_macos_btusb_validate(fw, length);
        struct qcom_macos_btusb bt = {0};
        uint64_t interface_id = 0;
        int closed = 0;
        if (!rc && cancel && *cancel) rc = -ECANCELED;
        @try {
            if (!rc) {
                result->stage = "usb-open";
                rc = open_session(&bt, handoff, 0);
                if (bt.open_cleanup_error) result->stage = "usb-close";
            }
            if (!rc) {
                bt.cancel = cancel;
                QcomMacosBluetoothUSB *host = (__bridge QcomMacosBluetoothUSB *)bt.io.context;
                interface_id = host->interfaceID;
                if (handoff) {
                    result->bluetooth_only = bluetooth_function(host->interface.deviceDescriptor,
                                                                host->interface.configurationDescriptor);
                    rc = qcom_macos_btusb_load_wmt(&bt, fw, length, &result->setup);
                } else {
                    rc = qcom_macos_btusb_probe(&bt, fw, length, result);
                }
            }
        } @catch (NSException *exception) {
            rc = -EIO;
            if (!result->stage) result->stage = result->scan.stage ?: result->setup.stage ?: "usb-io";
        } @finally {
            if (handoff && result->setup.stage) result->stage = result->setup.stage;
            if (bt.io.context) closed = qcom_macos_btusb_close(&bt);
        }
        // A stopped scan without a peer is also eligible for system handoff.
        if (!rc || (!handoff && rc == -ENOENT && result->scan.stopped)) {
            if (closed || (cancel && *cancel)) {
                result->stage = "usb-close";
                rc = closed ?: -ECANCELED;
            } else {
                if (handoff) result->stage = "done";
                result->interface_id = interface_id;
            }
        }
        const struct qcom_macos_btusb_setup *s = &result->setup;
        qcom_macos_radio_note("[q8b-btusb] queries=%u sections=%u skipped=%u blocks=%u bytes=%u retries=%u "
                       "warm=%u resets=%u versions=%u", s->queries, s->sections, s->skipped, s->blocks,
                       s->bytes, s->retries, s->warm, s->resets, s->versions);
        return rc;
    }
}

int qcom_macos_btusb_load(const uint8_t *fw, size_t length, struct qcom_macos_btusb_result *result,
                   const volatile sig_atomic_t *cancel)
{
    int rc = run_session(fw, length, result, cancel, true);
    qcom_macos_radio_note("[q8b-btusb] load=%u rc=%d", !rc, rc);
    return rc;
}

int qcom_macos_btusb_run_cancelable(const uint8_t *fw, size_t length,
                            struct qcom_macos_btusb_result *result, const volatile sig_atomic_t *cancel)
{
    int rc = run_session(fw, length, result, cancel, false);
    if (result)
        qcom_macos_radio_note("[q8b-btusb] stage=%s rc=%d events=%u reports=%u malformed=%u "
                       "stopped=%u matches=%u connected=%u nonce_reads=%u write_acks=%u disconnected=%u",
                       result->stage, rc, result->scan.events, result->scan.reports,
                       result->scan.malformed, result->scan.stopped, result->matches,
                       result->connected, result->nonce_reads, result->write_acks, result->disconnected);
    return rc;
}

int qcom_macos_btusb_run(const uint8_t *fw, size_t length, struct qcom_macos_btusb_result *result)
{
    return qcom_macos_btusb_run_cancelable(fw, length, result, NULL);
}
#endif
