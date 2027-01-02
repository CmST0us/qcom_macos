// SPDX-License-Identifier: MIT
// Offline only. No platform frameworks, controller or radio required.
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/qcom_macos_ble_peer.h"

static void check_uuid(const uint8_t wire[16], const char *canonical) {
    for (unsigned i = 0; i < 16; ++i) {
        if (*canonical == '-') ++canonical;
        unsigned byte;
        assert(sscanf(canonical, "%2x", &byte) == 1);
        assert(wire[15 - i] == byte);
        canonical += 2;
    }
    assert(!*canonical);
}

static void check_exchange(void) {
    struct qcom_macos_ble_peer peer = {
        .nonce = {0, 0x80, 0xff, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}
    };
    uint8_t central[16] = {0};
    uint8_t echo[16];
    assert(sizeof peer.nonce == sizeof echo);
    memcpy(echo, peer.nonce, sizeof echo);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRITE_NOT_PERMITTED);
    assert(qcom_macos_ble_peer_read(&peer, NULL, 0) == QCOM_MACOS_BLE_WRONG_READER);
    assert(qcom_macos_ble_peer_read(&peer, central, 1) == QCOM_MACOS_BLE_INVALID_OFFSET);
    assert(peer.phase == QCOM_MACOS_BLE_WAIT_READ);

    central[3] = 0x80;
    assert(qcom_macos_ble_peer_read(&peer, central, 0) == QCOM_MACOS_BLE_OK);
    assert(peer.phase == QCOM_MACOS_BLE_WAIT_ECHO);
    assert(qcom_macos_ble_peer_write(&peer, NULL, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRONG_READER);
    assert(qcom_macos_ble_peer_write(&peer, central, SIZE_MAX, 1, echo, 16) == QCOM_MACOS_BLE_INVALID_OFFSET);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 0, echo, 16) == QCOM_MACOS_BLE_REQUEST_NOT_SUPPORTED);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 2, echo, 16) == QCOM_MACOS_BLE_REQUEST_NOT_SUPPORTED);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, NULL, 16) == QCOM_MACOS_BLE_INVALID_LENGTH);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, SIZE_MAX) == QCOM_MACOS_BLE_INVALID_LENGTH);
    for (size_t length = 0; length <= 32; ++length) {
        if (length == 16) continue;
        assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, length) == QCOM_MACOS_BLE_INVALID_LENGTH);
    }
    for (size_t i = 0; i < 16; ++i) {
        central[i] ^= 1;
        assert(qcom_macos_ble_peer_read(&peer, central, 0) == QCOM_MACOS_BLE_WRONG_READER);
        assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRONG_READER);
        central[i] ^= 1;
        echo[i] ^= 1;
        assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRITE_NOT_PERMITTED);
        echo[i] ^= 1;
        assert(peer.phase == QCOM_MACOS_BLE_WAIT_ECHO);
    }

    // An identical retry keeps the original challenge. A match consumes it.
    assert(qcom_macos_ble_peer_read(&peer, central, 0) == QCOM_MACOS_BLE_OK);
    assert(!memcmp(peer.nonce, echo, sizeof echo));
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_OK);
    assert(peer.phase == QCOM_MACOS_BLE_MATCHED);
    assert(qcom_macos_ble_peer_read(&peer, central, 0) == QCOM_MACOS_BLE_READ_NOT_PERMITTED);
    assert(qcom_macos_ble_peer_write(&peer, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRITE_NOT_PERMITTED);
    assert(peer.phase == QCOM_MACOS_BLE_MATCHED);

    struct qcom_macos_ble_peer next = {.nonce = {1}};
    assert(qcom_macos_ble_peer_read(&next, central, 0) == QCOM_MACOS_BLE_OK);
    assert(qcom_macos_ble_peer_write(&next, central, 0, 1, echo, 16) == QCOM_MACOS_BLE_WRITE_NOT_PERMITTED);
    assert(next.phase == QCOM_MACOS_BLE_WAIT_ECHO);
}

int main(void) {
    check_uuid(qcom_macos_ble_service_uuid_le, "85E02EA3-08B2-400B-9BB3-902D5D39BFFA");
    check_uuid(qcom_macos_ble_characteristic_uuid_le, "85E02EA4-08B2-400B-9BB3-902D5D39BFFA");
    check_exchange();
    puts("PASS: BLE UUID byte order, read/echo, reader binding, invalid requests and replay");
    return 0;
}
