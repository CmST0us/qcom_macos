// SPDX-License-Identifier: MIT
// Host only. From the repository root, with an existing output directory:
// clang -fobjc-arc -framework Foundation -framework CoreBluetooth board/runtime/q8b_ble_peer.m -o "$out/q8b_ble_peer"
// Run "$out/q8b_ble_peer" --timeout 120 and wait for READY before starting the central.
#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <dispatch/dispatch.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <uuid/uuid.h>
#include "q8b_ble_peer.h"

// A standalone Mach-O has no enclosing app bundle for the privacy prompt.
__attribute__((used, section("__TEXT,__info_plist")))
static const char info_plist[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<plist version=\"1.0\"><dict>"
    "<key>CFBundleIdentifier</key><string>org.q8b.ble-peer</string>"
    "<key>CFBundleName</key><string>Q8B BLE Peer</string>"
    "<key>NSBluetoothAlwaysUsageDescription</key>"
    "<string>Temporarily publish a BLE test service for a Q8B read and write check.</string>"
    "</dict></plist>";

static CBUUID *host_uuid(const uint8_t little_endian[16]) {
    uuid_t bytes;
    for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = little_endian[sizeof bytes - 1 - i];
    return [CBUUID UUIDWithNSUUID:[[NSUUID alloc] initWithUUIDBytes:bytes]];
}

// All callbacks, the deadline and shutdown run serially on the main queue.
@interface Q8BBLEPeer : NSObject <CBPeripheralManagerDelegate> {
    CBPeripheralManager *_manager;
    CBMutableService *_service;
    CBUUID *_characteristicUUID;
    BOOL _published;
    BOOL _ready;
    struct q8b_ble_peer _session;
}
- (void)start:(unsigned)seconds;
- (void)finish:(int)status reason:(const char *)reason;
@end

@implementation Q8BBLEPeer

- (void)finish:(int)status reason:(const char *)reason {
    if (_manager.state == CBManagerStatePoweredOn) {
        if (_manager.isAdvertising) [_manager stopAdvertising];
        if (_published) [_manager removeService:_service];
    }
    if (status) fprintf(stderr, "Q8B_BLE_PEER FAIL %s\n", reason);
    else puts("Q8B_BLE_PEER PASS");
    exit(status);
}

- (void)start:(unsigned)seconds {
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (self->_session.phase != Q8B_BLE_MATCHED)
            [self finish:124 reason:self->_session.phase == Q8B_BLE_WAIT_ECHO ? "timeout-after-read" : "timeout"];
    });
    if (@available(macOS 10.15, *)) {
        CBManagerAuthorization authorization = CBManager.authorization;
        if (authorization == CBManagerAuthorizationRestricted || authorization == CBManagerAuthorizationDenied)
            [self finish:EX_NOPERM reason:"unauthorized"];
    }
    arc4random_buf(_session.nonce, sizeof _session.nonce);
    _manager = [[CBPeripheralManager alloc] initWithDelegate:self queue:dispatch_get_main_queue()
                                                    options:@{ CBPeripheralManagerOptionShowPowerAlertKey: @NO }];
}

- (void)peripheralManagerDidUpdateState:(CBPeripheralManager *)manager {
    switch (manager.state) {
        case CBManagerStateUnknown:
        case CBManagerStateResetting:
            if (_service) [self finish:EX_UNAVAILABLE reason:"reset"];
            return;
        case CBManagerStateUnauthorized:
            [self finish:EX_NOPERM reason:"unauthorized"];
            return;
        case CBManagerStatePoweredOff:
            [self finish:EX_UNAVAILABLE reason:"powered-off"];
            return;
        case CBManagerStateUnsupported:
            [self finish:EX_UNAVAILABLE reason:"unsupported"];
            return;
        case CBManagerStatePoweredOn:
            break;
        default:
            [self finish:EX_UNAVAILABLE reason:"unavailable"];
            return;
    }
    if (_service) return;
    _characteristicUUID = host_uuid(q8b_ble_characteristic_uuid_le);
    CBMutableCharacteristic *echo = [[CBMutableCharacteristic alloc]
        initWithType:_characteristicUUID properties:CBCharacteristicPropertyRead | CBCharacteristicPropertyWrite
        value:nil permissions:CBAttributePermissionsReadable | CBAttributePermissionsWriteable];
    _service = [[CBMutableService alloc] initWithType:host_uuid(q8b_ble_service_uuid_le) primary:YES];
    _service.characteristics = @[echo];
    [manager addService:_service];
}

- (void)peripheralManager:(CBPeripheralManager *)manager didAddService:(CBService *)service error:(NSError *)error {
    if (error || ![service.UUID isEqual:_service.UUID]) [self finish:EX_SOFTWARE reason:"add-service"];
    _published = YES;
    [manager startAdvertising:@{ CBAdvertisementDataServiceUUIDsKey: @[service.UUID] }];
}

- (void)peripheralManagerDidStartAdvertising:(CBPeripheralManager *)manager error:(NSError *)error {
    if (error) [self finish:EX_SOFTWARE reason:"advertising"];
    _ready = YES;
    puts("Q8B_BLE_PEER READY");
}

- (CBATTError)validate:(CBATTRequest *)request central:(uint8_t *)central {
    if (!_ready || ![request.characteristic.UUID isEqual:_characteristicUUID]) return CBATTErrorInvalidHandle;
    NSUUID *identifier = request.central.identifier;
    if (!identifier) return CBATTErrorInsufficientAuthorization;
    [identifier getUUIDBytes:central];
    return CBATTErrorSuccess;
}

- (void)peripheralManager:(CBPeripheralManager *)manager didReceiveReadRequest:(CBATTRequest *)request {
    uuid_t central;
    CBATTError result = [self validate:request central:central];
    if (result == CBATTErrorSuccess) {
        result = (CBATTError)q8b_ble_peer_read(&_session, central, request.offset);
        if (result == CBATTErrorSuccess) {
            request.value = [NSData dataWithBytes:_session.nonce length:sizeof _session.nonce];
            puts("Q8B_BLE_PEER READ");
        }
    }
    [manager respondToRequest:request withResult:result];
}

- (void)peripheralManager:(CBPeripheralManager *)manager didReceiveWriteRequests:(NSArray<CBATTRequest *> *)requests {
    // CoreBluetooth requires one response for the entire batch.
    CBATTRequest *request = requests.firstObject;
    if (!request) return;
    uuid_t central;
    CBATTError result = [self validate:request central:central];
    if (result == CBATTErrorSuccess) {
        NSData *value = request.value;
        result = (CBATTError)q8b_ble_peer_write(&_session, central, request.offset, requests.count,
                                                value.bytes, value.length);
    }
    [manager respondToRequest:request withResult:result];
    if (result != CBATTErrorSuccess) return;
    [manager stopAdvertising];
    // Let the system send ATT_WRITE_RSP before removing the service.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 250 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        [self finish:EX_OK reason:NULL];
    });
}

@end

static unsigned timeout_seconds(int argc, const char *argv[]) {
    if (argc != 3 || strcmp(argv[1], "--timeout") || argv[2][0] == '0') return 0;
    unsigned seconds = 0;
    for (const char *p = argv[2]; *p; ++p) {
        if (*p < '0' || *p > '9') return 0;
        seconds = seconds * 10 + (unsigned)(*p - '0');
        if (seconds > 3600) return 0;
    }
    return seconds;
}

int main(int argc, const char *argv[]) {
    unsigned seconds = timeout_seconds(argc, argv);
    if (!seconds) {
        fputs("usage: q8b_ble_peer --timeout SECONDS (1..3600)\n"
              "exit: 0 echo matched, 64 usage, 69 powered off/unsupported/reset, "
              "70 service/advertising failure, 77 unauthorized, 124 timeout\n", stderr);
        return EX_USAGE;
    }
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        Q8BBLEPeer *peer = [Q8BBLEPeer new];
        const int signals[] = { SIGINT, SIGTERM };
        static dispatch_source_t sources[2];
        for (unsigned i = 0; i < 2; ++i) {
            int signum = signals[i];
            signal(signum, SIG_IGN);
            sources[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)signum, 0,
                                                dispatch_get_main_queue());
            dispatch_source_set_event_handler(sources[i], ^{
                [peer finish:128 + signum reason:"interrupted"];
            });
            dispatch_resume(sources[i]);
        }
        [peer start:seconds];
        dispatch_main();
    }
}
