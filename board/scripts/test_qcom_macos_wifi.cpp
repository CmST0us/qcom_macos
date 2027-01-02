// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the Apple80211 frontend with a synthetic WTL v6 station on the host.
#define QCOM_MACOS_WIFI_TEST
#include "../package/QcomMacosWifi.h"
#include "../../third_party/UniXNU-sheng/package/WifiScan.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <initializer_list>
#include <sys/errno.h>

using namespace QcomMacosWifi;
using Station = WTLWireless;

static_assert(Get == 0xc02869c9UL && Set == 0x802869c8UL);
static_assert(offsetof(Request, type) == 16 && offsetof(Request, value) == 20 &&
              offsetof(Request, length) == 24 && offsetof(Request, reserved) == 28);
static_assert(Scan == 10 && Result == 11 && ScanMultiple == 86 && CurrentNetwork == 103);
constexpr uint32_t prefix = offsetof(ScanResult, elements);

void expectWords(const Query &query, std::initializer_list<uint32_t> words) {
    assert(!query.bytes && query.length == words.size() * sizeof(uint32_t));
    assert(memcmp(query.reply.words, words.begin(), query.length) == 0);
}

void expectBytes(const Query &query, const void *expected, size_t length) {
    assert(query.bytes && query.length == length);
    assert(memcmp(query.reply.bytes, expected, length) == 0);
}

mtk_bss_info accessPoint(uint8_t id, uint8_t channel) {
    mtk_bss_info entry{};
    entry.bssid[0] = 0x02;
    entry.bssid[5] = id;
    entry.channel = channel;
    entry.rssi = -40 - id;
    // Identical binary SSIDs force CurrentNetwork to match the BSSID.
    const uint8_t ies[] = {0, 3, 'Q', 0, 'B', 3, 1, channel};
    entry.ssid_len = 3;
    memcpy(entry.ssid, ies + 2, entry.ssid_len);
    entry.ie_len = sizeof(ies);
    memcpy(entry.ie, ies, sizeof(ies));
    return entry;
}

class WTLWireless {
public:
    Frontend frontend{};
    mtk_core_ops_v6 ops{};
    mtk_status status{};
    mtk_bss_info cache[128] = {accessPoint(1, 6), accessPoint(2, 36)};
    mtk_chan channels[64]{};
    uint32_t channelCount = 0;
    mtk_chan link{};
    mtk_rate_info rate{};
    char country[3] = "JP";
    int32_t pid = 101;
    uint64_t nowNs = 90'000'000'000ULL;
    bool timer = true, fwDead = false;
    bool scanRunning = false, scanWanted = false, userScanPending = false;
    bool scanEverDone = false, scanDone = false, wantActive = false, cmKick = false;
    ScanChannels scanCovered{}, scanNext{};
    uint8_t scanSeq = 0, joinState = 0;
    uint32_t scans = 0, scanFails = 0, bssGen = 0, cmLastScanAt = 0;
    uint32_t scanStartedAt = 0, scanDoneAt = 0, scanFinishedAt = 0;
    uint32_t firstScanDoneAt = 0, userScanDoneAt = 0;
    uint32_t ticks = 100'000;
    struct { uint32_t lastSeen; } bss[128]{};
    int nBss = 0;
    unsigned bssReads = 0;
    unsigned rateReads = 0;

    int wifiScan(bool cached, ScanRequest *request);
    WTLWireless *getWorkLoop() { return this; }
    static int wifiOnGate(Station *s, Query *query) {
        query->nowNs = s->nowNs;
        query->error = s->frontend.process(*query, s->ops, s, s->country);
        return 0;
    }
    int runAction(decltype(&wifiOnGate) action, Station *owner, Query *query) {
        assert(owner == this);
        return action(owner, query);
    }
    uint32_t domainChannels(uint8_t *, uint32_t *, uint32_t *);
    int scanStart();
    void scanService();
    uint8_t bandIdx() const { return 0xff; }
    void setNum(const char *, uint32_t) {}
    void publishScan() {}
    unsigned completions = 0;
    struct { void *ctx; } fe{this};
    void (*feScanDone)(void *, int, uint32_t) = [](void *ctx, int status, uint32_t) {
        if (!status) ++static_cast<Station *>(ctx)->completions;
    };
    int scanError = 0;
    uint8_t scanTlv[136]{};
    int uniCmd(uint8_t cid, const void *data, uint32_t size, bool, uint8_t *, uint32_t, uint32_t *) {
        constexpr unsigned offset = 4 + 20 + 368 + 16;
        assert(cid == 0x16 && size == offset + sizeof(scanTlv) + 12);
        memcpy(scanTlv, static_cast<const uint8_t *>(data) + offset, sizeof(scanTlv));
        assert(scanTlv[0] == 12 && scanTlv[2] == sizeof(scanTlv) && scanTlv[4] == 4);
        assert(scanTlv[5] > 0 && scanTlv[5] <= 64);
        for (unsigned i = 8 + 2 * scanTlv[5]; i < sizeof(scanTlv); ++i) assert(!scanTlv[i]);
        return scanError;
    }
    void finishScan() {
        assert(scanRunning);
        scanDone = true;
        scanService();
        assert(scanRunning);
        ticks += 500;
        scanService();
        assert(!scanRunning);
    }

    WTLWireless() {
        status.version = MTK_USER_API_VERSION;
        status.bss_count = 2;
        auto &core = ops.v5.v4.v3;
        core.v2.v1.version = MTK_CORE_API_V6;
        core.v2.v1.size = sizeof(ops);
        core.v2.get_status = [](void *ctx, mtk_status *out) {
            *out = static_cast<Station *>(ctx)->status;
            return 0;
        };
        core.get_bss = [](void *ctx, uint32_t index, mtk_bss_info *out) {
            auto &s = *static_cast<Station *>(ctx);
            assert(index < s.status.bss_count && index < 128);
            ++s.bssReads;
            *out = s.cache[index];
            return 0;
        };
        ops.get_channels2 = [](void *ctx, mtk_chan *out, uint32_t max, uint32_t *count) {
            auto &s = *static_cast<Station *>(ctx);
            assert(max == 64);
            *count = s.channelCount;
            if (*count <= max) memcpy(out, s.channels, *count * sizeof(*out));
            return 0;
        };
        ops.get_link_chan = [](void *ctx, mtk_chan *out) {
            auto &s = *static_cast<Station *>(ctx);
            assert(s.status.link_up);
            *out = s.link;
            return 0;
        };
        ops.v5.get_rate_info = [](void *ctx, mtk_rate_info *out) {
            auto &s = *static_cast<Station *>(ctx);
            assert(out->size == sizeof(*out));
            ++s.rateReads;
            *out = s.rate;
            return 0;
        };
    }

    void associate(unsigned index) {
        const auto &ap = cache[index];
        status.link_up = 1;
        status.channel = ap.channel;
        status.rssi = ap.rssi;
        memcpy(status.bssid, ap.bssid, sizeof(ap.bssid));
        memcpy(status.ssid, ap.ssid, ap.ssid_len);
        status.ssid_len = ap.ssid_len;
    }

    void process(Query &query, int expected) {
        query.pid = pid;
        query.nowNs = nowNs;
        const int rc = frontend.process(query, ops, this, country);
        if (rc != expected)
            std::fprintf(stderr, "%s type=%d pid=%d capacity=%u returned %d, expected %d\n",
                         query.set ? "SET" : "GET", query.type, pid, query.capacity, rc, expected);
        assert(rc == expected);
        if (rc || query.set) assert(!query.length && !query.bytes && !query.value);
    }

    Query get(int type, int expected = 0, uint32_t capacity = sizeof(Reply)) {
        Query query{};
        query.type = type;
        query.capacity = capacity;
        process(query, expected);
        return query;
    }

    void set(int type, bool cached, int expected = 0) {
        Query query{};
        query.type = type;
        query.set = true;
        query.cached = cached;
        query.capacity = type == ScanMultiple ? 0x14e8 : 0x38;
        nBss = static_cast<int>(status.bss_count);
        for (int i = 0; i < nBss; ++i) bss[i].lastSeen = ticks - cache[i].age_ms;
        process(query, expected);
    }

    void expectScalar(int type, uint32_t value) {
        const auto scalar = get(type, 0, 0);
        assert(!scalar.length && !scalar.bytes && scalar.value == value);
        expectWords(get(type), {1, value});
    }

    void expectBss(unsigned index, int type = Result) {
        expectBss(index, type, sizeof(ScanResult), cache[index].ie_len);
    }

    void expectBss(unsigned index, int type, uint32_t capacity, uint16_t elementsLength) {
        const auto query = get(type, 0, capacity);
        const auto &result = query.reply.result;
        const auto &entry = cache[index];
        assert(!query.bytes && query.length == sizeof(ScanResult) && result.version == 1);
        if (memcmp(result.bssid, entry.bssid, sizeof(entry.bssid))) {
            std::fprintf(stderr, "GET type=%d pid=%d expected synthetic AP %u, got %u\n",
                         type, pid, entry.bssid[5], result.bssid[5]);
            std::exit(1);
        }
        assert(result.ssid_length == entry.ssid_len && !memcmp(result.ssid, entry.ssid, entry.ssid_len));
        assert(result.ch.channel == entry.channel && result.rssi == entry.rssi);
        assert(result.age_ms == entry.age_ms && result.timestamp == nowNs - entry.age_ms * 1'000'000ULL);
        assert(result.elements_length == elementsLength && elementsLength <= capacity - prefix);
        assert(!memcmp(result.elements, entry.ie, result.elements_length));
    }
};

// Exercise the ioctl entry point with one simulated BSD address. Kernel
// requests must work even if that address is absent or would overflow.
namespace {
using IOReturn = int;
bool privileged = true;
bool kauth_cred_get() { return privileged; }
bool kauth_cred_issuser(bool cred) { return cred; }
int proc_selfpid() { return 101; }
void qcom_macos_network_log(const char *, ...) {}
constexpr uint64_t userAddress = 0x1000;
uint32_t userWords[] = {1, 1, 1};
int copyin(uint64_t address, void *out, size_t size) {
    if (address != userAddress || size > sizeof(userWords)) return EFAULT;
    memcpy(out, userWords, size);
    return 0;
}
int copyout(const void *in, uint64_t address, size_t size) {
    if (address != userAddress || size > sizeof(userWords)) return EFAULT;
    memcpy(userWords, in, size);
    return 0;
}
} // namespace
#define IONewZero(type, count) new type[count]{}
#define IODelete(ptr, type, count) delete[] ptr
#include "../package/QcomMacosWifi.cpp"
#undef IODelete
#undef IONewZero
#define MTKWLAN_HPP // Use the patched WTL domain and scan machine with the host station.
#include "MtkScan.cpp"

namespace {
void testIoctlBuffers() {
    Station s;
    Request req{};
    req.type = Power;
    req.length = sizeof(userWords);
    req.reserved = 1;
    assert(qcom_macos_wifi_ioctl(&s, Set, &req) == EFAULT && !req.reserved);
    req.address = userAddress;
    req.reserved = 1;
    assert(!qcom_macos_wifi_ioctl(&s, Set, &req) && !req.reserved);
    req.type = Country;
    req.length = 2;
    req.reserved = 1;
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req) && !req.reserved);
    assert(req.length == 3 && !memcmp(userWords, s.country, 2));

    uint8_t reply[4] = {0, 0, 0xff, 0xff};
    req.address = UINT64_MAX;
    req.length = 2;
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, reply));
    assert(req.length == 2 && !memcmp(reply, s.country, 2) && reply[2] == 0xff);
    req.length = sizeof(reply);
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, reply));
    assert(req.length == 3 && !memcmp(reply, s.country, 3) && reply[3] == 0xff);
    req.type = OpMode;
    req.length = 0;
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, reply) && !req.length && req.value == 1);
    assert(!memcmp(reply, s.country, 3) && reply[3] == 0xff);
    s.status.link_up = 1;
    req.type = Ssid;
    req.length = sizeof(reply);
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, reply) && !req.length); // Empty raw reply.
    assert(!memcmp(reply, s.country, 3) && reply[3] == 0xff);
}

void testKernelScan() {
    Station s;
    s.set(Scan, true); // Populate the station timestamps for both cached rows.
    s.expectBss(0);
    Request req{};
    uint8_t caps[16]{};
    req.type = Capabilities;
    req.length = sizeof(caps);
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, caps));
    assert(req.length == SHENG_WIFI_CAPS_BYTES && (caps[5] & 0x40)); // Scan-done event.
    req.type = Scan;
    req.address = UINT64_MAX;
    uint32_t scan[0x38 / 4]{};
    scan[0x34 / 4] = SHENG_WIFI_SCAN_TYPE_CACHED;
    req.length = sizeof(scan) - 1;
    assert(qcom_macos_wifi_ioctl(&s, Set, &req, scan) == EINVAL);
    req.length = sizeof(scan);
    privileged = false;
    assert(qcom_macos_wifi_ioctl(&s, Set, &req, scan) == EPERM);
    privileged = true;
    assert(!qcom_macos_wifi_ioctl(&s, Set, &req, scan));
    assert(!s.scanWanted && !s.userScanPending && req.address == UINT64_MAX);

    struct { ScanResult result; uint64_t guard; } out{{}, UINT64_MAX};
    req.type = Result;
    req.address = 0;
    req.length = sizeof(out);
    privileged = false;
    assert(qcom_macos_wifi_ioctl(&s, Get, &req, &out) == EPERM && !out.result.version);
    privileged = true;
    for (unsigned i = 0; i < s.status.bss_count; ++i) {
        req.length = sizeof(out);
        assert(!qcom_macos_wifi_ioctl(&s, Get, &req, &out));
        assert(req.length == sizeof(ScanResult) && out.guard == UINT64_MAX);
        assert(out.result.version == 1 && out.result.ch.channel == s.cache[i].channel);
    }
    req.length = sizeof(out);
    assert(qcom_macos_wifi_ioctl(&s, Get, &req, &out) == EIO);
    assert(req.length == sizeof(out) && out.result.ch.channel == s.cache[1].channel);
    assert(!qcom_macos_wifi_ioctl(&s, Get, &req, &out) && out.result.ch.channel == s.cache[0].channel);
}

void testClientCursors() {
    Station station;
    Cursor first{}, second{};
    auto readRow = [&](Cursor &reader, unsigned expected) {
        Request req{};
        ScanResult row{};
        req.type = Result;
        req.length = sizeof row;
        const int rc = qcom_macos_wifi_ioctl(&station, Get, &req, &row, &reader);
        if (expected == station.status.bss_count) {
            assert(rc == EIO && !reader.index);
        } else {
            assert(!rc && row.ch.channel == station.cache[expected].channel);
        }
    };
    // Two IOKit connections in one process can enumerate independently.
    // Simulate the first descriptor failing to receive a prepared row.
    Cursor uncommitted = first;
    readRow(uncommitted, 0);
    readRow(first, 0);
    readRow(second, 0);
    station.expectBss(0);
    uint32_t scan[0x38 / 4]{};
    Request req{};
    req.type = Scan;
    req.length = sizeof scan;
    assert(!qcom_macos_wifi_ioctl(&station, Set, &req, scan, &second));
    readRow(first, 1);
    readRow(second, 0);
    station.expectBss(1);
    readRow(first, 2);
    readRow(first, 0);
    readRow(second, 1);
}

void testAssociationResult() {
    static_assert(AssociationResult == 21);
    Station s;
    const struct {
        uint32_t result;
        uint8_t link, port, security;
        uint32_t expected;
    } cases[] = {
        {MTK_JOIN_PENDING, 0, 0, MTK_SEC_RSN, 0},
        {MTK_JOIN_OK, 0, 1, MTK_SEC_RSN, 2},
        {MTK_JOIN_OK, 1, 0, MTK_SEC_RSN, 2},
        {MTK_JOIN_OK, 1, 1, MTK_SEC_OPEN, 2},
        {MTK_JOIN_OK, 1, 1, MTK_SEC_RSN, 1},
        {MTK_JOIN_ASSOC_REJECT, 0, 0, MTK_SEC_RSN, 2},
        {MTK_JOIN_HANDSHAKE_TIMEOUT, 0, 0, MTK_SEC_RSN, 9},
        {MTK_JOIN_WRONG_KEY, 0, 0, MTK_SEC_RSN, 21},
    };
    for (const auto &c : cases) {
        s.status.last_result = c.result;
        s.status.link_up = c.link;
        s.status.port_open = c.port;
        s.status.security = c.security;
        s.expectScalar(AssociationResult, c.expected);
        expectWords(s.get(AssociationResult, 0, 8), {1, c.expected});
    }
}

void testPropertiesAndState() {
    Station s;
    Query enumeration{};
    enumeration.type = InfraEnumerated;
    enumeration.set = true;
    s.process(enumeration, EINVAL);
    enumeration.capacity = 1;
    s.process(enumeration, 0);
    enumeration.capacity = 2;
    s.process(enumeration, EINVAL);
    expectWords(s.get(Power), {1, 1, 1, 0, 0, 0});
    Query power{};
    power.type = Power;
    power.set = true;
    power.capacity = 3 * sizeof(uint32_t);
    power.powerOn = true;
    s.process(power, 0);
    s.process(power, 0);
    power.powerOn = false;
    s.process(power, EBUSY);
    assert(!s.scanWanted);
    expectWords(s.get(Power), {1, 1, 1, 0, 0, 0});

    s.expectScalar(OpMode, 1);
    s.status.joins = 7;
    s.status.link_up = 1;
    expectWords(s.get(ConnectionId), {0});
    s.status.port_open = 1;
    expectWords(s.get(ConnectionId, 0, 4), {7});
    assert(s.get(ConnectionId, 0, 0).value == 7);
    expectWords(s.get(DhcpDeviceTypeAllowed, 0, 4), {0});
    assert(s.get(DhcpDeviceTypeAllowed, 0, 0).value == 0);
    s.status.link_up = 0;
    expectWords(s.get(ConnectionId), {0});
    s.status.port_open = 0;
    s.get(ConnectionId, EINVAL, 3);
    // AES, AES-CCM, WPA2 and the scan-complete KEV (bit 46).
    const uint8_t caps[12] = {0x0c, 0x40, 0, 0, 0, 0x40};
    expectBytes(s.get(Capabilities), caps, sizeof(caps));
    expectBytes(s.get(Driver), "Q8B WTLWireless", sizeof("Q8B WTLWireless"));
    expectBytes(s.get(Hardware), "MT7925", sizeof("MT7925"));
    s.ops.get_chip_info = [](void *, mtk_chip_info *out) {
        mtk_chip_info info{};
        info.size = sizeof(info);
        info.chip_id = 0x2725;
        info.pci_device = 0x2725;
        memcpy(info.name, "AX210", sizeof("AX210"));
        memcpy(out, &info, out->size < sizeof(info) ? out->size : sizeof(info));
        return 0;
    };
    expectBytes(s.get(Driver), "Q8B AX210", sizeof("Q8B AX210"));
    expectBytes(s.get(Hardware), "AX210", sizeof("AX210"));
    s.ops.get_chip_info = nullptr;
    expectBytes(s.get(Country), "JP", 3);
    memcpy(s.country, "00", 3);
    expectBytes(s.get(Country), "00", 3);

    const struct {
        uint8_t state, link, port;
        uint32_t expected;
    } cases[] = {
        {MTK_ST_IDLE, 0, 0, 0}, {MTK_ST_WAITING, 0, 0, 0}, {MTK_ST_SCANNING, 0, 0, 1},
        {MTK_ST_JOINING, 0, 0, 2}, {MTK_ST_HANDSHAKE, 1, 0, 3},
        {MTK_ST_CONNECTED, 1, 0, 3}, {MTK_ST_CONNECTED, 1, 1, 4},
    };
    for (const auto &c : cases) {
        s.status.state = c.state;
        s.status.link_up = c.link;
        s.status.port_open = c.port;
        s.expectScalar(State, c.expected);
    }

    s.associate(1);
    const auto &ap = s.cache[1];
    expectBytes(s.get(Ssid), ap.ssid, ap.ssid_len);
    expectBytes(s.get(Bssid), ap.bssid, sizeof(ap.bssid));
    expectWords(s.get(AuthType), {1, 1, 0, 0});
    s.status.security = MTK_SEC_RSN;
    expectWords(s.get(AuthType), {1, 1, 8, 0});
    s.status.link_up = s.status.port_open = 0;
    s.status.state = MTK_ST_WAITING;
    s.expectScalar(State, 0);
    expectWords(s.get(AuthType), {1, 1, 0, 0});
    for (int type : {Ssid, Bssid, CurrentChannel, CurrentNetwork, Rssi}) s.get(type, ENOENT);
    assert(!s.bssReads);
}

void testChannels() {
    Station s;
    const uint32_t emptyInfo[] = {1, 0, 0, 0};
    s.get(ChannelsInfo, EINVAL, sizeof(emptyInfo) - 1);
    expectBytes(s.get(ChannelsInfo, 0, sizeof(emptyInfo)), emptyInfo, sizeof(emptyInfo));
    expectBytes(s.get(207, 0, 10016), emptyInfo, sizeof(emptyInfo));
    s.set(ChannelsInfo, false, EOPNOTSUPP);
    s.channels[0] = {MTK_CHAN_2G, MTK_BW_20, 6, 6, 0};
    s.channels[1] = {MTK_CHAN_6G, MTK_BW_20, 1, 1, 0};
    s.channels[2] = {MTK_CHAN_5G, MTK_BW_20, 36, 36, MTK_CHAN_F_PASSIVE};
    s.channels[3] = {MTK_CHAN_5G, MTK_BW_20, 52, 52, MTK_CHAN_F_PASSIVE | MTK_CHAN_F_DFS};
    s.channelCount = 4;
    const ChannelList expected = {1, 3, {{1, 6, 0x8a}, {1, 36, 0x12}, {1, 52, 0x112}}, 0};
    for (int type : {SupportedChannels, HardwareChannels}) {
        const auto query = s.get(type);
        assert(!query.bytes && query.length == sizeof(expected));
        assert(!memcmp(&query.reply.channels, &expected, sizeof(expected)));
        constexpr auto required = offsetof(ChannelList, entries) + 3 * sizeof(Channel);
        s.get(type, EINVAL, required - 1);
        assert(s.get(type, 0, required).reply.channels.count == 3);
    }
    s.channels[0] = s.channels[1];
    s.channelCount = 1;
    s.get(SupportedChannels, ENOENT);
    s.channelCount = 65;
    s.get(HardwareChannels, EIO);
    s.ops.get_channels2 = [](void *, mtk_chan *, uint32_t, uint32_t *) { return -1; };
    s.get(SupportedChannels, EIO);

    s.status.link_up = 1;
    s.link = {MTK_CHAN_5G, MTK_BW_80, 100, 106, MTK_CHAN_F_DFS};
    expectWords(s.get(CurrentChannel), {1, 1, 100, 0x510});
    s.link = {MTK_CHAN_2G, MTK_BW_20, 11, 11, 0};
    expectWords(s.get(CurrentChannel), {1, 1, 11, 0xa});
    s.link.chan = 0;
    s.get(CurrentChannel, EIO);
    s.ops.get_link_chan = [](void *, mtk_chan *) { return -2; };
    s.get(CurrentChannel, ENOENT);
}

void testScanResults() {
    Station s;
    s.cache[0].age_ms = 60'000;
    s.cache[1].age_ms = 60'001;
    s.cache[2] = accessPoint(3, 44);
    s.cache[2].ssid_len = 33;
    s.cache[3] = accessPoint(4, 149);
    s.status.bss_count = 4;
    s.expectBss(0);
    s.pid = 102;
    s.expectBss(0, Result, prefix, 0);
    s.pid = 101;
    s.get(Result, EINVAL, prefix - 1);
    s.get(Result, EINVAL, 0);
    assert(s.bssReads == 2);

    // The associated BSSID can be older than the scan cutoff.
    s.associate(1);
    s.get(CurrentNetwork, EINVAL, prefix - 1);
    s.expectBss(1, CurrentNetwork);
    s.status.bssid[5] = 99;
    s.get(CurrentNetwork, ENOENT);
    s.expectBss(3, Result, prefix + 2, 0);
    // A current-network lookup starts at zero and preserves end-of-list.
    s.associate(0);
    s.expectBss(0, CurrentNetwork, prefix + 7, 5);
    s.expectBss(0, CurrentNetwork);
    s.get(Result, EIO);
    s.expectBss(0);
    s.pid = 102;
    s.expectBss(3);
    s.get(Result, EIO);
    s.status.bss_count = 0;
    s.get(Result, EIO);
}

void testScanSecurity() {
    Station s;
    auto &ap = s.cache[0];
    const uint8_t rsn[] = {48, 2, 1, 0};
    memcpy(ap.ie + ap.ie_len, rsn, sizeof(rsn));
    ap.ie_len += sizeof(rsn);
    ap.security = MTK_SEC_RSN;
    ap.capability = 0x10;
    s.associate(0);
    const uint32_t shortRead = prefix + ap.ie_len - 1;
    s.get(CurrentNetwork, ENOENT, shortRead);
    s.expectBss(1, Result, shortRead, s.cache[1].ie_len);
    s.get(Result, EIO);
    s.expectBss(0, CurrentNetwork);
    s.expectBss(0);

    // The same cut in the cache can leave WTL with just the Privacy bit.
    --ap.ie_len;
    ap.security = MTK_SEC_WEP;
    s.pid = 102;
    s.get(CurrentNetwork, ENOENT);
    s.expectBss(1);
    s.get(Result, EIO);
}

void testCursorLifetime() {
    Station s;
    s.expectBss(0);
    s.nowNs += 5'000'000'000ULL;
    s.expectBss(1);
    s.nowNs += 5'000'000'001ULL;
    s.expectBss(0);

    // Fill all eight slots. Lookups and rejected reads by another client
    // must leave the oldest scan reader at its second record.
    for (s.pid = 102; s.pid <= 108; ++s.pid) {
        ++s.nowNs;
        s.expectBss(0);
    }
    s.pid = 109;
    ++s.nowNs;
    s.associate(1);
    s.expectBss(1, CurrentNetwork);
    s.get(Result, EINVAL, prefix - 1);
    s.pid = 101;
    ++s.nowNs;
    s.expectBss(1);

    // A real ninth scan reader evicts PID 102 after PID 101 was refreshed.
    s.pid = 109;
    ++s.nowNs;
    s.expectBss(0);
    s.pid = 101;
    s.get(Result, EIO);
    s.pid = 102;
    s.expectBss(0);
}

void testScanRequests() {
    for (int type : {Scan, ScanMultiple}) {
        Station s;
        s.expectBss(0);
        s.fwDead = true;
        s.set(type, false, ENETDOWN);
        assert(!s.scanWanted && !s.userScanPending);
        s.expectBss(1);
        s.fwDead = false;
        s.cache[0].age_ms = 60'001;
        s.cache[1].age_ms = 60'000;
        s.set(type, true);
        assert(!s.scanWanted && !s.userScanPending && s.bssReads == 2);
        s.cache[0].age_ms = 0;
        s.expectBss(0);
        s.pid = 102;
        s.expectBss(0);
        s.pid = 101;
        s.set(type, false);
        assert(s.scanWanted && s.userScanPending && !s.scanNext.count);
        s.expectBss(0);
        s.pid = 102;
        s.expectBss(1);

        for (unsigned count : {0, 2}) {
            Station stale;
            stale.status.bss_count = count;
            stale.ticks = 12; // wrapped uptime
            stale.cache[0].age_ms = 60'001;
            stale.cache[1].age_ms = 75'000;
            stale.set(type, true);
            assert(stale.scanWanted && stale.userScanPending && !stale.bssReads);
            stale.scanService();
            assert(stale.scanRunning && stale.scanTlv[5] == 38 && !stale.completions);
        }
    }
}

void testScanInput() {
    for (int type : {Scan, ScanMultiple}) {
        constexpr uint64_t base = 0x1000;
        const uint32_t typeAt = type == Scan ? 0x34 : SHENG_WIFI_SCAN_TYPE;
        const uint32_t countAt = type == Scan ? SHENG_WIFI_SCAN_ONE_CHANNEL_COUNT : SHENG_WIFI_SCAN_MULTIPLE_CHANNEL_COUNT;
        const uint32_t listAt = type == Scan ? SHENG_WIFI_SCAN_ONE_CHANNELS : SHENG_WIFI_SCAN_MULTIPLE_CHANNELS;
        uint32_t count = ScanReadLimit, mode = SHENG_WIFI_SCAN_TYPE_CACHED;
        Channel entries[ScanReadLimit]{{1, 36, 0x12}, {1, 36, 0x12}, {1, 6, 0x2000}};
        entries[ScanReadLimit - 1] = {1, 6, 0x8a};
        Query query{};
        query.type = type;
        query.set = true;
        uint32_t fault = 0;
        auto read = [&](uint64_t address, void *out, size_t size) {
            const auto offset = address - base;
            assert(offset + size <= query.capacity);
            if (offset == fault) return EFAULT;
            if (offset == typeAt && size == 4) memcpy(out, &mode, size);
            else if (offset == countAt && size == 4) memcpy(out, &count, size);
            else {
                assert(offset == listAt && size == count * sizeof(Channel) && size <= sizeof(entries));
                memcpy(out, entries, size);
            }
            return 0;
        };
        query.capacity = typeAt + 3;
        assert(prepareScan(query, base, read) == EINVAL);
        query.capacity = typeAt + 4;
        assert(prepareScan(query, UINT64_MAX - typeAt, read) == EINVAL);
        assert(!prepareScan(query, base, read) && query.cached && !query.reply.scan.copied);
        query.capacity = listAt + sizeof(entries) - 1;
        assert(!prepareScan(query, base, read) && !query.reply.scan.copied);
        ++query.capacity;
        for (uint32_t at : {typeAt, countAt, listAt}) {
            fault = at;
            assert(prepareScan(query, base, read) == EFAULT);
        }
        fault = 0;
        for (uint32_t bad : {0u, ScanReadLimit + 1, UINT32_MAX}) {
            count = bad;
            assert(!prepareScan(query, base, read) && query.reply.scan.count == bad && !query.reply.scan.copied);
        }
        count = ScanReadLimit;
        assert(!prepareScan(query, base, read) && query.reply.scan.copied == count);
        Station s;
        s.scanEverDone = true;
        s.process(query, 0); // cached request, empty cache
        assert(query.reply.scan.selected == 2);
        query = {}; // no dependency on the ioctl buffer at the next tick
        s.scanService();
        const uint8_t pairs[] = {2, 36, 1, 6};
        assert(s.scanTlv[5] == 2 && !memcmp(s.scanTlv + 8, pairs, sizeof(pairs)));
    }
}

void testFirmwareScans() {
    Station s;
    auto request = [&](std::initializer_list<Channel> channels) {
        Query q{};
        q.type = ScanMultiple;
        q.set = true;
        auto &list = q.reply.scan;
        list.count = list.copied = channels.size();
        if (list.count) memcpy(list.entries, channels.begin(), list.count * sizeof(Channel));
        s.process(q, 0);
    };
    constexpr Channel low{1, 6, 0x8a}, high{1, 36, 0x12}, dfs{1, 52, 0x92}, passive{1, 13, 0x8a};
    uint8_t domain[48];
    uint32_t flags[48], n2;
    assert(s.domainChannels(domain, flags, &n2) == 38 && n2 == 13);
    assert(domain[12] == 13 && flags[12] == CHAN_NO_IR);
    assert(domain[17] == 52 && flags[17] == (CHAN_NO_IR | CHAN_RADAR));
    request({low});
    s.scanService();
    assert(s.scanTlv[5] == 38 && !s.completions); // first survey
    request({high});
    assert(!s.scanWanted);
    s.finishScan();
    assert(s.completions == 1 && !s.userScanPending);

    s.joinState = 4;
    request({high, low});
    request({low, dfs});
    s.scanService();
    assert(s.scanWanted && !s.scanRunning);
    s.joinState = 5;
    s.scanService();
    const uint8_t pairs[] = {2, 36, 1, 6, 2, 52};
    assert(s.scanTlv[5] == 3 && !memcmp(s.scanTlv + 8, pairs, sizeof(pairs)));
    request({dfs});
    assert(!s.scanWanted);
    request({low, passive});
    request({passive, high});
    s.set(Scan, true); // a cache hit cannot replace a queued pass
    assert(s.scanWanted && s.scanNext.count == 1);
    s.finishScan();
    assert(s.completions == 1 && s.userScanPending);
    request({low, passive}); // repeated between the two firmware commands
    s.scanService();
    assert(s.scanTlv[5] == 1 && s.scanTlv[8] == 1 && s.scanTlv[9] == 13);
    request({passive, high}); // earlier coverage still belongs to this batch
    assert(!s.scanWanted);
    s.finishScan();
    assert(s.completions == 2 && !s.userScanPending);

    request({low});
    request({});
    request({high});
    s.scanService();
    assert(s.scanTlv[5] == 38);
    s.finishScan();
    request({passive, dfs});
    memcpy(s.country, "US", 3); // country changed before submission
    s.scanService();
    assert(s.scanTlv[5] == 1 && s.scanTlv[8] == 2 && s.scanTlv[9] == 52);
    request({high});
    s.ticks += SCAN_TIMEOUT_TICKS;
    s.scanService();
    assert(s.completions == 3 && s.scanFails == 1 && s.userScanPending);
    s.scanService();
    assert(s.scanTlv[5] == 2 && s.scanCovered.contains(36) && s.scanCovered.contains(52));
    s.finishScan();
    assert(s.completions == 4);
    s.wantActive = true;
    const uint32_t previous = s.cmLastScanAt;
    s.scanError = -1;
    request({low});
    s.scanService();
    assert(!s.scanRunning && !s.userScanPending && s.completions == 4 && s.scanFails == 2);
    assert(s.cmLastScanAt == previous);
    s.scanError = 0;
    s.scanWanted = true;
    s.scanService();
    assert(s.scanTlv[5] == 36); // autonomous scan after a failed partial request
    s.ticks += SCAN_TIMEOUT_TICKS;
    s.scanService();
    assert(!s.scanRunning && s.scanFails == 3 && s.completions == 4);
}

void testSignalAndRate() {
    Station s;
    s.rate.size = sizeof(s.rate);
    s.rate.phy = MTK_PHY_VHT;
    s.rate.nss = 2;
    s.rate.mcs = 8;
    s.rate.tx_kbps = 693'333;
    s.rate.max_kbps = 866'666;
    s.expectScalar(Rate, 0);
    s.status.link_up = 1;
    s.status.channel = 36;
    s.status.rssi = -127;
    s.get(Rssi, ENOENT);
    s.expectScalar(Rate, 0);
    s.expectScalar(Mcs, 0);
    expectWords(s.get(Phy), {1, 0x9f, 0});
    assert(!s.rateReads);

    s.status.port_open = 1;
    s.status.rssi = -57;
    const auto signal = s.get(Rssi);
    assert(!signal.bytes && signal.length == 52);
    assert(signal.reply.words[0] == 1 && signal.reply.words[1] == 1 && !signal.reply.words[2]);
    for (unsigned i = 3; i < 13; ++i) assert(signal.reply.words[i] == static_cast<uint32_t>(-57));
    s.expectScalar(Rate, 693);
    s.expectScalar(Mcs, 8);
    expectWords(s.get(Phy), {1, 0x9f, 0x80});
    s.rate.phy = MTK_PHY_HT;
    s.rate.mcs = 7;
    s.expectScalar(Mcs, 15); // Only HT encodes the second spatial stream in the index.
    expectWords(s.get(Phy), {1, 0x9f, 0x10});
    s.rate.nss = 1;
    s.expectScalar(Mcs, 7);
    s.rate.nss = 0;
    s.expectScalar(Mcs, 7);
    s.rate.phy = MTK_PHY_LEGACY;
    s.rate.nss = 1;
    s.rate.mcs = 0;
    s.rate.tx_kbps = 54'000;
    s.expectScalar(Rate, 54);
    s.expectScalar(Mcs, 0);
    expectWords(s.get(Phy), {1, 0x9f, 2});
    s.status.channel = 11;
    expectWords(s.get(Phy), {1, 0x9f, 8});
    s.rate.phy = MTK_PHY_HE;
    s.get(Phy, EOPNOTSUPP);
    s.ops.v5.get_rate_info = [](void *, mtk_rate_info *) { return -2; };
    for (int type : {Rate, Mcs, Phy}) s.get(type, EIO);
    s.status.link_up = 0;
    s.expectScalar(Rate, 0);
    s.expectScalar(Mcs, 0);
    expectWords(s.get(Phy), {1, 0x9f, 0});
}

void testBadInput() {
    Station s;
    s.get(-1, EOPNOTSUPP);
    s.get(Scan, EOPNOTSUPP);
    s.set(0x7fff, false, EOPNOTSUPP);
    assert(!s.scanWanted);
    s.get(Capabilities, EINVAL, 0);
    // Public raw replies have fixed lengths or a checked SSID length.
    // Exercise the final storage bound with a payload one byte too large.
    Query query{};
    const uint8_t oversized[sizeof(Reply) + 1]{};
    query.capacity = sizeof(oversized);
    assert(raw(query, oversized, sizeof(oversized)) == EINVAL);
    assert(!query.length && !query.bytes);

    s.status.link_up = 1;
    s.status.ssid_len = 32;
    memset(s.status.ssid, 'x', 32);
    expectBytes(s.get(Ssid), s.status.ssid, 32);
    s.get(Ssid, EINVAL, 0);
    s.status.ssid_len = 33;
    s.get(Ssid, EIO);
    s.status.ssid_len = 0;

    s.status.bss_count = UINT32_MAX;
    s.cache[0] = s.cache[1] = {};
    s.cache[127] = accessPoint(3, 11);
    s.expectBss(127);
    s.get(Result, EIO);
    assert(s.bssReads == 128);
    s.status.bss_count = 2;
    s.cache[0] = accessPoint(1, 6);
    s.cache[1] = accessPoint(2, 36);
    s.associate(1);
    s.expectBss(0);
    auto &core = s.ops.v5.v4.v3;
    const auto getBss = core.get_bss;
    core.get_bss = [](void *, uint32_t, mtk_bss_info *) { return -1; };
    s.get(Result, EIO);
    s.get(CurrentNetwork, ENOENT);
    core.get_bss = getBss;
    s.expectBss(0);
    core.v2.get_status = [](void *, mtk_status *) { return -2; };
    const int queries[] = {Power, State, Capabilities, Result, Rate};
    for (int type : queries) s.get(type, EIO);
}
} // namespace

int main() {
    testIoctlBuffers();
    testKernelScan();
    testClientCursors();
    testAssociationResult();
    testPropertiesAndState();
    testChannels();
    testScanResults();
    testScanSecurity();
    testScanRequests();
    testScanInput();
    testFirmwareScans();
    testSignalAndRate();
    testBadInput();
    testCursorLifetime();
    std::puts("PASS Q8B Wi-Fi BSD and kernel ioctl, GET11/EIO, WTL v6 properties, GET21, link, scan cursors, protected BSS, MT7925 channel TLVs, coalescing and errors");
}
