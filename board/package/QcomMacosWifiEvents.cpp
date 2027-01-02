// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple80211 events for 26C5035r, adapted from UniXNU-sheng (2840883f),
// package/WifiNet.cpp. Copyright (c) 2026, UniXNU contributors.
// See ../UNIXNU-LICENSE.
// BSD payloads follow UniXNU-xiaomipad8pro, package/PianoWifi/WifiApple80211.h.
#include "QcomMacosWifiEvents.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/errno.h>
#include <sys/param.h>

#ifndef QCOM_MACOS_WIFI_EVENTS_TEST
#include <kern/locks.h>
#include <sys/queue.h>
extern "C" {
#include <sys/kern_event_private.h>
}
#endif
#include <net/if.h>

namespace {
constexpr uint32_t kWifiSubclass = 1;
constexpr uint32_t kPowerChanged = 1;
constexpr uint32_t kSsidChanged = 2;
constexpr uint32_t kBssidChanged = 3;
constexpr uint32_t kLinkChanged = 4;
constexpr uint32_t kAssocDone = 9;
constexpr uint32_t kScanDone = 10;
constexpr uint32_t kScanCacheUpdated = 15;
constexpr uint32_t kDriverAvailable = 55;

constexpr uint32_t kBssidChangeLinkDown = 2;
constexpr uint32_t kBssidChangeLinkUpJoin = 3;

constexpr unsigned kAssocOk = 1;
constexpr unsigned kAssocFailed = 2;
constexpr unsigned kAssocTimeout = 9;
constexpr unsigned kAssocBadKey = 21;

struct PowerEvent {
    uint32_t version;
    uint32_t radios;
    uint32_t state[4];
};
static_assert(sizeof(PowerEvent) == 24 && offsetof(PowerEvent, state) == 8);

struct AvailabilityEvent {
    uint32_t version;
    uint32_t flags;
    uint32_t available;
    uint32_t reserved;
    uint32_t reason;
    uint32_t subreason;
    uint8_t unused[0xf8 - 24];
};
static_assert(sizeof(AvailabilityEvent) == 0xf8 && offsetof(AvailabilityEvent, available) == 8);
static_assert(offsetof(AvailabilityEvent, reason) == 0x10 && offsetof(AvailabilityEvent, subreason) == 0x14);

struct BssidEvent {
    uint32_t reserved[6];
    uint32_t reason;
};
static_assert(sizeof(BssidEvent) == 28 && offsetof(BssidEvent, reason) == 0x18);

struct LinkEvent {
    uint8_t down;
    uint8_t reserved[3];
    int32_t rssi;
    // WTL's link callback supplies no SNR, noise or disconnect cause.
    uint8_t unused[24];
};
static_assert(sizeof(LinkEvent) == 32 && offsetof(LinkEvent, rssi) == 4);

// 26C5035r apple80211_join_status. The first AP record starts with its BSSID.
struct AssociationEvent {
    uint8_t attempts[10][52];
    uint32_t returnValue;
    uint32_t ieeeStatus;
    uint32_t reason;
    uint32_t result;
    uint32_t hasResult;
    uint8_t joinAddress[6];
    uint8_t padding[2];
};
static_assert(sizeof(AssociationEvent) == 548 && offsetof(AssociationEvent, attempts) == 0);
static_assert(offsetof(AssociationEvent, result) == 0x214);
static_assert(offsetof(AssociationEvent, hasResult) == 0x218);
static_assert(offsetof(AssociationEvent, joinAddress) == 0x21c);

// 26C5035r BSD sys/mbuf.h, CONFIG_MBUF_MCACHE off: 512 - sizeof(m_hdr_common).
// DRIVER_AVAILABLE fills one ordinary mbuf including the KEV header and name.
constexpr size_t kMlen = 288;
static_assert(KEV_MSG_HEADER_SIZE == 24 && IFNAMSIZ == 16);

struct WifiEvent {
    uint32_t code;
    kev_d_vectors payload{};
};

template <typename Payload>
WifiEvent withPayload(uint32_t code, Payload &payload)
{
    static_assert(KEV_MSG_HEADER_SIZE + IFNAMSIZ + sizeof(Payload) <= kMlen);
    return {code, {sizeof(payload), &payload}};
}

template <size_t N>
int postEvents(const char *name, const WifiEvent (&events)[N])
{
    // KEV broadcasts to matching listeners. The first vector identifies the
    // specific station, even when the hardware scan used a wildcard SSID.
    char interfaceName[IFNAMSIZ] = {};
    if (!name) return EINVAL;
    const size_t length = strnlen(name, sizeof(interfaceName));
    if (length == sizeof(interfaceName)) return ENAMETOOLONG;
    if (length < 3 || name[0] != 'e' || name[1] != 'n' || (name[2] == '0' && length > 3))
        return EINVAL;
    for (size_t i = 2; i < length; ++i) {
        if (name[i] < '0' || name[i] > '9') return EINVAL;
    }
    memcpy(interfaceName, name, length);

    kev_msg message{};
    message.vendor_code = KEV_VENDOR_APPLE;
    message.kev_class = KEV_IEEE80211_CLASS;
    message.kev_subclass = kWifiSubclass;
    message.dv[0] = {sizeof(interfaceName), interfaceName};
    // Each notification describes an already completed transition. A failed
    // SSID or BSSID post must still allow the link notification through.
    int firstError = 0;
    for (const auto &event : events) {
        message.event_code = event.code;
        message.dv[1] = event.payload;
        const int error = kev_post_msg(&message);
        if (!firstError) firstError = error;
    }
    return firstError;
}
} // namespace

int qcom_macos_wifi_power_event(const char *name, bool on)
{
    PowerEvent power{1, 1, {on ? 1u : 0u}};
    return postEvents(name, {withPayload(kPowerChanged, power)});
}

int qcom_macos_wifi_available_event(const char *name, bool available)
{
    AvailabilityEvent event{};
    event.available = available ? 1u : 0u;
    return postEvents(name, {withPayload(kDriverAvailable, event)});
}

int qcom_macos_wifi_cache_event(const char *name)
{
    return postEvents(name, {{kScanCacheUpdated}});
}

int qcom_macos_wifi_scan_event(const char *name)
{
    return postEvents(name, {{kScanDone}});
}

int qcom_macos_wifi_association_event(const char *name, unsigned result, const uint8_t bssid[6], bool modern)
{
    if (result != kAssocOk && result != kAssocFailed && result != kAssocTimeout && result != kAssocBadKey)
        return EINVAL;
    constexpr uint8_t zeroBssid[6] = {};
    const bool hasBssid = bssid && !(bssid[0] & 1) && memcmp(bssid, zeroBssid, sizeof(zeroBssid)) != 0;
    if (result == kAssocOk && !hasBssid) return EINVAL;
    if (!modern) return postEvents(name, {{kAssocDone}});

    // Q8B XNU allows an mbuf cluster for KEV_IEEE80211_CLASS. Only this
    // modern payload exceeds the ordinary mbuf bound enforced by withPayload.
    AssociationEvent event{};
    static_assert(KEV_MSG_HEADER_SIZE + IFNAMSIZ + sizeof(event) <= MCLBYTES);
    event.result = result;
    event.hasResult = 1;
    if (hasBssid) {
        memcpy(event.attempts[0], bssid, sizeof(event.joinAddress));
        memcpy(event.joinAddress, bssid, sizeof(event.joinAddress));
    }
    return postEvents(name, {{kAssocDone, {sizeof(event), &event}}});
}

int qcom_macos_wifi_link_event(const char *name, bool up, int rssi)
{
    LinkEvent link{};
    if (up) {
        if (rssi == -127) return ENOENT;
        if (rssi < -127 || rssi > 0) return EINVAL;
        link.rssi = rssi;
    } else {
        link.down = 1;
    }
    BssidEvent bssid{};
    bssid.reason = up ? kBssidChangeLinkUpJoin : kBssidChangeLinkDown;
    const WifiEvent ssidChanged{kSsidChanged};
    const WifiEvent bssidChanged = withPayload(kBssidChanged, bssid);
    const WifiEvent linkChanged = withPayload(kLinkChanged, link);
    if (up) return postEvents(name, {ssidChanged, bssidChanged, linkChanged});
    return postEvents(name, {linkChanged, ssidChanged, bssidChanged});
}
