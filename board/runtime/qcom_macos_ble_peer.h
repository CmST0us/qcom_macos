// SPDX-License-Identifier: MIT
// Q8B central and the macOS test peripheral share the on-air UUIDs.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __OBJC__
#import <CoreBluetooth/CoreBluetooth.h>
#include <uuid/uuid.h>

// CoreBluetooth takes the canonical UUID byte order, opposite to AD and ATT.
static inline CBUUID *qcom_macos_ble_uuid(const uint8_t little_endian[16]) {
    uuid_t bytes;
    for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = little_endian[sizeof bytes - 1 - i];
    return [CBUUID UUIDWithNSUUID:[[NSUUID alloc] initWithUUIDBytes:bytes]];
}
#endif

enum { QCOM_MACOS_BLE_NONCE_SIZE = 16 };

// 85E02EA3-08B2-400B-9BB3-902D5D39BFFA. Look for a 16-byte entry in
// AD type 0x06 or 0x07. Both AD and ATT carry the entire UUID LSB first.
static const uint8_t qcom_macos_ble_service_uuid_le[16] = {
    0xfa, 0xbf, 0x39, 0x5d, 0x2d, 0x90, 0xb3, 0x9b,
    0x0b, 0x40, 0xb2, 0x08, 0xa3, 0x2e, 0xe0, 0x85
};

// 85E02EA4-08B2-400B-9BB3-902D5D39BFFA. On L2CAP CID 0x0004:
//   Read By Type Request   08 01 00 ff ff <characteristic UUID below>
//   Read By Type Response  09 12 <nonzero handle LE16> <16 opaque bytes>
//   Write Request          12 <same handle LE16> <same bytes in order>
//   Write Response         13
// CoreBluetooth exposes values and offsets. The USB central checks the actual
// opcodes, lengths and final response before disconnecting.
static const uint8_t qcom_macos_ble_characteristic_uuid_le[16] = {
    0xfa, 0xbf, 0x39, 0x5d, 0x2d, 0x90, 0xb3, 0x9b,
    0x0b, 0x40, 0xb2, 0x08, 0xa4, 0x2e, 0xe0, 0x85
};

enum qcom_macos_ble_phase { QCOM_MACOS_BLE_WAIT_READ, QCOM_MACOS_BLE_WAIT_ECHO, QCOM_MACOS_BLE_MATCHED };

// The host zero-initializes one session and fills nonce once per invocation.
// The reader's opaque CoreBluetooth identifier stays in memory.
struct qcom_macos_ble_peer {
    uint8_t nonce[QCOM_MACOS_BLE_NONCE_SIZE];
    uint8_t reader[16];
    enum qcom_macos_ble_phase phase;
};

// ATT status codes, also accepted by CBPeripheralManager.
enum qcom_macos_ble_result {
    QCOM_MACOS_BLE_OK = 0x00,
    QCOM_MACOS_BLE_READ_NOT_PERMITTED = 0x02,
    QCOM_MACOS_BLE_WRITE_NOT_PERMITTED = 0x03,
    QCOM_MACOS_BLE_REQUEST_NOT_SUPPORTED = 0x06,
    QCOM_MACOS_BLE_INVALID_OFFSET = 0x07,
    QCOM_MACOS_BLE_WRONG_READER = 0x08,
    QCOM_MACOS_BLE_INVALID_LENGTH = 0x0d
};

static inline bool qcom_macos_ble_same_reader(const struct qcom_macos_ble_peer *peer, const uint8_t *central) {
    if (!central) return false;
    for (size_t i = 0; i < sizeof peer->reader; ++i)
        if (peer->reader[i] != central[i]) return false;
    return true;
}

static inline enum qcom_macos_ble_result qcom_macos_ble_peer_read(struct qcom_macos_ble_peer *peer,
                                                    const uint8_t *central, size_t offset) {
    if (offset) return QCOM_MACOS_BLE_INVALID_OFFSET;
    if (peer->phase == QCOM_MACOS_BLE_MATCHED) return QCOM_MACOS_BLE_READ_NOT_PERMITTED;
    if (peer->phase == QCOM_MACOS_BLE_WAIT_ECHO)
        return qcom_macos_ble_same_reader(peer, central) ? QCOM_MACOS_BLE_OK : QCOM_MACOS_BLE_WRONG_READER;
    if (!central) return QCOM_MACOS_BLE_WRONG_READER;
    for (size_t i = 0; i < sizeof peer->reader; ++i) peer->reader[i] = central[i];
    peer->phase = QCOM_MACOS_BLE_WAIT_ECHO;
    return QCOM_MACOS_BLE_OK;
}

static inline enum qcom_macos_ble_result qcom_macos_ble_peer_write(struct qcom_macos_ble_peer *peer,
                                                     const uint8_t *central, size_t offset,
                                                     size_t count, const uint8_t *value, size_t length) {
    if (count != 1) return QCOM_MACOS_BLE_REQUEST_NOT_SUPPORTED;
    if (offset) return QCOM_MACOS_BLE_INVALID_OFFSET;
    if (peer->phase != QCOM_MACOS_BLE_WAIT_ECHO) return QCOM_MACOS_BLE_WRITE_NOT_PERMITTED;
    if (!qcom_macos_ble_same_reader(peer, central)) return QCOM_MACOS_BLE_WRONG_READER;
    if (!value || length != sizeof peer->nonce) return QCOM_MACOS_BLE_INVALID_LENGTH;
    for (size_t i = 0; i < sizeof peer->nonce; ++i)
        if (peer->nonce[i] != value[i]) return QCOM_MACOS_BLE_WRITE_NOT_PERMITTED;
    peer->phase = QCOM_MACOS_BLE_MATCHED;
    return QCOM_MACOS_BLE_OK;
}
