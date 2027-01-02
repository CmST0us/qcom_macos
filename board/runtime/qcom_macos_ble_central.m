// SPDX-License-Identifier: MIT
// Run once in the desktop user's terminal after QCOM_MACOS_BLE_PEER READY.
#import <Foundation/Foundation.h>
#import <CoreBluetooth/CoreBluetooth.h>
#include <dispatch/dispatch.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include "qcom_macos_ble_peer.h"

__attribute__((used, section("__TEXT,__info_plist")))
static const char info_plist[] =
    "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
    "<plist version=\"1.0\"><dict>"
    "<key>CFBundleIdentifier</key><string>org.unixnu.QcomMacos.ble-central</string>"
    "<key>CFBundleName</key><string>QcomMacos BLE Central</string>"
    "<key>NSBluetoothAlwaysUsageDescription</key>"
    "<string>Find the Q8B BLE test service and return its 16-byte value to verify the connection.</string>"
    "</dict></plist>";

enum central_phase {
    WaitingForPower, Scanning, Connecting, DiscoveringService, DiscoveringCharacteristic,
    ReadingNonce, WritingEcho, Disconnecting
};

// CoreBluetooth can retain other attributes from earlier discovery operations.
static __kindof CBAttribute *unique_attribute(NSArray<CBAttribute *> *attributes, CBUUID *uuid) {
    CBAttribute *match = nil;
    for (CBAttribute *attribute in attributes) {
        if (![attribute.UUID isEqual:uuid]) continue;
        if (match) return nil;
        match = attribute;
    }
    return match;
}

// The main queue serializes discovery, GATT callbacks, signals and the deadline.
@interface QcomMacosBLECentral : NSObject <CBCentralManagerDelegate, CBPeripheralDelegate> {
    CBCentralManager *_manager;
    CBUUID *_serviceUUID;
    CBUUID *_characteristicUUID;
    CBPeripheral *_peer;
    CBService *_service;
    CBCharacteristic *_echo;
    enum central_phase _phase;
}
- (void)start:(unsigned)seconds;
- (void)fail:(int)status reason:(const char *)reason;
@end

@implementation QcomMacosBLECentral

- (void)fail:(int)status reason:(const char *)reason {
    if (_manager.state == CBManagerStatePoweredOn) {
        if (_phase == Scanning) [_manager stopScan];
        else if (_peer && _phase != Disconnecting) [_manager cancelPeripheralConnection:_peer];
    }
    fprintf(stderr, "QCOM_MACOS_BLE_CENTRAL FAIL %s\n", reason);
    exit(status);
}

- (void)start:(unsigned)seconds {
    // CoreBluetooth connection attempts have no built-in deadline.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, seconds * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [self fail:124 reason:"timeout"];
    });
    if (@available(macOS 10.15, *)) {
        CBManagerAuthorization authorization = CBManager.authorization;
        if (authorization == CBManagerAuthorizationDenied || authorization == CBManagerAuthorizationRestricted)
            [self fail:EX_NOPERM reason:"unauthorized"];
        if (authorization == CBManagerAuthorizationNotDetermined) puts("QCOM_MACOS_BLE_CENTRAL AUTH_PENDING");
    }
    _serviceUUID = qcom_macos_ble_uuid(qcom_macos_ble_service_uuid_le);
    _characteristicUUID = qcom_macos_ble_uuid(qcom_macos_ble_characteristic_uuid_le);
    _manager = [[CBCentralManager alloc] initWithDelegate:self queue:dispatch_get_main_queue()
                                                 options:@{ CBCentralManagerOptionShowPowerAlertKey: @NO }];
}

- (void)centralManagerDidUpdateState:(CBCentralManager *)manager {
    switch (manager.state) {
        case CBManagerStateUnknown:
        case CBManagerStateResetting:
            if (_phase != WaitingForPower) [self fail:EX_UNAVAILABLE reason:"reset"];
            return;
        case CBManagerStateUnauthorized:
            [self fail:EX_NOPERM reason:"unauthorized"];
            return;
        case CBManagerStatePoweredOff:
            [self fail:EX_UNAVAILABLE reason:"powered-off"];
            return;
        case CBManagerStateUnsupported:
            [self fail:EX_UNAVAILABLE reason:"unsupported"];
            return;
        case CBManagerStatePoweredOn:
            break;
        default:
            [self fail:EX_UNAVAILABLE reason:"unavailable"];
            return;
    }
    if (_phase != WaitingForPower) return;
    _phase = Scanning;
    puts("QCOM_MACOS_BLE_CENTRAL POWERED_ON");
    [manager scanForPeripheralsWithServices:@[_serviceUUID] options:nil];
}

- (void)centralManager:(CBCentralManager *)manager didDiscoverPeripheral:(CBPeripheral *)peripheral
     advertisementData:(NSDictionary<NSString *, id> *)advertisement RSSI:(NSNumber *)rssi {
    if (_phase != Scanning || ![advertisement[CBAdvertisementDataIsConnectable] boolValue] ||
        ![advertisement[CBAdvertisementDataServiceUUIDsKey] containsObject:_serviceUUID]) return;
    if (_peer) {
        if (![_peer.identifier isEqual:peripheral.identifier]) [self fail:EX_PROTOCOL reason:"multiple-peers"];
        return;
    }
    _peer = peripheral;
    // Leave the filtered scan open briefly to reject competing test peripherals.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 500 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        if (manager.state != CBManagerStatePoweredOn) return;
        self->_phase = Connecting;
        [manager stopScan];
        puts("QCOM_MACOS_BLE_CENTRAL DISCOVERED");
        [manager connectPeripheral:self->_peer options:nil];
    });
}

- (void)centralManager:(CBCentralManager *)manager didFailToConnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    if (peripheral != _peer || _phase != Connecting) return;
    _peer = nil;
    [self fail:EX_UNAVAILABLE reason:"connect"];
}

- (void)centralManager:(CBCentralManager *)manager didConnectPeripheral:(CBPeripheral *)peripheral {
    if (peripheral != _peer || _phase != Connecting) return;
    _phase = DiscoveringService;
    puts("QCOM_MACOS_BLE_CENTRAL CONNECTED");
    peripheral.delegate = self;
    [peripheral discoverServices:@[_serviceUUID]];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverServices:(NSError *)error {
    if (peripheral != _peer || _phase != DiscoveringService) return;
    if (error) [self fail:EX_IOERR reason:"discover-service"];
    _service = unique_attribute(peripheral.services, _serviceUUID);
    if (!_service.isPrimary) [self fail:EX_PROTOCOL reason:"service"];
    _phase = DiscoveringCharacteristic;
    [peripheral discoverCharacteristics:@[_characteristicUUID] forService:_service];
}

- (void)peripheral:(CBPeripheral *)peripheral didDiscoverCharacteristicsForService:(CBService *)service
             error:(NSError *)error {
    if (peripheral != _peer || service != _service || _phase != DiscoveringCharacteristic) return;
    if (error) [self fail:EX_IOERR reason:"discover-characteristic"];
    _echo = unique_attribute(service.characteristics, _characteristicUUID);
    CBCharacteristicProperties required = CBCharacteristicPropertyRead | CBCharacteristicPropertyWrite;
    if ((_echo.properties & required) != required) [self fail:EX_PROTOCOL reason:"characteristic"];
    _phase = ReadingNonce;
    [peripheral readValueForCharacteristic:_echo];
}

- (void)peripheral:(CBPeripheral *)peripheral didUpdateValueForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error {
    if (peripheral != _peer || characteristic != _echo || _phase != ReadingNonce) return;
    if (error) [self fail:EX_IOERR reason:"read"];
    NSData *nonce = characteristic.value;
    if (nonce.length != QCOM_MACOS_BLE_NONCE_SIZE) [self fail:EX_PROTOCOL reason:"read-length"];
    _phase = WritingEcho;
    printf("QCOM_MACOS_BLE_CENTRAL READ bytes=%u\n", (unsigned)nonce.length);
    [peripheral writeValue:nonce forCharacteristic:_echo type:CBCharacteristicWriteWithResponse];
}

- (void)peripheral:(CBPeripheral *)peripheral didWriteValueForCharacteristic:(CBCharacteristic *)characteristic
             error:(NSError *)error {
    if (peripheral != _peer || characteristic != _echo || _phase != WritingEcho) return;
    if (error) [self fail:EX_IOERR reason:"write"];
    _phase = Disconnecting;
    puts("QCOM_MACOS_BLE_CENTRAL WRITE_ACK");
    [_manager cancelPeripheralConnection:peripheral];
}

- (void)centralManager:(CBCentralManager *)manager didDisconnectPeripheral:(CBPeripheral *)peripheral
                 error:(NSError *)error {
    if (peripheral != _peer) return;
    _peer = nil;
    if (_phase != Disconnecting || error) [self fail:EX_IOERR reason:"disconnect"];
    puts("QCOM_MACOS_BLE_CENTRAL DISCONNECTED");
    puts("QCOM_MACOS_BLE_CENTRAL PASS");
    exit(EX_OK);
}

@end

static unsigned timeout_seconds(int argc, const char *argv[]) {
    if (argc == 1) return 60;
    if (argc != 3 || strcmp(argv[1], "--timeout") || argv[2][0] < '1' || argv[2][0] > '9') return 0;
    char *end;
    unsigned long seconds = strtoul(argv[2], &end, 10);
    if (*end || seconds > 3600) return 0;
    return (unsigned)seconds;
}

int main(int argc, const char *argv[]) {
    unsigned seconds = timeout_seconds(argc, argv);
    if (!seconds) {
        fputs("usage: QcomMacosBLE [--timeout SECONDS] (1..3600, default 60)\n", stderr);
        return EX_USAGE;
    }
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        QcomMacosBLECentral *central = [QcomMacosBLECentral new];
        const int signals[] = { SIGINT, SIGTERM };
        static dispatch_source_t sources[2];
        for (unsigned i = 0; i < 2; ++i) {
            int signum = signals[i];
            signal(signum, SIG_IGN);
            sources[i] = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, (uintptr_t)signum, 0,
                                                dispatch_get_main_queue());
            dispatch_source_set_event_handler(sources[i], ^{
                [central fail:128 + signum reason:"interrupted"];
            });
            dispatch_resume(sources[i]);
        }
        [central start:seconds];
        dispatch_main();
    }
}
