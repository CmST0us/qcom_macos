// SPDX-License-Identifier: BSD-2-Clause-Patent
// Use the macOS SDK's kernel vectors, replacing only the post operation.
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/param.h>
#include <stddef.h>
#include <stdint.h>
#include <Kernel/sys/kern_event.h>
#include <cassert>
#include <cstdio>
#include <cstring>

static_assert(KEV_MSG_HEADER_SIZE == 24);
static_assert(N_KEV_VECTORS == 5);
constexpr size_t kNormalMbufBytes = 288;

struct ExpectedEvent {
    uint32_t code;
    uint32_t length = 0;
    uint8_t payload[548]{};
};

static struct {
    char name[16];
    ExpectedEvent events[3];
    int errors[3]{};
    unsigned posts = 0;
} expected;

static int kev_post_msg(kev_msg *message)
{
    assert(expected.posts < 3);
    const unsigned index = expected.posts++;
    const auto &event = expected.events[index];
    assert(message->vendor_code == 1 && message->kev_class == 6 && message->kev_subclass == 1);
    assert(event.code && message->event_code == event.code);
    assert(message->dv[0].data_length == sizeof(expected.name));
    assert(message->dv[0].data_ptr);
    assert(!memcmp(message->dv[0].data_ptr, expected.name, sizeof(expected.name)));
    const size_t size = KEV_MSG_HEADER_SIZE + message->dv[0].data_length + message->dv[1].data_length;
    if (event.code == 9 && event.length) {
        assert(size == 588 && size <= MCLBYTES);
    } else {
        assert(size <= kNormalMbufBytes);
        if (event.code == 9) assert(size == 40);
    }
    if (event.code == 55) assert(size == kNormalMbufBytes);
    unsigned used = 1;
    if (event.length) {
        assert(event.length <= sizeof(event.payload));
        assert(message->dv[1].data_length == event.length);
        assert(message->dv[1].data_ptr);
        assert(!memcmp(message->dv[1].data_ptr, event.payload, event.length));
        ++used;
    }
    for (unsigned i = used; i < N_KEV_VECTORS; ++i) {
        assert(!message->dv[i].data_length && !message->dv[i].data_ptr);
    }
    return expected.errors[index];
}

#define QCOM_MACOS_WIFI_EVENTS_TEST
#include "../package/QcomMacosWifiEvents.cpp"

static void testPower()
{
    char padded[16];
    memset(padded, 0xa5, sizeof(padded));
    memcpy(padded, "en12", 5);
    // GET 19 is six little-endian words, with one radio at offset 8.
    const ExpectedEvent on{1, 24, {1, 0, 0, 0, 1, 0, 0, 0, 1}};
    const ExpectedEvent off{1, 24, {1, 0, 0, 0, 1}};
    expected = {"en12", {on, on, off}};
    assert(qcom_macos_wifi_power_event(padded, true) == 0 && expected.posts == 1);
    assert(qcom_macos_wifi_power_event(padded, true) == 0 && expected.posts == 2);
    assert(qcom_macos_wifi_power_event(padded, false) == 0 && expected.posts == 3);
    expected = {"en0", {on}, {ENOBUFS}};
    assert(qcom_macos_wifi_power_event("en0", true) == ENOBUFS && expected.posts == 1);
}

static void testAvailability()
{
    const ExpectedEvent unavailable{55, 0xf8};
    ExpectedEvent available = unavailable;
    available.payload[8] = 1;
    // A new airportd can require a replay of the same state.
    expected = {"en0", {available, available, unavailable}};
    assert(qcom_macos_wifi_available_event("en0", true) == 0 && expected.posts == 1);
    assert(qcom_macos_wifi_available_event("en0", true) == 0 && expected.posts == 2);
    assert(qcom_macos_wifi_available_event("en0", false) == 0 && expected.posts == 3);
    expected = {"en1234567890123", {available}, {EMSGSIZE}};
    assert(qcom_macos_wifi_available_event("en1234567890123", true) == EMSGSIZE && expected.posts == 1);
}

static void testScan()
{
    expected = {"en12", {{15}, {10}}};
    assert(qcom_macos_wifi_cache_event("en12") == 0 && expected.posts == 1);
    assert(qcom_macos_wifi_scan_event("en12") == 0 && expected.posts == 2);
    // A standalone cache publication can be retried without a scan completion.
    expected = {"en0", {{15}, {15}}, {ENOBUFS}};
    assert(qcom_macos_wifi_cache_event("en0") == ENOBUFS && expected.posts == 1);
    assert(qcom_macos_wifi_cache_event("en0") == 0 && expected.posts == 2);
    expected = {"en0", {{10}}, {ENOMEM}};
    assert(qcom_macos_wifi_scan_event("en0") == ENOMEM && expected.posts == 1);
}

static void testAssociation()
{
    const uint8_t candidate[6] = {2, 3, 5, 7, 11, 13};
    const uint8_t results[] = {1, 2, 9, 21};
    for (uint8_t result : results) {
        // Compare the complete wire image, including unused AP records and padding.
        ExpectedEvent status{9, 548};
        status.payload[0x214] = result;
        status.payload[0x218] = 1;
        if (result != 1) {
            expected = {"en3", {{9}, status}};
            assert(qcom_macos_wifi_association_event("en3", result, nullptr, false) == 0 && expected.posts == 1);
            assert(qcom_macos_wifi_association_event("en3", result, nullptr, true) == 0 && expected.posts == 2);
        }
        memcpy(status.payload, candidate, sizeof(candidate));
        memcpy(status.payload + 0x21c, candidate, sizeof(candidate));
        expected = {"en3", {{9}, status}};
        assert(qcom_macos_wifi_association_event("en3", result, candidate, false) == 0 && expected.posts == 1);
        assert(qcom_macos_wifi_association_event("en3", result, candidate, true) == 0 && expected.posts == 2);
    }

    const uint8_t zero[6] = {};
    const uint8_t multicast[6] = {1};
    const uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    const uint8_t *invalid[] = {nullptr, zero, multicast, broadcast};
    const bool formats[] = {false, true};
    expected = {};
    for (bool modern : formats) {
        for (const uint8_t *bssid : invalid)
            assert(qcom_macos_wifi_association_event("en3", 1, bssid, modern) == EINVAL);
        assert(qcom_macos_wifi_association_event("en3", 0, candidate, modern) == EINVAL);
        assert(qcom_macos_wifi_association_event("en3", 3, candidate, modern) == EINVAL);
        assert(qcom_macos_wifi_association_event("en3", 257, candidate, modern) == EINVAL);
    }
    assert(expected.posts == 0);

    ExpectedEvent failed{9, 548};
    failed.payload[0x214] = 2;
    failed.payload[0x218] = 1;
    expected = {"en3", {{9}, failed}, {ENOBUFS, EMSGSIZE}};
    assert(qcom_macos_wifi_association_event("en3", 2, nullptr, false) == ENOBUFS && expected.posts == 1);
    assert(qcom_macos_wifi_association_event("en3", 2, broadcast, true) == EMSGSIZE && expected.posts == 2);
}

static void testLink()
{
    ExpectedEvent joined{3, 28};
    ExpectedEvent lost{3, 28};
    joined.payload[0x18] = 3;
    lost.payload[0x18] = 2;
    ExpectedEvent up{4, 32};
    const ExpectedEvent down{4, 32, {1}};
    const int32_t rssi = -58;
    memcpy(up.payload + 4, &rssi, sizeof(rssi));

    expected = {"en7", {{2}, joined, up}};
    assert(qcom_macos_wifi_link_event("en7", true, rssi) == 0 && expected.posts == 3);
    expected = {"en7", {down, {2}, lost}};
    assert(qcom_macos_wifi_link_event("en7", false, -127) == 0 && expected.posts == 3);

    // A failed post at any position must surface without losing later events.
    expected = {"en7", {down, {2}, lost}, {EMSGSIZE, ENOMEM, 0}};
    assert(qcom_macos_wifi_link_event("en7", false, rssi) == EMSGSIZE && expected.posts == 3);
    expected = {"en7", {{2}, joined, up}, {0, ENOMEM, ENOBUFS}};
    assert(qcom_macos_wifi_link_event("en7", true, rssi) == ENOMEM && expected.posts == 3);
    expected = {"en7", {{2}, joined, up}, {0, 0, ENOBUFS}};
    assert(qcom_macos_wifi_link_event("en7", true, rssi) == ENOBUFS && expected.posts == 3);
}

static void testInvalidInputs()
{
    expected = {};
    const char *invalid[] = {nullptr, "", "*", "en", "en*", "en-1", "en00", "en1a", "awdl0", "lo0"};
    for (const char *name : invalid) {
        assert(qcom_macos_wifi_power_event(name, false) == EINVAL);
        assert(qcom_macos_wifi_available_event(name, true) == EINVAL);
        assert(qcom_macos_wifi_cache_event(name) == EINVAL);
        assert(qcom_macos_wifi_scan_event(name) == EINVAL);
        assert(qcom_macos_wifi_association_event(name, 2, nullptr, true) == EINVAL);
        assert(qcom_macos_wifi_link_event(name, true, -58) == EINVAL);
        assert(qcom_macos_wifi_link_event(name, false, 0) == EINVAL);
    }
    char unterminated[16];
    memset(unterminated, '1', sizeof(unterminated));
    memcpy(unterminated, "en", 2);
    assert(qcom_macos_wifi_power_event(unterminated, true) == ENAMETOOLONG);
    assert(qcom_macos_wifi_available_event(unterminated, false) == ENAMETOOLONG);
    assert(qcom_macos_wifi_cache_event(unterminated) == ENAMETOOLONG);
    assert(qcom_macos_wifi_scan_event(unterminated) == ENAMETOOLONG);
    assert(qcom_macos_wifi_association_event(unterminated, 9, nullptr, false) == ENAMETOOLONG);
    assert(qcom_macos_wifi_link_event(unterminated, true, -58) == ENAMETOOLONG);
    assert(qcom_macos_wifi_link_event("en5", true, -127) == ENOENT);
    assert(qcom_macos_wifi_link_event("en5", true, -128) == EINVAL);
    assert(qcom_macos_wifi_link_event("en5", true, 1) == EINVAL);
    assert(expected.posts == 0);
}

int main()
{
    testPower();
    testAvailability();
    testScan();
    testAssociation();
    testLink();
    testInvalidInputs();
    std::puts("PASS Q8B Wi-Fi power, availability, cache, scan, association and link KEV order, vectors, bounds and post errors");
}
