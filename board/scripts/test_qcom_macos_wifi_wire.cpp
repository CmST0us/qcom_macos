// SPDX-License-Identifier: BSD-2-Clause-Patent
// Synthetic WTL v6 fixtures checked against the UniXNU-sheng 26C5035r ABI.
// Reference headers copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
#include "../package/QcomMacosWifiWire.h"
#include "../../third_party/UniXNU-sheng/package/WifiScan.h"
#include "../../third_party/UniXNU-sheng/package/WifiScanResult.h"
#include <cassert>
#include <cstdio>

using QcomMacosWifi::Channel;
using QcomMacosWifi::ScanChannels;
using QcomMacosWifi::ScanResult;
using QcomMacosWifi::fillChannel;
using QcomMacosWifi::fillScan;

static_assert(sizeof(Channel) == SHENG_WIFI_SCAN_CHANNEL_ENTRY);
static_assert(QcomMacosWifi::ScanReadLimit == SHENG_WIFI_SCAN_CHANNELS_READ);
static_assert(sizeof(ScanResult) == sizeof(sheng_wifi_scan_result));

template <typename T>
static bool zeroed(const T &value) {
    const uint8_t zeros[sizeof(T)] = {};
    return memcmp(&value, zeros, sizeof(value)) == 0;
}

static void testChannels() {
    const struct {
        mtk_chan input;
        uint32_t flags;
        uint32_t mhz;
    } cases[] = {
        {{MTK_CHAN_2G, MTK_BW_20, 1, 1, 0}, 0x000a, 2412},
        {{MTK_CHAN_2G, MTK_BW_40, 11, 9, 0}, 0x000c, 2462},
        {{MTK_CHAN_2G, MTK_BW_20, 13, 13, MTK_CHAN_F_PASSIVE}, 0x000a, 2472},
        {{MTK_CHAN_2G, MTK_BW_20, 14, 14, 0}, 0x000a, 2484},
        {{MTK_CHAN_5G, MTK_BW_20, 36, 36, 0}, 0x0012, 5180},
        {{MTK_CHAN_5G, MTK_BW_40, 48, 46, 0}, 0x0014, 5240},
        {{MTK_CHAN_5G, MTK_BW_20, 52, 52, MTK_CHAN_F_PASSIVE | MTK_CHAN_F_DFS}, 0x0012, 5260},
        {{MTK_CHAN_5G, MTK_BW_80, 100, 106, MTK_CHAN_F_DFS}, 0x0410, 5500},
        {{MTK_CHAN_5G, MTK_BW_160, 36, 50, 0}, 0x0810, 5180},
        {{MTK_CHAN_5G, MTK_BW_80, 149, 155, 0}, 0x0410, 5745},
        {{MTK_CHAN_5G, MTK_BW_20, 165, 165, MTK_CHAN_F_PASSIVE}, 0x0012, 5825},
    };
    Channel out{};
    for (const auto &c : cases) {
        assert(fillChannel(out, c.input));
        assert(out.version == 1 && out.channel == c.input.chan && out.flags == c.flags);
        assert(sheng_wifi_channel_mhz(out.channel, out.flags) == c.mhz);
    }
    const mtk_chan invalid[] = {
        {MTK_CHAN_2G, MTK_BW_20, 0, 0, 0},
        {MTK_CHAN_2G, MTK_BW_20, 36, 36, 0},
        {MTK_CHAN_2G, MTK_BW_20, 1, 1, MTK_CHAN_F_DFS},
        {MTK_CHAN_2G, MTK_BW_40, 14, 12, 0},
        {MTK_CHAN_2G, MTK_BW_80, 6, 6, 0},
        {MTK_CHAN_5G, MTK_BW_20, 6, 6, 0},
        {MTK_CHAN_5G, MTK_BW_20, 42, 42, 0},
        {MTK_CHAN_5G, MTK_BW_20, 68, 68, 0},
        {MTK_CHAN_5G, MTK_BW_20, 36, 36, 0x8000},
        {MTK_CHAN_5G, MTK_BW_80, 165, 155, 0},
        {MTK_CHAN_5G, 255, 36, 36, 0},
        {MTK_CHAN_6G, MTK_BW_20, 1, 1, 0},
        {255, MTK_BW_20, 1, 1, 0},
    };
    for (const auto &c : invalid) {
        memset(&out, 0xa5, sizeof(out));
        assert(!fillChannel(out, c) && zeroed(out));
    }
}

static void testScanChannels() {
    const uint8_t domain[] = {1, 6, 13, 36, 52, 149};
    const Channel entries[] = {
        {1, 52, 0x92}, {1, 13, 0x8a}, {1, 52, 0x112}, {1, 36, 0x410},
        {1, 6, 0x2000}, {1, 6, 0x2008}, {1, 1, 0x18}, {1, 1, 0x10},
        {1, 149, 0x08}, {1, 14, 0x08}, {1, 0x106, 0x08}, {2, 1, 0x08},
    };
    auto selected = ScanChannels::select(entries, sizeof(entries) / sizeof(Channel), domain, sizeof(domain), 3);
    uint8_t pairs[128]{};
    const uint8_t expected[] = {2, 52, 1, 13, 2, 36};
    assert(selected.count == 3 && selected.writePairs(pairs, domain, sizeof(domain), 3) == 3);
    assert(!memcmp(pairs, expected, sizeof(expected)));

    // All candidates dropped on a domain change. Fall back to the new
    // domain, including its own band boundary.
    const uint8_t changed[] = {1, 6, 149};
    const uint8_t full[] = {1, 1, 1, 6, 2, 149};
    assert(selected.writePairs(pairs, changed, sizeof(changed), 2) == 3 && !selected.count);
    assert(!memcmp(pairs, full, sizeof(full)));
    assert(!ScanChannels::select(entries + 4, 8, domain, sizeof(domain), 3).count);
}

static mtk_bss_info sample() {
    mtk_bss_info in{};
    const uint8_t bssid[] = {0x02, 0, 0, 0x19, 0x25, 0x06};
    const uint8_t ies[] = {0, 4, 'Q', 0, 0xff, 'B', 3, 1, 6};
    memcpy(in.bssid, bssid, sizeof(bssid));
    in.channel = 6;
    in.rssi = -52;
    in.beacon_interval = 100;
    in.capability = 0x0421;
    in.age_ms = 4321;
    in.ssid_len = 4;
    memset(in.ssid, 0xcc, sizeof(in.ssid));
    memcpy(in.ssid, ies + 2, in.ssid_len);
    in.ie_len = sizeof(ies);
    memset(in.ie, 0xdd, sizeof(in.ie));
    memcpy(in.ie, ies, sizeof(ies));
    return in;
}

static void testRecord() {
    auto in = sample();
    constexpr uint64_t now = 9876543210ull;
    sheng_wifi_scan_result expected{};
    expected.version = 1;
    expected.ch = {1, 6, 0x000a};
    expected.noise_known = 1;
    expected.noise = -95;
    expected.rssi = -52;
    expected.snr = 43;
    expected.beacon_interval = 100;
    expected.capability = 0x0421;
    memcpy(expected.bssid, in.bssid, sizeof(in.bssid));
    expected.ssid_length = 4;
    memcpy(expected.ssid, in.ssid, 4);
    sheng_wifi_scan_result_stamp(&expected, in.ie, in.ie_len, in.age_ms, now, sizeof(expected));

    ScanResult out;
    memset(&out, 0xa5, sizeof(out));
    assert(fillScan(out, in, now, sizeof(out)));
    assert(memcmp(&out, &expected, sizeof(out)) == 0);
    assert(out.timestamp == 5555543210ull);

    in.channel = 149;
    in.ssid_len = 0;
    in.ie_len = 0;
    in.rssi = -127;
    in.age_ms = UINT32_MAX;
    assert(fillScan(out, in, now, sizeof(out)));
    assert(out.ch.channel == 149 && out.ch.flags == 0x0012);
    assert(!out.ssid_length && zeroed(out.ssid) && !out.elements_length && zeroed(out.elements));
    assert(out.rssi == -127 && !out.noise_known && !out.noise && !out.snr);
    assert(out.age_ms == UINT32_MAX && out.timestamp == 0);
}

static void testLimits() {
    auto in = sample();
    in.age_ms = 0;
    in.ssid_len = sizeof(in.ssid);
    in.ie_len = sizeof(in.ie);
    static_assert(sizeof(in.ie) == 512);
    // A full cache with a maximum-size vendor IE and a zero-length final IE.
    in.ie[0] = 0;
    in.ie[1] = in.ssid_len;
    memcpy(in.ie + 2, in.ssid, in.ssid_len);
    in.ie[34] = 0xdd;
    in.ie[35] = 255;
    in.ie[291] = 0xdd;
    in.ie[292] = 217;
    in.ie[510] = 127;
    in.ie[511] = 0;
    ScanResult out;
    assert(fillScan(out, in, 1234, UINT32_MAX));
    assert(out.timestamp == 1234 && !out.age_ms);
    assert(out.ssid_length == 32 && memcmp(out.ssid, in.ssid, 32) == 0);
    assert(out.elements_length == sizeof(in.ie));

    // UniXNU stamps a byte count. Supply only the last complete IE boundary.
    const uint16_t ends[] = {34, 291, 510, 512};
    for (uint32_t room = 0; room <= sizeof(in.ie) + 1; ++room) {
        const uint32_t capacity = SHENG_WIFI_SCAN_ELEMENTS + room;
        assert(fillScan(out, in, 1234, capacity));
        uint16_t kept = 0;
        for (auto end : ends)
            if (end <= room) kept = end;
        sheng_wifi_scan_result reference{};
        sheng_wifi_scan_result_stamp(&reference, in.ie, kept, 0, 1234, capacity);
        assert(out.elements_length == reference.elements_length);
        assert(memcmp(out.elements, reference.elements, sizeof(out.elements)) == 0);
    }
}

static void reject(const mtk_bss_info &in, uint32_t capacity = sizeof(ScanResult)) {
    ScanResult out;
    memset(&out, 0xa5, sizeof(out));
    assert(!fillScan(out, in, 1234, capacity) && zeroed(out));
}

static constexpr uint8_t rsn[] = {
    48, 20, 1, 0, 0, 0x0f, 0xac, 4, 1, 0, 0, 0x0f, 0xac, 4,
    1, 0, 0, 0x0f, 0xac, 2, 0, 0,
};
static constexpr uint8_t wpa[] = {
    0xdd, 22, 0, 0x50, 0xf2, 1, 1, 0, 0, 0x50, 0xf2, 2,
    1, 0, 0, 0x50, 0xf2, 2, 1, 0, 0, 0x50, 0xf2, 2,
};

static void testCacheCut() {
    auto in = sample();
    in.security = MTK_SEC_RSN;
    in.capability |= 0x10;
    // Reproduce a 522-byte list. bssNote keeps just 12 bytes of the last
    // 22-byte vendor IE. Its OUI is shared with WPA, but the type is WPS.
    uint8_t ies[522]{};
    memcpy(ies, in.ie, in.ie_len);
    memcpy(ies + in.ie_len, rsn, sizeof(rsn));
    assert(in.ie_len + sizeof(rsn) == 31);
    ies[31] = 0xdd;
    ies[32] = 255;
    ies[288] = 0xdd;
    ies[289] = 210;
    const uint8_t wps[] = {0xdd, 20, 0, 0x50, 0xf2, 4};
    memcpy(ies + 500, wps, sizeof(wps));
    assert(500 + 2 + ies[501] == sizeof(ies));
    in.ie_len = sizeof(in.ie);
    memcpy(in.ie, ies, in.ie_len);

    ScanResult out;
    assert(fillScan(out, in, 1234, sizeof(out)));
    assert(out.elements_length == 500 && !memcmp(out.elements, ies, 500));
    assert(!out.elements[500] && out.capability == in.capability);
    assert(fillScan(out, in, 1234, SHENG_WIFI_SCAN_ELEMENTS + 499));
    assert(out.elements_length == 288 && !memcmp(out.elements, ies, 288));
    assert(!out.elements[288]);
    // A second, incomplete security IE must not disappear behind a valid RSN.
    in.ie[505] = 1;
    reject(in);
    memcpy(in.ie + 500, rsn, sizeof(in.ie) - 500);
    reject(in);
}

static void testSecurityElements() {
    const struct {
        const uint8_t *ie;
        uint16_t size;
        uint8_t security;
    } cases[] = {{rsn, sizeof(rsn), MTK_SEC_RSN}, {wpa, sizeof(wpa), MTK_SEC_WPA1}};
    ScanResult out;
    for (const auto &c : cases) {
        auto in = sample();
        const uint16_t offset = in.ie_len;
        in.security = c.security;
        reject(in); // WTL reports protection but the matching IE is absent.
        memcpy(in.ie + offset, c.ie, c.size);
        in.ie_len += c.size;
        for (unsigned room = 0; room < in.ie_len; ++room)
            reject(in, SHENG_WIFI_SCAN_ELEMENTS + room);
        assert(fillScan(out, in, 1234, SHENG_WIFI_SCAN_ELEMENTS + in.ie_len));
        assert(out.capability == (in.capability | 0x10));
        assert(out.elements_length == in.ie_len && !memcmp(out.elements, in.ie, in.ie_len));

        // bssParseSec falls back to Privacy or open after a cache cut.
        for (uint16_t n = 1; n < c.size; ++n) {
            in.ie_len = offset + n;
            in.security = MTK_SEC_OPEN;
            in.capability &= ~0x10;
            reject(in);
            in.security = MTK_SEC_WEP;
            in.capability |= 0x10;
            reject(in);
        }
        // A complete outer TLV still needs the two-byte version field.
        in.security = c.security;
        in.ie[offset + 1] = c.security == MTK_SEC_RSN ? 1 : 5;
        in.ie_len = offset + 2 + in.ie[offset + 1];
        reject(in);
    }

    // WTL selects RSN on mixed APs. Both complete elements must survive.
    auto mixed = sample();
    mixed.security = MTK_SEC_RSN;
    memcpy(mixed.ie + mixed.ie_len, rsn, sizeof(rsn));
    mixed.ie_len += sizeof(rsn);
    const uint32_t throughRsn = SHENG_WIFI_SCAN_ELEMENTS + mixed.ie_len;
    memcpy(mixed.ie + mixed.ie_len, wpa, sizeof(wpa));
    mixed.ie_len += sizeof(wpa);
    reject(mixed, throughRsn);
    assert(fillScan(out, mixed, 1234, sizeof(out)));
    assert(out.elements_length == mixed.ie_len && !memcmp(out.elements, mixed.ie, mixed.ie_len));
    mixed.security = MTK_SEC_WPA1;
    reject(mixed);

    auto in = sample();
    in.ie_len = 0;
    in.security = MTK_SEC_WEP;
    assert(fillScan(out, in, 1234, SHENG_WIFI_SCAN_ELEMENTS));
    assert(!out.elements_length && (out.capability & 0x10));
    in.security = MTK_SEC_RSN;
    reject(in);
    in.security = MTK_SEC_WPA1;
    reject(in);
    in.security = 0xff;
    reject(in);
}

static void testMalformedTail() {
    auto in = sample();
    const uint16_t kept = in.ie_len;
    const uint8_t tail[] = {1, 255, 3, 1, 6};
    memcpy(in.ie + kept, tail, sizeof(tail));
    ScanResult out;
    for (size_t n = 1; n <= sizeof(tail); ++n) {
        in.ie_len = kept + n;
        assert(fillScan(out, in, 1234, sizeof(out)));
        assert(out.elements_length == kept && !memcmp(out.elements, in.ie, kept));
        assert(!out.elements[kept]);
    }
}

static void testInvalidRecords() {
    auto in = sample();
    reject(in, 0);
    reject(in, SHENG_WIFI_SCAN_ELEMENTS - 1);
    in.ssid_len = 33;
    reject(in);
    in = sample();
    in.ie_len = sizeof(in.ie) + 1;
    reject(in);
    in = sample();
    in.channel = 0;
    reject(in);
    in.channel = 255;
    reject(in);
    in = sample();
    in.rssi = 1;
    reject(in);
    in.rssi = -128;
    reject(in);
    in = sample();
    in.bssid[0] = 1;
    reject(in);
    memset(in.bssid, 0, sizeof(in.bssid));
    reject(in);
}

int main() {
    testChannels();
    testScanChannels();
    testRecord();
    testLimits();
    testCacheCut();
    testSecurityElements();
    testMalformedTail();
    testInvalidRecords();
    std::puts("PASS Q8B Wi-Fi 26C5035r channels, scan ABI, timestamp, whole IEs (522 -> 512 -> 500), RSN/WPA and invalid input");
}
