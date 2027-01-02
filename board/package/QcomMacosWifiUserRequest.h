// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple80211 structure method on 26C5035r. Adapted from UniXNU-sheng
// (2840883), package/ShengEthernet.cpp. See ../UNIXNU-LICENSE.
#pragma once

#include "QcomMacosWifiRequest.h"
#include <string.h>

namespace QcomMacosWifi {

// One private copy per call. Only the embedded bytes belong to the request.
// The pointer in the BSD trailer is never a source or destination here.
struct UserRequest {
    uint32_t command;
    uint32_t sent;
    uint8_t payload[0x3c00];
    Request request;

    bool prepare(uint32_t room) {
        request.address = 0;
        request.reserved = 0;
        if (sent > sizeof payload || request.length > sizeof payload) return false;
        if (command == Set) {
            if (!request.length) request.length = sent;
            return request.length <= sent;
        }
        if (command != Get || !room) return false;
        // A three-byte country and four-byte connection ID both have
        // buffers. Only sent=0, length=0, room=4 denotes a scalar req_val.
        if (!request.length && sent) request.length = sent;
        if (!request.length && room > sizeof request.value)
            request.length = room < sizeof payload ? room : sizeof payload;
        if (request.length > room) request.length = room;
        if (!request.length && room < sizeof request.value) return false;
        memset(payload, 0, sizeof payload);
        return true;
    }
};

static_assert(sizeof(UserRequest) == 0x3c30);
static_assert(offsetof(UserRequest, request) == 0x3c08);
} // namespace QcomMacosWifi
