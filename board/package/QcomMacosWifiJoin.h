// SPDX-License-Identifier: BSD-2-Clause-Patent
// BSD association layouts and result codes from UniXNU-sheng 2840883f,
// package/WifiNet.cpp. Copyright (c) 2026, UniXNU contributors.
// See ../UNIXNU-LICENSE. Only infrastructure WPA2-Personal is supported.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include "MtkUserApi.h"
#include "MtkCrypto.h"

namespace QcomMacosWifi {
constexpr int Associate = 20, AssociationResult = 21, Disassociate = 22, Deauthenticate = 29;
constexpr size_t kLegacyAssociation = 592, kAssociation27 = 656;
// apple80211_authtype_upper (OpenIntelWireless, apple80211_var.h).
// 26C5035r sends 1/8/6 on both manual join and auto-join. Bit 4 is FT-PSK.
constexpr uint32_t Wpa2Psk = 1u << 3;

struct AssociationFormat {
    uint32_t lower, upper, cipher;
};

struct NetworkSelection {
    uint32_t ssidLength;
    uint8_t ssid[32], bssid[6], pad[2];
    uint32_t keyVersion, keyLength, cipher;
    uint16_t flags, index;
    uint8_t key[64];
};
static_assert(sizeof(NetworkSelection) == 124 && offsetof(NetworkSelection, key) == 60);

// Accept only the two known request sizes. The trailing bytes are not
// needed to join. Decode before entering the work loop, then erase both
// the caller-owned wire buffer and the short-lived station parameters.
inline int decodeAssociation(const uint8_t *wire, size_t length, mtk_join_params &params,
                             AssociationFormat *format = nullptr)
{
    mtk_zero(&params, sizeof params);
    if (format) *format = {};
    if (!wire || (length != kLegacyAssociation && length != kAssociation27)) return EINVAL;
    uint32_t version = 0;
    memcpy(&version, wire, sizeof version);
    if (version != 1) return EINVAL;
    const bool modern = length == kAssociation27;
    uint32_t lower = 0, upper = 0;
    const size_t width = modern ? sizeof(uint32_t) : sizeof(uint16_t);
    memcpy(&lower, wire + (modern ? 8 : 6), width);
    memcpy(&upper, wire + (modern ? 12 : 8), width);
    NetworkSelection network;
    memcpy(&network, wire + (modern ? 16 : 12), sizeof network);
    if (format) *format = {lower, upper, network.cipher};
    int rc = 0;
    if (lower > 1 || upper != Wpa2Psk) {
        rc = EOPNOTSUPP;
    } else if (network.keyVersion > 1 || !network.ssidLength || network.ssidLength > sizeof network.ssid ||
               (network.bssid[0] & 1) || network.keyLength > sizeof network.key) {
        rc = EINVAL;
    } else if (network.cipher == 6 && network.keyLength == sizeof params.pmk) {
        memcpy(params.pmk, network.key, sizeof params.pmk);
    } else if (network.cipher == 10 && network.keyLength >= 8 && network.keyLength <= 63) {
        mtk_wpa_pmk(network.key, network.keyLength, network.ssid, network.ssidLength, params.pmk);
    } else {
        rc = EOPNOTSUPP;
    }
    if (!rc) {
        params.version = MTK_USER_API_VERSION;
        params.ssid_len = static_cast<uint8_t>(network.ssidLength);
        params.key_type = MTK_KEY_PMK;
        memcpy(params.ssid, network.ssid, network.ssidLength);
        memcpy(params.bssid, network.bssid, sizeof params.bssid);
    }
    mtk_zero(&network, sizeof network);
    return rc;
}

enum { Pending = 0, Joined = 1, Failed = 2, TimedOut = 9, BadKey = 21 };

enum class JoinOwner { None, Host, System };

// Called only on the station work loop. WTL drains coreDisconnect on its
// next tick. Accepting a new join before that point would let the previous
// cancellation overwrite the new request's result.
struct JoinState {
    JoinOwner owner;
    bool pending, draining, modern;

    bool busy(JoinOwner source, bool leave) const {
        if (owner != JoinOwner::None && owner != source) return true;
        return !leave && (pending || draining);
    }

    void accepted(JoinOwner source, bool leave, bool currentLayout) {
        owner = leave ? JoinOwner::None : source;
        draining = leave;
        // An accepted cancellation still owes the original requester one
        // terminal KEV, encoded in the original association's layout.
        if (!leave) {
            pending = true;
            modern = currentLayout;
        }
    }

    bool surveying(uint32_t result, uint32_t missingSince, uint32_t now) const {
        // WTL's initial cache miss starts a rescan after 5 s. Its result
        // can arrive seconds later. Keep GET21 and KEV 9 pending together.
        return pending && (result == MTK_JOIN_NOT_FOUND || result == MTK_JOIN_SECURITY) &&
               missingSince && now - missingSince < 20000;
    }
};

inline unsigned associationResult(const mtk_status &status)
{
    if (status.last_result == MTK_JOIN_PENDING) return Pending;
    if (status.last_result == MTK_JOIN_OK && !status.link_up && !status.port_open && !status.joins)
        return Pending;
    if (status.last_result == MTK_JOIN_OK)
        return status.link_up && status.port_open && status.security == MTK_SEC_RSN ? Joined : Failed;
    if (status.last_result == MTK_JOIN_WRONG_KEY) return BadKey;
    if (status.last_result == MTK_JOIN_AUTH_TIMEOUT || status.last_result == MTK_JOIN_ASSOC_TIMEOUT ||
        status.last_result == MTK_JOIN_HANDSHAKE_TIMEOUT) return TimedOut;
    return Failed;
}

// The gate updates this snapshot under the same lock the worker uses to
// copy it. Unsolicited reconnections have a link edge but no SET 20 owner.
struct LinkUpdate {
    bool up, modern;
    unsigned result;
    uint8_t bssid[6];

    void changed(bool connected, bool pending) {
        if (connected && pending) return;
        up = connected;
        if (!up && result == Joined) {
            result = Failed;
            memset(bssid, 0, sizeof bssid);
        }
    }

    void complete(const mtk_status &status, bool currentLayout, bool native) {
        up = status.link_up && status.port_open;
        modern = currentLayout;
        result = native ? associationResult(status) : 0;
        if (result == Joined) memcpy(bssid, status.bssid, sizeof bssid);
        else memset(bssid, 0, sizeof bssid);
    }
};
} // namespace QcomMacosWifi
