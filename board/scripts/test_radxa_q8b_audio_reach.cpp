// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host fixture. Compile with the Sheng package include path and link the C
// objects for ShengGpr.c and ShengAudioReach.c. Run once per fault scenario.
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include "../package/RadxaQ8BAudioReach.h"
#include "../package/RadxaQ8BAudioRing.h"
#include "ShengAdsp.h"

struct IOSimpleLock { bool locked; };
static void IOSimpleLockInit(IOSimpleLock *l) { l->locked = false; }
static void IOSimpleLockLock(IOSimpleLock *l) { assert(!l->locked); l->locked = true; }
static void IOSimpleLockUnlock(IOSimpleLock *l) { assert(l->locked); l->locked = false; }
constexpr unsigned NSEC_PER_MSEC = 1000000;
static uint64_t now;
static uint64_t mach_absolute_time() { return now * 24000; }
static void clock_interval_to_deadline(unsigned ms, unsigned scale, uint64_t *end) {
    assert(scale == NSEC_PER_MSEC);
    *end = mach_absolute_time() + uint64_t(ms) * 24000;
}
static void IOSleep(unsigned ms);

#define RADXA_Q8B_AUDIO_REACH_TEST
#include "../package/RadxaQ8BAudioReach.cpp"

struct ShengAdspChannel {};
namespace fixture {
constexpr unsigned iova = 0x10000000, handle = 0x140;
struct Expected {
    unsigned dptx, stream, device, writer, logger, port, offset, bytes, oob, map;
};
constexpr Expected expected[] = {
    {0, 0x4002, 0x4012, 0x6010, 0x6120, 0x10000000, 32768, 16384, 48128, 0x120},
    {1, 0x4003, 0x4013, 0x6020, 0x6130, 0x10000001, 49152, 16384, 64512, 0x130},
    {2, 0x4004, 0x4014, 0x6030, 0x6140, 0x2001, 0, 32768, 16384, handle}
};
unsigned selected = 2;
alignas(16384) uint8_t dma[65536];
int16_t samples[960];
ShengAdspChannel transport;
ShengAdspClient client;
unsigned registrations, queries, maps, opens, configs, closes, unmaps, lastToken;
bool failSend, failConfig, loseMap, loseStop, loseOpen, badOob, failUnmap;
unsigned graphStep, failStart;
struct Period { uint32_t id, address; };
Period writes[16];
unsigned submitted;
bool finishOnSleep;

uint32_t word(const uint8_t *p, unsigned i) {
    uint32_t result;
    memcpy(&result, p + 4 * i, 4);
    return result;
}

void check(const uint8_t *data, std::initializer_list<uint32_t> expected) {
    unsigned i = 0;
    for (uint32_t value : expected) {
        assert(word(data, i) == value);
        ++i;
    }
}

void reply(uint32_t port, uint32_t destination, uint32_t id, uint32_t op,
           std::initializer_list<uint32_t> fields) {
    uint32_t msg[14] = {uint32_t((6 + fields.size()) * 4 << 8) | 0x60, 0x203, port, destination, id, op};
    assert(fields.size() <= 8);
    memcpy(msg + 6, fields.begin(), 4 * fields.size());
    client.receive(nullptr, reinterpret_cast<uint8_t *>(msg), 24 + fields.size() * 4);
}

void complete(Period p, uint32_t error = 0, unsigned high = 1, unsigned map = handle) {
    reply(0x6030, 0x2001, p.id, 0x05001004, {p.address, high, map, error, 0, 0, 0, 0});
}

// Independent offsets for the APM GRAPH_OPEN bodies, from the Q8B tplg
// vendor tuples and the three DISPLAY_PORT_RX Audio Mixer routes.
void open(const uint8_t *cmd) {
    const Expected &e = expected[selected];
    const auto *p = dma + e.oob;
    bool fe = (opens++ % 2) == 0;
    uint32_t sg = fe ? e.stream : e.device;
    uint32_t n = fe ? 6 : 2;
    check(cmd, {iova + e.oob, 1, e.map, fe ? 496u : 320u});
    check(p, {1, 0x08001001, 48, 0, 1, sg, 3, 0x0800100e, 4, 2, 0x0800100f, 4,
              fe ? 2u : 1u, 0x08001010, 4, 1});
    check(p + 64, {1, 0x08001000, 64, 0, 1, sg, 4, 0x08001011, 8, 1, fe ? 2u : 3u,
                   0x08001012, 4, 1, 0x08001013, 4, 8192, 0x08001014, 4, 2});
    check(p + 144, {1, 0x08001002, 16 + 8 * n, 0, 1, sg, sg, n});
    if (fe) {
        check(p + 176, {0x07001000, e.writer, 0x07001005, e.writer + 1, 0x07001003, e.writer + 2,
                        0x0700101b, e.writer + 3, 0x07001015, e.writer + 4, 0x0700101a, e.writer + 5});
        check(p + 392, {1, 0x08001004, 88, 0, 5});
        for (unsigned j = 0; j < 5; ++j)
            check(p + 412 + j * 16, {e.writer + j, 1, e.writer + 1 + j, 2});
    } else {
        check(p + 176, {0x0700101a, e.logger, 0x07001069, e.logger + 1});
        check(p + 264, {1, 0x08001004, 40, 0, 2, e.writer + 5, 1, e.logger, 2, e.logger, 1, e.logger + 1, 2});
    }
    const auto *props = p + 176 + n * 8;
    check(props, {1, 0x08001003, 8 + 24 * n, 0, n});
    for (unsigned j = 0; j < n; ++j) {
        uint32_t iid = (fe ? e.writer : e.logger) + j;
        check(props + 20 + j * 24, {iid, 1, 0x08001015, 8, unsigned(iid != e.writer), unsigned(iid != e.logger + 1)});
    }
}

void config(const uint8_t *p, uint32_t bytes, uint32_t destination) {
    check(p, {0, 0, 0, bytes - 16});
    p += 16;
    const Expected &e = expected[selected];
    switch (configs++ % 4) {
    case 0:
        assert(destination == 1 && bytes == 160);
        check(p, {e.logger, 0x08001026, 4, 0, 1});
        check(p + 24, {e.logger, 0x08001031, 12, 0, 0x19ab, 1, 0});
        check(p + 56, {e.logger + 1, 0x08001017, 16, 0, 48000, 0x20010, 1, 0});
        check(p + 88, {e.logger + 1, 0x08001018, 8, 0, 1, 0});
        check(p + 112, {e.logger + 1, 0x08001154, 16, 0, 0, 0, e.dptx, 0});
        break;
    case 1:
        assert(destination == 1 && bytes == 112);
        for (unsigned j = 0; j < 2; ++j)
            check(p + 48 * j, {e.writer + 1 + j, 0x08001008, 32, 0, 1, 0x09001000, 20,
                               0x10010, 0xf0010, j ? 0x30001u : 0x10001u, 0x20000, 0x201});
        break;
    case 2:
        assert(destination == 1 && bytes == 128);
        check(p, {e.writer + 3, 0x08001035, 4, 0, 0x2000});
        check(p + 24, {e.writer + 4, 0x08001024, 12, 0, 48000, 0x20010, 0x20001});
        check(p + 56, {e.writer + 5, 0x08001026, 4, 0, 1});
        check(p + 80, {e.writer + 5, 0x08001031, 12, 0, 0x19af, 1, 0});
        break;
    case 3:
        assert(destination == e.writer && bytes == 64);
        check(p, {e.writer, 0x0800100c, 32, 0, 1, 0x09001000, 18, 48000, 0x10010, 0xf0010, 0x20001, 0x201});
        break;
    }
}

void statusIs(const char *expected) {
    char row[100];
    qcom_macos_reach_status(row, sizeof row);
    assert(!strcmp(row, expected));
}
} // namespace fixture

static void IOSleep(unsigned ms) {
    assert(!lock.locked);
    now += ms;
    if (fixture::finishOnSleep) {
        fixture::finishOnSleep = false;
        fixture::complete(fixture::writes[0]);
    }
}

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t size, uint32_t count,
                                                int initiator, const ShengAdspClient *c, void *ctx) {
    using namespace fixture;
    assert(!strcmp(name, "adsp_apps") && size == 512 && count == 20 && !initiator && !ctx);
    client = *c;
    ++registrations;
    return &transport;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *c, const void *data, uint32_t length) {
    using namespace fixture;
    assert(c == &transport && !lock.locked && length <= 512 && length >= 24);
    auto *b = static_cast<const uint8_t *>(data);
    check(b, {(length << 8) | 0x60, 0x302});
    uint32_t src = word(b, 2), dst = word(b, 3), id = word(b, 4), op = word(b, 5);
    const auto *payload = b + 24;
    const Expected &e = expected[selected];
    assert(id > lastToken && src == (dst == 1 ? 1 : e.port));
    lastToken = id;
    uint32_t error = 0;
    switch (op) {
    case 0x01001021:
        assert(length == 40 && dst == 1);
        reply(dst, src, id, 0x02001007, {unsigned(++queries > 1)});
        return 0;
    case 0x0100100c:
        ++maps;
        assert(length == 60 && dst == 1);
        check(payload, {0x10003, 0, iova + e.offset, 1, e.bytes});
        reply(dst, src, id, 0x02001005, {op, 0});
        reply(dst, src, id - 1, 0x02001001, {99});
        reply(dst, src + 1, id, 0x02001001, {99});
        if (!loseMap) reply(dst, src, id, 0x02001001, {e.map});
        return 0;
    case 0x01001000:
        assert(length == 40 && dst == 1);
        open(payload);
        if (loseOpen) return 0;
        if (badOob) dma[e.oob + 12] = 3;
        break;
    case 0x01001006:
        config(payload, length - 24, dst);
        if (failConfig && dst == e.writer) error = 7;
        break;
    case 0x01001001:
    case 0x01001002:
    case 0x01001003:
    case 0x01001004:
        assert(dst == 1);
        if (op == 0x01001001 || op == 0x01001002) {
            const unsigned order[] = {e.device, e.stream, e.stream, e.device};
            assert(graphStep < 4 && op == 0x01001001 + graphStep / 2);
            check(payload, {0, 0, 0, 24, 1, 0x08001005, 8, 0, 1, order[graphStep]});
            if (op == 0x01001002 && failStart == order[graphStep]) error = 1;
            if (++graphStep == 4) graphStep = 0;
        } else {
            if (op == 0x01001004) ++closes;
            if (op == 0x01001003 && loseStop) return 0;
            if (badOob || graphStep == 3)
                check(payload, {0, 0, 0, 24, 1, 0x08001005, 8, 0, 1, e.stream});
            else
                check(payload, {0, 0, 0, 32, 1, 0x08001005, 16, 0, 2, e.stream, e.device});
            graphStep = 0;
        }
        break;
    case 0x0100100d:
        assert(dst == 1 && length == 44 && word(payload, 0) == e.map);
        ++unmaps;
        if (failUnmap) error = 5;
        break;
    case 0x0400100a: {
        assert(dst == e.writer && length == 68);
        if (failSend) return -1;
        const auto addr = word(payload, 0);
        const auto base = iova + e.offset;
        assert(addr >= base && addr - base < 8 * 1920 && (addr - base) % 1920 == 0);
        check(payload, {addr, 1, e.map, 1920, 0, 0, 0xff00, 0, 0, 0, 0});
        assert(!memcmp(dma + (addr - iova), samples, 1920));
        writes[submitted++ % 16] = {id, addr};
        return 0;
    }
    default:
        assert(false);
    }
    // Unrelated and malformed responses must not release the waiter.
    reply(dst, src, id, 0x02001005, {op + 1, 99});
    reply(dst + 1, src, id, 0x02001005, {op, 99});
    reply(dst, src, id, 0x02001005, {op, error});
    return 0;
}

static void finishPort(unsigned index, fixture::Period period, unsigned error = 0) {
    const auto &e = fixture::expected[index];
    fixture::reply(e.writer, e.port, period.id, 0x05001004,
                   {period.address, 1, e.map, error, 0, 0, 0, 0});
}

static void coexistence() {
    using namespace fixture;
    assert(qcom_macos_reach_open_port(3, dma, iova) == -EINVAL);
    assert(qcom_macos_reach_start_port(3) == -EINVAL);
    assert(qcom_macos_reach_close_port(3) == -EINVAL);
    Period pending[3] = {};
    for (unsigned i : {2, 0, 1}) {
        selected = i;
        assert(!qcom_macos_reach_open_port(i, dma, iova));
        assert(!qcom_macos_reach_start_port(i));
        samples[0] = int16_t(100 + i);
        assert(!qcom_macos_reach_write_port(i, samples, 480));
        pending[i] = writes[(submitted - 1) % 16];
        assert(pending[i].address == iova + expected[i].offset);
    }
    assert(registrations == 1);
    for (unsigned i : {0, 1, 2}) assert((word(dma + expected[i].offset, 0) & 0xffff) == 100 + i);

    // The wrong remote writer, reply port, handle or ring must not consume
    // a slot, even with the right token. Complete DP1 before HDMI and DP0.
    finishPort(1, pending[0]);
    reply(0x6010, 0x10000001, pending[0].id, 0x05001004,
          {pending[0].address, 1, 0x120, 0, 0, 0, 0, 0});
    assert(!qcom_macos_reach_played_port(1));
    finishPort(1, pending[1]);
    assert(qcom_macos_reach_played_port(1) == 1);
    assert(!qcom_macos_reach_wait_port(1, 0));
    assert(qcom_macos_reach_completed_port(1) == 1);
    assert(!qcom_macos_reach_completed_port(0) && !qcom_macos_reach_completed());
    selected = 0;
    assert(!qcom_macos_reach_stop_port(0) && !qcom_macos_reach_close_port(0));
    finishPort(2, pending[2]);
    assert(qcom_macos_reach_completed() == 1);

    assert(!qcom_macos_reach_open_port(0, dma, iova) && !qcom_macos_reach_start_port(0));
    assert(!qcom_macos_reach_write_port(0, samples, 480));
    const Period current = writes[(submitted - 1) % 16];
    assert(current.address == pending[0].address);
    finishPort(0, pending[0]);
    assert(!qcom_macos_reach_completed_port(0));
    finishPort(0, current, 4);
    assert(!qcom_macos_reach_played_port(0));
    assert(qcom_macos_reach_error_port(0) == -EIO);
    assert(!qcom_macos_reach_close_port(0));

    selected = 1;
    for (unsigned slot = 0; slot < 8; ++slot) assert(!qcom_macos_reach_write_port(1, samples, 480));
    assert(qcom_macos_reach_write_port(1, samples, 480) == 1);
    selected = 2;
    assert(!qcom_macos_reach_write(samples, 480));
    complete(writes[(submitted - 1) % 16]);
    assert(qcom_macos_reach_completed() == 2);
    selected = 1;
    assert(!qcom_macos_reach_close_port(1));
    selected = 2;
    assert(!qcom_macos_reach_shutdown());
}

int main(int argc, char **argv) {
    // A selector is either automatic or one currently attached speaker.
    for (unsigned routes = 0; routes < 8; ++routes) {
        assert(radxa_q8b_audio_source_available(0, routes));
        const unsigned automatic[] = {0, 1, 2, 1, 4, 1, 2, 1};
        assert(radxa_q8b_audio_output(0, routes) == automatic[routes]);
        for (unsigned item : {1, 2, 4}) {
            assert(bool(radxa_q8b_audio_source_available(item, routes)) == bool(routes & item));
            const auto expected = routes & item ? item : automatic[routes];
            assert(radxa_q8b_audio_output(item, routes) == expected);
        }
        for (unsigned item : {3, 5, 6, 7, 8})
            assert(!radxa_q8b_audio_source_available(item, routes));
        assert(!radxa_q8b_audio_source_available(0x100000001ULL, routes));
    }
    // A delayed producer wrote stereo samples into an already retired slot.
    // The same slot a lap later must be silent, even across 32-bit frame wrap.
    for (uint64_t frame : {0ULL, 65535ULL, 65536ULL, 0xffffffffULL, 0x100000000ULL}) {
        const RadxaQ8BAudioSlot late = radxa_q8b_audio_tag(frame) | 0x80007fffu;
        assert(radxa_q8b_audio_pair(late, frame) == 0x80007fffu);
        assert(radxa_q8b_audio_pair(late, frame + SHENG_AUDIO_RING_FRAMES) == 0);
        assert(radxa_q8b_audio_pair(0, frame) == 0);
    }
    using namespace fixture;
    assert(qcom_macos_reach_completed() == 0 && qcom_macos_reach_shutdown() == 0);
    assert(qcom_macos_reach_register() == 0 && qcom_macos_reach_register() == 0 && registrations == 1);
    assert(qcom_macos_reach_init(dma + 1, iova) == -EINVAL);
    assert(qcom_macos_reach_init(dma, 0xffffc000) == -EINVAL);
    assert(qcom_macos_reach_init(dma, iova) == -ETIMEDOUT && now == 6000);
    client.state(nullptr, 1);
    if (argc > 1) {
        loseMap = !strcmp(argv[1], "map");
        loseOpen = !strcmp(argv[1], "open");
        badOob = !strcmp(argv[1], "oob");
        if (loseMap || loseOpen || badOob) {
            assert(qcom_macos_reach_init(dma, iova) == (badOob ? -EPROTO : -ETIMEDOUT));
            assert(qcom_macos_reach_shutdown() == (badOob ? 0 : -EBUSY));
            assert(unmaps == unsigned(badOob) && closes == unsigned(badOob));
            assert(opens == unsigned(!loseMap));
        } else {
            assert(!strcmp(argv[1], "disconnect"));
            for (unsigned i : {2, 1, 0}) {
                selected = i;
                assert(!qcom_macos_reach_open_port(i, dma, iova));
                assert(!qcom_macos_reach_start_port(i));
                assert(!qcom_macos_reach_write_port(i, samples, 480));
            }
            client.state(nullptr, 0);
            client.state(nullptr, 1);
            for (unsigned i : {0, 1, 2}) {
                finishPort(i, writes[2 - i]);
                assert(qcom_macos_reach_error_port(i) == -ENOTCONN);
                assert(qcom_macos_reach_write_port(i, samples, 480) == -ENOTCONN);
                assert(!qcom_macos_reach_completed_port(i));
            }
            assert(qcom_macos_reach_shutdown() < 0 && !unmaps);
        }
        printf("PASS AudioReach %s\n", argv[1]);
        return 0;
    }
    failConfig = true;
    assert(qcom_macos_reach_init(dma, iova) == -EIO);
    assert(closes == 1 && unmaps == 1 && queries == 2);
    failConfig = false;
    assert(!qcom_macos_reach_init(dma, iova) && !qcom_macos_reach_init(dma, iova));
    assert(maps == 2 && opens == 4 && configs == 8);
    assert(qcom_macos_reach_write(samples, 480) < 0);
    // An FE failure stops just that graph. A failed DP trigger retires both.
    failStart = expected[2].stream;
    assert(qcom_macos_reach_start() == -EIO);
    statusIs("-22/-5/1/0/0");
    failStart = expected[2].device;
    assert(qcom_macos_reach_start() == -EIO);
    statusIs("-13/-5/1/0/0");
    failStart = 0;
    assert(!qcom_macos_reach_start() && !qcom_macos_reach_start());
    assert(configs == 16); // Both restarts refreshed the FE and BE format.
    // The commissioning probe queues two silent periods, waits for the
    // first completion, then restarts for the HAL with counters at zero.
    assert(!qcom_macos_reach_write(samples, 480) && !qcom_macos_reach_write(samples, 480));
    finishOnSleep = true;
    assert(!qcom_macos_reach_wait_done(500) && qcom_macos_reach_completed() == 1);
    assert(!qcom_macos_reach_played_port(2));
    Period late = writes[1];
    qcom_macos_reach_stop();
    assert(!qcom_macos_reach_start() && !qcom_macos_reach_completed());
    submitted = 0;
    assert(qcom_macos_reach_write(samples, 479) == -EINVAL);
    failSend = true;
    assert(qcom_macos_reach_write(samples, 480) == 1);
    failSend = false;
    for (unsigned i = 0; i < 8; ++i) {
        samples[0] = int16_t(i);
        samples[959] = -int16_t(i);
        assert(!qcom_macos_reach_write(samples, 480));
    }
    assert(qcom_macos_reach_write(samples, 480) == 1);
    complete(late);
    reply(0x6030, 0x2001, writes[2].id, 0x05001004, {writes[2].address, 1, handle, 0});
    complete(writes[2], 0, 0);
    complete(writes[2], 0, 1, handle + 1);
    complete({writes[2].id, writes[1].address});
    assert(!qcom_macos_reach_completed() && qcom_macos_reach_write(samples, 480) == 1);
    complete(writes[2]);
    complete(writes[2]);
    assert(!qcom_macos_reach_wait_done(0) && qcom_macos_reach_completed() == 1);
    assert(!qcom_macos_reach_write(samples, 480) && writes[8].address == writes[2].address);
    complete(writes[2]);
    statusIs("14/0/0/9/1");
    qcom_macos_reach_stop();
    assert(!qcom_macos_reach_start());
    complete(writes[7]);
    assert(!qcom_macos_reach_completed() && !qcom_macos_reach_write(samples, 480));
    assert(qcom_macos_reach_wait_done(10) == -ETIMEDOUT);
    complete(writes[9], 4);
    assert(qcom_macos_reach_wait_done(0) == -EIO);
    statusIs("-15/-5/4/1/0");
    qcom_macos_reach_stop();
    assert(!qcom_macos_reach_start());
    const auto before = qcom_macos_reach_played_port(2);
    samples[959] = 0;
    for (unsigned i = 0; i < 10000; ++i) {
        samples[0] = int16_t(i);
        assert(!qcom_macos_reach_write(samples, 480));
        complete(writes[(submitted - 1) % 16]);
    }
    assert(qcom_macos_reach_completed() == 10000);
    assert(qcom_macos_reach_played_port(2) == before + 9999);
    loseStop = true;
    assert(qcom_macos_reach_stop() == -ETIMEDOUT);
    assert(qcom_macos_reach_start() < 0 && qcom_macos_reach_write(samples, 480) < 0);
    loseStop = false;
    failUnmap = true;
    assert(qcom_macos_reach_shutdown() < 0 && closes == 2 && unmaps == 2);
    failUnmap = false;
    assert(!qcom_macos_reach_shutdown() && closes == 2 && unmaps == 3);
    coexistence();
    puts("PASS Q8B MultiMedia2/3/4 to DP0/1/2, 10000 periods, isolated queues, restart and teardown");
}
