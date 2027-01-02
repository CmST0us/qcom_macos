// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include <initializer_list>
#include "../package/QcomMacosWifiJoin.h"

using namespace QcomMacosWifi;

static void layout(size_t size)
{
    const bool modern = size == kAssociation27;
    uint8_t wire[kAssociation27]{};
    wire[0] = 1;
    wire[modern ? 8 : 6] = 1;
    wire[modern ? 12 : 8] = Wpa2Psk;
    NetworkSelection network{};
    network.ssidLength = 32;
    network.bssid[0] = 2;
    network.cipher = 6;
    network.keyLength = 32;
    for (unsigned i = 0; i < sizeof network.ssid; ++i) {
        network.ssid[i] = uint8_t(i + 1);
        network.key[i] = uint8_t(63 - i);
    }
    auto check = [&](int expected) {
        memcpy(wire + (modern ? 16 : 12), &network, sizeof network);
        mtk_join_params params;
        memset(&params, 0xa5, sizeof params);
        AssociationFormat format{};
        assert(decodeAssociation(wire, size, params, &format) == expected);
        if (wire[0] == 1) {
            assert(format.lower == wire[modern ? 8 : 6]);
            assert(format.upper == wire[modern ? 12 : 8]);
            assert(format.cipher == network.cipher);
        }
        if (expected) {
            mtk_join_params empty{};
            assert(!memcmp(&params, &empty, sizeof empty));
            return;
        }
        assert(params.version == MTK_USER_API_VERSION && params.key_type == MTK_KEY_PMK);
        assert(params.ssid_len == network.ssidLength && !memcmp(params.ssid, network.ssid, params.ssid_len));
        assert(!memcmp(params.bssid, network.bssid, 6));
        uint8_t expectedKey[32];
        if (network.cipher == 6) memcpy(expectedKey, network.key, sizeof expectedKey);
        else mtk_wpa_pmk(network.key, network.keyLength, network.ssid, network.ssidLength, expectedKey);
        assert(!memcmp(params.pmk, expectedKey, sizeof expectedKey));
        mtk_zero(&params, sizeof params);
        mtk_zero(expectedKey, sizeof expectedKey);
    };
    check(0);
    network.bssid[0] = 1;
    check(EINVAL);
    network.bssid[0] = 0;
    network.ssidLength = 0;
    check(EINVAL);
    network.ssidLength = 33;
    check(EINVAL);
    network.ssidLength = 1;
    network.keyLength = 31;
    check(EOPNOTSUPP);
    network.cipher = 10;
    network.keyLength = 8;
    check(0);
    network.keyLength = 63;
    check(0);
    network.keyLength = 64;
    check(EOPNOTSUPP);
    network.keyLength = 65;
    check(EINVAL);
    network.keyLength = 0;
    check(EOPNOTSUPP);
    network.cipher = 6;
    network.keyLength = 32;
    network.keyVersion = 2;
    check(EINVAL);
    network.keyVersion = 1;
    check(0);
    wire[modern ? 12 : 8] = 0x10; // FT-PSK
    check(EOPNOTSUPP);
    wire[modern ? 12 : 8] = 4; // Enterprise
    check(EOPNOTSUPP);
    wire[modern ? 12 : 8] = Wpa2Psk;
    wire[modern ? 8 : 6] = 2;
    check(EOPNOTSUPP);
    wire[modern ? 8 : 6] = 0;
    wire[modern ? 12 : 8] = 0;
    check(EOPNOTSUPP);
    wire[0] = 2;
    check(EINVAL);
    mtk_join_params unused{};
    assert(decodeAssociation(wire, size - 1, unused) == EINVAL);
    assert(decodeAssociation(nullptr, size, unused) == EINVAL);
}

int main()
{
    layout(kLegacyAssociation);
    layout(kAssociation27);
    JoinState flow{};
    assert(!flow.busy(JoinOwner::System, false));
    flow.accepted(JoinOwner::System, false, true);
    assert(flow.pending && flow.modern && flow.busy(JoinOwner::System, false));
    assert(flow.surveying(MTK_JOIN_NOT_FOUND, 100, 201));
    assert(flow.surveying(MTK_JOIN_SECURITY, UINT32_MAX - 2500, 900));
    assert(!flow.surveying(MTK_JOIN_NOT_FOUND, 100, 20100));
    assert(!flow.surveying(MTK_JOIN_WRONG_KEY, 100, 201));
    assert(!flow.busy(JoinOwner::System, true) && flow.busy(JoinOwner::Host, true));
    flow.accepted(JoinOwner::System, true, false);
    assert(flow.pending && flow.modern && flow.draining && flow.busy(JoinOwner::Host, false));
    assert(flow.busy(JoinOwner::System, false));
    flow.draining = false;
    flow.pending = false;
    assert(!flow.busy(JoinOwner::Host, false));
    flow.accepted(JoinOwner::Host, false, false);
    flow.pending = false;
    assert(!flow.busy(JoinOwner::Host, false));
    assert(flow.busy(JoinOwner::System, false) && flow.busy(JoinOwner::System, true));
    mtk_status status{};
    assert(associationResult(status) == Pending);
    status.last_result = MTK_JOIN_CANCELLED;
    assert(associationResult(status) == Failed);
    status.last_result = MTK_JOIN_OK;
    status.joins = 1;
    assert(associationResult(status) == Failed);
    status.link_up = status.port_open = 1;
    assert(associationResult(status) == Failed);
    status.security = MTK_SEC_RSN;
    assert(associationResult(status) == Joined);
    LinkUpdate update{};
    status.bssid[0] = 2;
    update.changed(true, true);
    assert(!update.up && !update.result);
    update.complete(status, true, true);
    assert(update.up && update.result == Joined && update.modern && update.bssid[0] == 2);
    update.changed(false, false);
    assert(!update.up && update.result == Failed && !update.bssid[0]);
    update = {};
    update.changed(true, false);
    assert(update.up && !update.result);
    update.complete(status, true, false);
    assert(update.up && !update.result && !update.bssid[0]);
    status.port_open = 0;
    assert(associationResult(status) == Failed);
    status.last_result = MTK_JOIN_PENDING;
    assert(associationResult(status) == Pending);
    status.last_result = MTK_JOIN_WRONG_KEY;
    assert(associationResult(status) == BadKey);
    for (unsigned code : {MTK_JOIN_AUTH_TIMEOUT, MTK_JOIN_ASSOC_TIMEOUT, MTK_JOIN_HANDSHAKE_TIMEOUT}) {
        status.last_result = code;
        assert(associationResult(status) == TimedOut);
    }
    puts("PASS Apple80211 association layouts, WPA2 selection and reported station result");
}
