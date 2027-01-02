// SPDX-License-Identifier: BSD-2-Clause-Patent
// Request formats adapted from UniXNU-sheng (2840883f), package/WifiNet.cpp,
// WifiScan.h and WifiLink.h. Copyright (c) 2026, UniXNU contributors.
// See ../UNIXNU-LICENSE. The radio, cache and association state all come from WTL v6.
#ifndef QCOM_MACOS_WIFI_TEST
#include "WTLWireless.hpp"
#include "QcomMacosNetworkLog.h"
#include <kern/clock.h>
#include <sys/kauth.h>
#include <sys/proc.h>
#include <sys/systm.h>
#endif
#include "QcomMacosWifi.h"
#include "QcomMacosWifiJoin.h"
#include <sys/errno.h>

namespace QcomMacosWifi {
// The type, count and channel array are the only scan fields we need.
// Read them before entering the gate, skipping the entire identifier area.
template <typename CopyIn>
static int prepareScan(Query &query, uint64_t address, CopyIn read)
{
    const uint32_t typeAt = query.type == Scan ? 0x34 : 0x200;
    const uint32_t countAt = typeAt + 0x10;
    const uint32_t listAt = countAt + sizeof(uint32_t);
    if (query.capacity < typeAt + sizeof(uint32_t) || address > UINT64_MAX - query.capacity)
        return EINVAL;
    uint32_t type;
    if (read(address + typeAt, &type, sizeof(type))) return EFAULT;
    query.cached = type == 3;
    auto &list = query.reply.scan;
    list.count = list.copied = 0;
    if (query.capacity < listAt) return 0;

    if (read(address + countAt, &list.count, sizeof(list.count))) return EFAULT;
    // A missing, truncated or oversized list is unrestricted. Never scan
    // only a prefix and report that the whole request was covered.
    if (!list.count || list.count > ScanReadLimit || list.count > (query.capacity - listAt) / sizeof(Channel))
        return 0;
    if (read(address + listAt, list.entries, list.count * sizeof(Channel))) return EFAULT;
    list.copied = list.count;
    return 0;
}

Cursor &Frontend::reader(const Query &query)
{
    Cursor *slot = query.clientCursor;
    if (!slot) {
        slot = readers;
        for (auto &entry : readers) {
            if (entry.pid == query.pid) {
                slot = &entry;
                break;
            }
            if (entry.lastNs < slot->lastNs) slot = &entry;
        }
    }
    if (slot->pid != query.pid || query.nowNs - slot->lastNs > 5000000000ULL) {
        slot->pid = query.pid;
        slot->index = 0;
    }
    slot->lastNs = query.nowNs;
    return *slot;
}

static int scalar(Query &query, uint32_t value)
{
    query.value = value;
    if (query.capacity) {
        query.reply.words[0] = 1;
        query.reply.words[1] = value;
        query.length = 8;
    }
    return 0;
}

static int raw(Query &query, const void *data, uint32_t size)
{
    if (!query.capacity || size > sizeof(query.reply)) return EINVAL;
    memcpy(query.reply.bytes, data, size);
    query.length = size;
    query.bytes = true;
    return 0;
}

static int channels(Query &query, const mtk_core_ops_v6 &ops, void *device)
{
    mtk_chan available[64];
    uint32_t count = 0;
    if (ops.get_channels2(device, available, 64, &count) || count > 64) return EIO;
    auto &list = query.reply.channels;
    list.version = 1;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &input = available[i];
        auto &channel = list.entries[list.count];
        if (!fillChannel(channel, input)) continue;
        if (!input.flags) channel.flags |= 0x80;
        if (input.flags & MTK_CHAN_F_DFS) channel.flags |= 0x100;
        ++list.count;
    }
    if (!list.count) return ENOENT;
    if (query.capacity < offsetof(ChannelList, entries) + list.count * sizeof(Channel)) return EINVAL;
    query.length = sizeof(list);
    return 0;
}

static int network(Query &query, const mtk_core_ops_v3 &ops, void *device, const mtk_status &status,
                   Cursor &cursor)
{
    const bool current = query.type == CurrentNetwork;
    if (current && !status.link_up) return ENOENT;
    // The radio holds at most MTK_BSS_CACHE entries. Consume one valid
    // result per call. Apple80211 uses EIO as the end-of-list sentinel.
    uint32_t index = current ? 0 : cursor.index;
    while (index < status.bss_count && index < 128) {
        mtk_bss_info entry{};
        if (ops.get_bss(device, index++, &entry)) break;
        if (current && memcmp(entry.bssid, status.bssid, sizeof(entry.bssid))) continue;
        if (!current && entry.age_ms > ScanMaxAgeMs) continue;
        if (!fillScan(query.reply.result, entry, query.nowNs, query.capacity)) continue;
        if (!current) cursor.index = index;
        query.length = sizeof(ScanResult);
        return 0;
    }
    if (!current) cursor.index = 0;
    return current ? ENOENT : EIO;
}

static int rate(Query &query, const mtk_core_ops_v5 &ops, void *device, const mtk_status &status)
{
    const bool up = status.port_open && status.link_up;
    mtk_rate_info info{};
    info.size = sizeof(info);
    if (up && ops.get_rate_info(device, &info)) return EIO;
    if (query.type == Rate) return scalar(query, info.tx_kbps / 1000);
    if (query.type == Mcs) {
        // WTL reports per-stream HT indices. Apple80211 uses the combined
        // HT index, whereas VHT reports a separate spatial-stream count.
        uint32_t index = info.mcs;
        if (info.phy == MTK_PHY_HT && info.nss) index += 8u * (info.nss - 1);
        return scalar(query, index);
    }
    // Auto, 802.11a/b/g/n/ac. The WTL station negotiates up to VHT80.
    auto *words = query.reply.words;
    words[0] = 1;
    words[1] = 0x9f;
    if (up) {
        switch (info.phy) {
        case MTK_PHY_VHT: words[2] = 0x80; break;
        case MTK_PHY_HT: words[2] = 0x10; break;
        case MTK_PHY_LEGACY: words[2] = status.channel > 14 ? 2 : 8; break;
        default: return EOPNOTSUPP;
        }
    }
    query.length = 3 * sizeof(uint32_t);
    return 0;
}

int Frontend::process(Query &query, const mtk_core_ops_v6 &ops, WTLWireless *device, const char country[3])
{
    const auto &core = ops.v5.v4.v3;
    if (query.set) {
        // The driver owns the active radio until shutdown. A power-off
        // request must leave the actual link and the GET19 report coherent.
        if (query.type == Power) return query.powerOn ? 0 : EBUSY;
        if (query.type == InfraEnumerated) return query.capacity == 1 ? 0 : EINVAL;
        if (query.type != Scan && query.type != ScanMultiple) return EOPNOTSUPP;
        if (device->wifiScan(query.cached, &query.reply.scan)) return ENETDOWN;
        reader(query).index = 0;
        return 0;
    }
    mtk_status status{};
    if (core.v2.get_status(device, &status) || status.ssid_len > 32) return EIO;
    auto *words = query.reply.words;
    switch (query.type) {
    case Power:
        words[0] = 1;
        words[1] = 1;
        words[2] = 1; // The gate rejects a stopped or unpowered station.
        query.length = 24;
        return 0;
    case OpMode: return scalar(query, 1); // Infrastructure station.
    case AssociationResult: return scalar(query, associationResult(status));
    case DhcpDeviceTypeAllowed:
    case ConnectionId:
        // Unlike the versioned replies above, these two requests use a
        // single raw word, or req_val when the caller supplies no buffer.
        // The WTL join counter advances on each real association attempt.
        if (query.capacity && query.capacity < sizeof(uint32_t)) return EINVAL;
        if (query.type == ConnectionId && status.link_up && status.port_open)
            query.value = status.joins;
        if (query.capacity) {
            words[0] = query.value;
            query.length = sizeof(uint32_t);
        }
        return 0;
    case State:
        switch (status.state) {
        case MTK_ST_SCANNING: return scalar(query, 1);
        case MTK_ST_JOINING: return scalar(query, 2);
        case MTK_ST_HANDSHAKE: return scalar(query, 3);
        case MTK_ST_CONNECTED: return scalar(query, status.port_open ? 4 : 3);
        default: return scalar(query, 0);
        }
    case AuthType:
        words[0] = 1;
        words[1] = 1;
        words[2] = status.link_up && status.security == MTK_SEC_RSN ? Wpa2Psk : 0;
        query.length = 16;
        return 0;
    case Capabilities: {
        // AES, AES-CCM, WPA2 and an actual scan-complete KEV (bit 46).
        constexpr uint8_t caps[12] = {0x0c, 0x40, 0, 0, 0, 0x40};
        return raw(query, caps, sizeof(caps));
    }
    case Driver: {
        mtk_chip_info chip{};
        chip.size = sizeof(chip);
        if (ops.get_chip_info && ops.get_chip_info(device, &chip) == 0 && chip.chip_id == 0x2725)
            return raw(query, "Q8B AX210", sizeof("Q8B AX210"));
        return raw(query, "Q8B WTLWireless", sizeof("Q8B WTLWireless"));
    }
    case Hardware: {
        mtk_chip_info chip{};
        chip.size = sizeof(chip);
        if (ops.get_chip_info && ops.get_chip_info(device, &chip) == 0 && chip.name[0]) {
            chip.name[sizeof(chip.name) - 1] = 0;
            return raw(query, chip.name, static_cast<uint32_t>(strlen(chip.name) + 1));
        }
        return raw(query, "MT7925", sizeof("MT7925"));
    }
    case Country: return raw(query, country, 3);
    case ChannelsInfo: {
        // macOS 27 requests the optional channel information table before
        // a scan. The core exports channel lists (27/254) but no extra
        // per-channel records. Report an empty v1 table, count at byte 12.
        constexpr uint32_t header[] = {1, 0, 0, 0};
        if (query.capacity < sizeof(header)) return EINVAL;
        return raw(query, header, sizeof(header));
    }
    case HardwareChannels:
    case SupportedChannels:
        return channels(query, ops, device);
    case Result:
    case CurrentNetwork: {
        if (query.capacity < offsetof(ScanResult, elements)) return EINVAL;
        // A current-network lookup never starts a list enumeration and
        // must not evict another client's cursor when all slots are used.
        Cursor unused{};
        Cursor &cursor = query.type == Result ? reader(query) : unused;
        return network(query, core, device, status, cursor);
    }
    case CurrentChannel: {
        mtk_chan channel{};
        Channel current{};
        if (!status.link_up || ops.get_link_chan(device, &channel)) return ENOENT;
        if (!fillChannel(current, channel)) return EIO;
        if (channel.flags & MTK_CHAN_F_DFS) current.flags |= 0x100;
        words[0] = 1;
        memcpy(words + 1, &current, sizeof(current));
        query.length = sizeof(uint32_t) + sizeof(current);
        return 0;
    }
    case Ssid:
        return status.link_up ? raw(query, status.ssid, status.ssid_len) : ENOENT;
    case Bssid:
        return status.link_up ? raw(query, status.bssid, sizeof(status.bssid)) : ENOENT;
    case Rssi:
        if (!status.link_up || status.rssi == -127) return ENOENT;
        words[0] = 1;
        words[1] = 1;
        for (unsigned i = 3; i < 13; ++i) words[i] = static_cast<uint32_t>(status.rssi);
        query.length = 13 * sizeof(uint32_t);
        return 0;
    case Rate:
    case Mcs:
    case Phy:
        return rate(query, ops.v5, device, status);
    default: return EOPNOTSUPP;
    }
}
} // namespace QcomMacosWifi

#ifndef QCOM_MACOS_WIFI_TEST
bool qcom_macos_ax210_active(WTLWireless *device);
const mtk_core_ops_v6 &qcom_macos_ax210_station_ops();
const char *qcom_macos_ax210_country();
int qcom_macos_ax210_wifi_scan(bool cached, QcomMacosWifi::ScanRequest *request);
#endif

// Gate held. Only timestamps are needed to decide whether SET type 3 can
// reuse the cache. An associated BSS can outlive normal cache eviction.
int WTLWireless::wifiScan(bool cached, QcomMacosWifi::ScanRequest *request)
{
#ifndef QCOM_MACOS_WIFI_TEST
    if (qcom_macos_ax210_active(this)) return qcom_macos_ax210_wifi_scan(cached, request);
#endif
    if (fwDead || !timer) return -2;
    QcomMacosWifi::ScanChannels requested{};
    if (request && request->copied) {
        uint8_t domain[48];
        uint32_t n2;
        const uint32_t n = domainChannels(domain, nullptr, &n2);
        requested = QcomMacosWifi::ScanChannels::select(request->entries, request->copied, domain, n, n2);
        request->selected = requested.count;
        if (requested.count == n) requested.count = 0;
    }
    if (cached) {
        for (int i = 0; i < nBss; ++i)
            if (ticks - bss[i].lastSeen <= QcomMacosWifi::ScanMaxAgeMs) return 0;
    }
    userScanPending = true;
    if (scanRunning && !scanCovered.count) return 0;
    if (scanCovered.count && requested.count) {
        uint8_t missing = 0;
        for (unsigned i = 0; i < requested.count; ++i) {
            const uint8_t ch = requested.numbers[i];
            if (!scanCovered.contains(ch)) requested.numbers[missing++] = ch;
        }
        if (!missing) return 0;
        requested.count = missing;
    }
    if (scanWanted) scanNext.merge(requested);
    else scanNext = requested;
    scanWanted = true;
    return 0;
}

namespace {
int prepare(QcomMacosWifi::Query &query, const QcomMacosWifi::Request &request, const void *kernelBuffer)
{
    using namespace QcomMacosWifi;
    // Only a privileged network manager can initiate a scan or obtain
    // network identifiers. Clients use the normal system Wi-Fi framework.
    if ((query.set || query.type == Ssid || query.type == Bssid || query.type == Result ||
         query.type == CurrentNetwork) && !kauth_cred_issuser(kauth_cred_get())) return EPERM;
    if (!query.set) return 0;

    // With a kernel payload, prepareScan's addresses are offsets from zero.
    // Neither payload pointer leaves this thread for the station work loop.
    const uint64_t base = kernelBuffer ? 0 : request.address;
    auto read = [&](uint64_t at, void *out, size_t size) -> int {
        if (!kernelBuffer) return copyin(at, out, size);
        if (at > query.capacity || size > query.capacity - at) return EFAULT;
        memcpy(out, static_cast<const uint8_t *>(kernelBuffer) + at, size);
        return 0;
    };
    if (query.type == InfraEnumerated) {
        // The infrastructure-enumerated notification has a one-byte
        // payload on this build. It does not change RF power or join state.
        uint8_t value;
        if (query.capacity != sizeof value) return EINVAL;
        return read(base, &value, sizeof value) ? EFAULT : 0;
    }
    if (query.type == Power) {
        uint32_t fields[3];
        if (query.capacity < sizeof(fields)) return EINVAL;
        if (read(base, fields, sizeof(fields))) return EFAULT;
        if (fields[0] != 1 || fields[1] != 1 || fields[2] > 1) return EINVAL;
        query.powerOn = fields[2] != 0;
        return 0;
    }
    if (query.type != Scan && query.type != ScanMultiple) return EOPNOTSUPP;
    return prepareScan(query, base, read);
}

int finish(const QcomMacosWifi::Query &query, QcomMacosWifi::Request &request, void *kernelBuffer)
{
    if (!query.length) {
        if (kernelBuffer && query.bytes) request.length = 0;
        else if (!query.set) request.value = static_cast<int32_t>(query.value);
        return 0;
    }
    if (!query.capacity || query.length > sizeof(query.reply)) return EINVAL;
    const uint32_t size = query.capacity < query.length ? query.capacity : query.length;
    if (kernelBuffer) {
        // The user client forwards exactly this many initialized bytes.
        memcpy(kernelBuffer, &query.reply, size);
        request.length = size;
        return 0;
    }
    const int rc = copyout(&query.reply, request.address, size);
    if (!rc && query.bytes) request.length = query.length;
    return rc;
}
} // namespace

#ifndef QCOM_MACOS_WIFI_TEST
static QcomMacosWifi::Frontend frontend;

IOReturn WTLWireless::wifiOnGate(OSObject *owner, void *context, void *, void *, void *)
{
    auto *self = static_cast<WTLWireless *>(owner);
    if (qcom_macos_ax210_active(self)) {
        if (self->radioStopping || self->quiesced || !self->timer ||
            !self->chipConfirmed || !self->ifEnabled) return kIOReturnNotReady;
        auto &query = *static_cast<QcomMacosWifi::Query *>(context);
        absolutetime_to_nanoseconds(mach_continuous_time(), &query.nowNs);
        query.error = frontend.process(query, qcom_macos_ax210_station_ops(), self, qcom_macos_ax210_country());
        return kIOReturnSuccess;
    }
    if (self->radioStopping || self->quiesced || self->fwDead || !self->timer ||
        !self->chipConfirmed || !self->ifEnabled || !self->powerOn) return kIOReturnNotReady;
    auto &query = *static_cast<QcomMacosWifi::Query *>(context);
    absolutetime_to_nanoseconds(mach_continuous_time(), &query.nowNs);
    query.error = frontend.process(query, kOpsV6, self, self->country);
    return kIOReturnSuccess;
}
#endif

int qcom_macos_wifi_ioctl(WTLWireless *device, unsigned long command, void *data, void *kernelBuffer,
                   QcomMacosWifi::Cursor *clientCursor)
{
    using namespace QcomMacosWifi;
    if (!data || (command != Set && command != Get)) return EINVAL;
    auto &request = *static_cast<Request *>(data);
    request.reserved = 0;
    if (!kernelBuffer && request.length && !request.address) return EFAULT;
    auto *query = IONewZero(Query, 1);
    if (!query) return ENOMEM;
    query->type = request.type;
    query->pid = proc_selfpid();
    query->clientCursor = clientCursor;
    query->capacity = request.length;
    query->set = command == Set;
    int rc = prepare(*query, request, kernelBuffer);
    if (!rc) {
        const IOReturn result = device->getWorkLoop()->runAction(WTLWireless::wifiOnGate, device, query);
        rc = result ? ENETDOWN : query->error;
    }
    if (!rc) rc = finish(*query, request, kernelBuffer);
    if (query->set && (query->type == Power || query->type == Scan || query->type == ScanMultiple)) {
        static unsigned actions;
        if (__atomic_fetch_add(&actions, 1u, __ATOMIC_RELAXED) < 64)
            qcom_macos_network_log("[q8b-wlan] set=%d on=%u cached=%u rc=%d pid=%d\n", query->type,
                            unsigned(query->powerOn), unsigned(query->cached), rc, query->pid);
    }
    if (!rc && query->set && (query->type == Scan || query->type == ScanMultiple)) {
        static unsigned scanLogs;
        const auto &scan = query->reply.scan;
        if (__atomic_fetch_add(&scanLogs, 1u, __ATOMIC_RELAXED) < 64)
            qcom_macos_network_log("[q8b-wlan] scan-request=%d count=%u copied=%u selected=%u\n",
                            query->type, scan.count, scan.copied, scan.selected);
    }
    // Bound discovery diagnostics, and never include request payloads.
    // Keep the first result for each direction and opcode visible even if
    // the daemon polls power and capabilities hundreds of times beforehand.
    static uint32_t reported[2][24];
    static unsigned logs;
    const unsigned type = static_cast<unsigned>(query->type);
    // Power and result GETs have a separate, manager-scoped trace in
    // QcomMacosRadio. wifip2pd may issue either ioctl before airportd starts.
    const bool managerGet = command == Get && (type == Power || type == Result);
    if (!managerGet && type < 768) {
        auto &word = reported[query->set][type / 32];
        const uint32_t bit = 1u << (type % 32);
        if (!(__atomic_fetch_or(&word, bit, __ATOMIC_RELAXED) & bit) &&
            __atomic_fetch_add(&logs, 1u, __ATOMIC_RELAXED) < 192)
            qcom_macos_network_log("[q8b-wlan] get=%u type=%d len=%u rc=%d pid=%d\n",
                            command == Get, query->type, query->capacity, rc, query->pid);
    }
    IODelete(query, Query, 1);
    return rc;
}
