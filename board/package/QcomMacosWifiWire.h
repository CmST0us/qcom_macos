// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple80211 26C5035r layout and conversion adapted from UniXNU-sheng
// (2840883f), package/{WifiScanResult.h,WifiNet.cpp,WifiScan.h,WifiLink.h}.
// Copyright (c) 2026, UniXNU contributors. All rights reserved. See ../UNIXNU-LICENSE.
// Input ABI: WTLWireless (eea81087), src/core/MtkCoreApi.h and MtkScan.cpp.
// Copyright (C) 2026 watchthelight. See ../../third_party/WTLWireless/LICENSE (ISC).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "MtkCoreApi.h"

namespace QcomMacosWifi {

struct Channel {
    uint32_t version;
    uint32_t channel;
    uint32_t flags;
};

struct ScanResult {
    uint32_t version;
    Channel ch;
    uint16_t noise_known;
    int16_t noise;
    int16_t snr;
    int16_t rssi;
    uint16_t beacon_interval;
    uint16_t capability;
    uint8_t bssid[6];
    uint8_t rate_count;
    uint8_t unused0;
    uint32_t rates[15];
    uint8_t ssid_length;
    uint8_t ssid[32];
    uint8_t unused1[3];
    uint32_t age_ms;
    uint8_t flags;
    uint8_t unused2;
    uint16_t elements_length;
    uint8_t elements[2048];
    uint8_t unused3[68];
    uint64_t timestamp;
    uint8_t unused4[16];
};

static_assert(sizeof(Channel) == 12 && offsetof(Channel, flags) == 8);
static_assert(sizeof(ScanResult) == 0x8e8);
static_assert(offsetof(ScanResult, ch) == 0x04);
static_assert(offsetof(ScanResult, rssi) == 0x16);
static_assert(offsetof(ScanResult, bssid) == 0x1c);
static_assert(offsetof(ScanResult, ssid_length) == 0x60);
static_assert(offsetof(ScanResult, age_ms) == 0x84);
static_assert(offsetof(ScanResult, elements_length) == 0x8a);
static_assert(offsetof(ScanResult, elements) == 0x8c);
static_assert(offsetof(ScanResult, timestamp) == 0x8d0);
static_assert(sizeof(mtk_bss_info::bssid) == sizeof(ScanResult::bssid));
static_assert(sizeof(mtk_bss_info::ssid) == sizeof(ScanResult::ssid));
static_assert(sizeof(mtk_bss_info::ie) <= sizeof(ScanResult::elements));

constexpr uint32_t ScanReadLimit = 128;
constexpr uint32_t ScanMaxAgeMs = 60000;

struct ScanRequest {
    uint32_t count;    // Announced by Apple80211.
    uint32_t copied;   // Zero unless the whole list fits.
    uint32_t selected; // Distinct in-domain channels, before merging.
    Channel entries[ScanReadLimit];
};

// WTL's 2.4 and 5 GHz primary numbers are disjoint. An empty filter means
// the whole domain, including on boot and for connection-manager scans.
struct ScanChannels {
    uint8_t count;
    uint8_t numbers[64]; // UNI_SCAN_CHANNEL

    bool contains(uint8_t ch) const {
        return memchr(numbers, ch, count) != nullptr;
    }

    void add(uint8_t ch) {
        if (count < sizeof(numbers) && !contains(ch)) numbers[count++] = ch;
    }

    void merge(const ScanChannels &other) {
        if (!count || !other.count) {
            count = 0;
            return;
        }
        for (unsigned i = 0; i < other.count; ++i) add(other.numbers[i]);
    }

    // Match the full-width number and exactly one band (2.4, 5 or 6 GHz).
    // Only the firmware's domain table supplies regulatory flags.
    static ScanChannels select(const Channel *entries, uint32_t size, const uint8_t *domain,
                               uint32_t n, uint32_t n2) {
        ScanChannels result{};
        if (!entries || size > ScanReadLimit) return result;
        for (uint32_t i = 0; i < size; ++i) {
            const auto &entry = entries[i];
            if (entry.version != 1 || entry.channel > UINT8_MAX) continue;
            const uint32_t band = entry.flags & (0x8 | 0x10 | 0x2000);
            for (uint32_t k = 0; k < n; ++k) {
                if (entry.channel != domain[k]) continue;
                if (band == (k < n2 ? 0x8u : 0x10u)) result.add(domain[k]);
                break;
            }
        }
        return result;
    }

    // Resolve again at submission in case the country changed while queued.
    // Derive each firmware band from its original domain position.
    uint8_t writePairs(uint8_t *pairs, const uint8_t *domain, uint32_t n, uint32_t n2) {
        uint8_t kept = 0;
        for (unsigned i = 0; i < count; ++i) {
            const auto *ch = static_cast<const uint8_t *>(memchr(domain, numbers[i], n));
            if (!ch) continue;
            numbers[kept] = *ch;
            pairs[2 * kept] = ch < domain + n2 ? 1 : 2;
            pairs[2 * kept + 1] = *ch;
            ++kept;
        }
        count = kept == n ? 0 : kept;
        if (kept) return kept;
        for (uint32_t k = 0; k < n; ++k) {
            pairs[2 * k] = k < n2 ? 1 : 2;
            pairs[2 * k + 1] = domain[k];
        }
        return static_cast<uint8_t>(n);
    }
};

// The primary channels carried by WTL's 2.4/5 GHz scan and link interfaces.
// The core supplies the country-specific subset and passive restrictions.
inline bool fillChannel(Channel &out, const mtk_chan &in) {
    out = {};
    const uint16_t ch = in.chan;
    if (in.flags & ~(MTK_CHAN_F_PASSIVE | MTK_CHAN_F_DFS))
        return false;

    uint32_t flags;
    if (in.band == MTK_CHAN_2G) {
        if (ch < 1 || ch > 14 || in.bw > MTK_BW_40 || (in.flags & MTK_CHAN_F_DFS))
            return false;
        flags = 0x0008;
    } else if (in.band == MTK_CHAN_5G) {
        const bool lower = ch % 4 == 0 && ((ch >= 36 && ch <= 64) || (ch >= 100 && ch <= 144));
        const bool upper = ch % 4 == 1 && ch >= 149 && ch <= 165;
        if (!lower && !upper)
            return false;
        flags = 0x0010;
    } else {
        return false;
    }
    if ((ch == 14 || ch == 165) && in.bw != MTK_BW_20)
        return false;

    switch (in.bw) {
    case MTK_BW_20:  flags |= 0x0002; break;
    case MTK_BW_40:  flags |= 0x0004; break;
    case MTK_BW_80:  flags |= 0x0400; break;
    case MTK_BW_160: flags |= 0x0800; break;
    default: return false;
    }

    // WifiNet.cpp reports the primary, band and width. The supported-channel
    // list builder adds ACTIVE (0x80) only when WTL's in.flags is zero.
    out = {1, ch, flags};
    return true;
}

// MtkScan caps the cache before parsing security. Walk even past the caller's
// limit so a short reply cannot silently omit a later RSN or WPA element.
inline bool scanElementsLength(const mtk_bss_info &in, size_t room, uint16_t &length) {
    constexpr uint8_t wpaType[] = {0x00, 0x50, 0xf2, 0x01};
    if (in.ie_len > sizeof(in.ie)) return false;
    length = 0;
    bool hasRsn = false, hasWpa = false;
    size_t offset = 0;
    while (offset < in.ie_len) {
        const auto *ie = in.ie + offset;
        const size_t left = in.ie_len - offset;
        const bool rsn = ie[0] == 48;
        if (left < 2) {
            if (rsn || ie[0] == 0xdd) return false;
            break;
        }
        // A cut within the vendor signature may still be WPA. Other vendor
        // types (including WMM and WPS) can be trimmed like ordinary IEs.
        const size_t known = left - 2 < sizeof(wpaType) ? left - 2 : sizeof(wpaType);
        const bool wpa = ie[0] == 0xdd && ie[1] >= sizeof(wpaType) && !memcmp(ie + 2, wpaType, known);
        offset += 2u + ie[1];
        if (rsn || wpa) {
            // Both formats must include at least the two-byte version.
            if (offset > in.ie_len || offset > room || ie[1] < (rsn ? 2 : 6)) return false;
            hasRsn |= rsn;
            hasWpa |= wpa;
        }
        if (offset > in.ie_len) break;
        if (offset <= room) length = static_cast<uint16_t>(offset);
    }
    // bssParseSec prefers a parsed RSN over WPA1, then uses the Privacy bit.
    if (hasRsn) return in.security == MTK_SEC_RSN;
    if (hasWpa) return in.security == MTK_SEC_WPA1;
    return in.security == MTK_SEC_OPEN || in.security == MTK_SEC_WEP;
}

// out is always a full record. capacity limits the caller's copy-out, including
// the fixed prefix through elements_length. nowNs is continuous time in ns.
inline bool fillScan(ScanResult &out, const mtk_bss_info &in, uint64_t nowNs, uint32_t capacity) {
    memset(&out, 0, sizeof(out));
    constexpr size_t prefix = offsetof(ScanResult, elements);
    constexpr uint8_t zeroBssid[6] = {};
    if (capacity < prefix || in.ssid_len > sizeof(in.ssid) ||
        (in.bssid[0] & 1) || memcmp(in.bssid, zeroBssid, sizeof(zeroBssid)) == 0 ||
        in.rssi < -127 || in.rssi > 0)
        return false;
    uint16_t elementsLength;
    if (!scanElementsLength(in, capacity - prefix, elementsLength)) return false;

    // get_bss has no band or negotiated width. WTL v6 scans 2.4 and 5 GHz only.
    mtk_chan primary{};
    primary.band = in.channel <= 14 ? MTK_CHAN_2G : MTK_CHAN_5G;
    primary.bw = MTK_BW_20;
    primary.chan = primary.center = in.channel;
    if (!fillChannel(out.ch, primary))
        return false;

    out.version = 1;
    out.rssi = in.rssi;
    // WifiNet's estimated noise floor. WTL reserves -127 for unavailable RSSI.
    if (in.rssi != -127) {
        out.noise_known = 1;
        out.noise = -95;
        out.snr = out.rssi - out.noise;
    }
    out.beacon_interval = in.beacon_interval;
    out.capability = in.capability;
    if (in.security != MTK_SEC_OPEN) out.capability |= 0x10; // Privacy
    memcpy(out.bssid, in.bssid, sizeof(out.bssid));
    out.ssid_length = in.ssid_len;
    memcpy(out.ssid, in.ssid, in.ssid_len);

    out.age_ms = in.age_ms;
    const uint64_t ageNs = static_cast<uint64_t>(in.age_ms) * 1000000;
    out.timestamp = nowNs > ageNs ? nowNs - ageNs : 0;
    out.elements_length = elementsLength;
    memcpy(out.elements, in.ie, out.elements_length);
    return true;
}

} // namespace QcomMacosWifi
