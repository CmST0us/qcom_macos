// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-side TC9563 model. Device accesses use only the programmed ring
// addresses and the four words on the wire, independent of the C++ layout.
#include "../package/RadxaQ8BLanMac.h"
#include "../package/RadxaQ8BLanPoll.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>

namespace {
constexpr unsigned poolSize = 512 * 1024, slots = 128;
constexpr uint32_t owned = 0x80000000, single = 0x30000000;
constexpr uint8_t station[6] = {2, 3, 4, 0x85, 6, 7};
constexpr unsigned none = ~0u;
alignas(16384) uint8_t pools[2][poolSize];
unsigned PAGE_SIZE = 16384, elapsed, fences;

struct Words {
    uint32_t low, high, size, flags;
    uint64_t address() const { return (uint64_t(high) << 32) | low; }
};
static_assert(sizeof(Words) == 16 && RadxaQ8BLanMac::kDmaBytes == poolSize);

struct Port {
    uintptr_t base, va;
    uint64_t pa;
    uint32_t regs[0x3200 / 4];
    unsigned reads, writes, resets, pending, mapChecks;
    unsigned statusReads, rxTails, rbuAcks;
    unsigned drop, offline, badPage, lastTxFence, lastRxFence;
    uint32_t stopping, withholdStop;
    unsigned stopDelay;
    bool stuck, master;

    uint32_t &reg(unsigned offset) {
        assert(!(offset & 3) && offset < sizeof(regs));
        return regs[offset / 4];
    }
    void init(unsigned port) {
        *this = {};
        base = 0x10000000 + (port ? 0x48000 : 0x40000);
        va = reinterpret_cast<uintptr_t>(pools[port]);
        // PF0's data crosses a 4 GiB boundary, PF1 ends exactly at 2^36.
        pa = port ? (1ull << 36) - poolSize : 0x1ffffc000ull;
        drop = offline = badPage = none;
        reg(0x110) = 0x7631;
        reg(0x3110) = 0x17;  // Previous firmware's ring.
        std::memset(pools[port], 0xa5, poolSize);
    }
    bool start(RadxaQ8BLanMac &mac) const {
        return mac.start(base, va, pa, station);
    }
    bool gated() {
        return !((reg(0) | reg(4) | reg(0x3104) | reg(0x3108)) & 1);
    }
    uint32_t read(unsigned offset) {
        ++reads;
        if (offset == 0x3160) ++statusReads;
        if (offline == offset) return UINT32_MAX;
        if (offset == 0x3000 && pending && !stuck && !--pending) {
            const uint32_t version = reg(0x110);
            std::memset(regs, 0, sizeof regs);
            reg(0x110) = version;
        }
        if (offset == 0x3160 && stopping) {
            if (stopDelay) --stopDelay;
            else {
                reg(offset) |= stopping & ~withholdStop;
                stopping &= withholdStop;
            }
        }
        return reg(offset);
    }
    void write(unsigned offset, uint32_t value) {
        ++writes;
        // MDIO, the PCS, the peer MAC, and other DMA channels are out of scope.
        assert(offset < 0x3164 && !(offset >= 0x200 && offset < 0x300));
        assert(!pending);
        if ((offset == 0 || offset == 4 || offset == 0x3104 || offset == 0x3108) && (value & 1)) {
            assert(master && (reg(0x3004) & 0x800));
            assert(reg(0x3110) && reg(0x3118) && reg(0x3134) == 0x0300007f);
            assert(!reg(0xb4) && !reg(0x1170) && !reg(0x3138));
        }
        if (offset == drop) return;
        if (offset == 0x3000) {
            assert(value == 1 && !stopping);
            ++resets;
            pending = 3;
        }
        if ((reg(offset) & 1) && !(value & 1)) {
            if (offset == 0x3104) stopping |= 2;
            if (offset == 0x3108) stopping |= 0x100;
            if (offset == 0) assert(!stopping);
        }
        if (offset == 0x3160) {
            assert(!(value & ~reg(offset)));
            if (value & 0x80) ++rbuAcks;
            reg(offset) &= ~value;
            return;
        }
        if (offset == 0x3124 || offset == 0x312c) {
            if (offset == 0x312c) ++rxTails;
            unsigned &last = offset == 0x3124 ? lastTxFence : lastRxFence;
            assert(fences > last);
            last = fences;
        }
        reg(offset) = value;
    }
    uint8_t *resolve(uint64_t address, unsigned size) {
        const uint64_t offset = address - 0x1000000000ull - pa;
        assert(size <= poolSize && offset <= poolSize - size);
        return reinterpret_cast<uint8_t *>(va + offset);
    }
    uint64_t ring(bool rx) {
        const unsigned high = rx ? 0x3118 : 0x3110;
        return (uint64_t(reg(high)) << 32) | reg(high + 4);
    }
    uint8_t *slot(bool rx, unsigned index) {
        assert(index < slots);
        return resolve(ring(rx) + index * sizeof(Words), sizeof(Words));
    }
    Words load(bool rx, unsigned index) {
        Words words;
        std::memcpy(&words, slot(rx, index), sizeof words);
        return words;
    }
    void complete(bool rx, unsigned index, uint32_t flags) {
        assert(master && (load(rx, index).flags & owned));
        // Writeback may destroy addresses and sizes. None are CPU pointers.
        const Words result = {0xdddddddd, 0xeeeeeeee, 0xffffffff, flags};
        std::memcpy(slot(rx, index), &result, sizeof result);
    }
    void inject(unsigned index, unsigned length, uint8_t byte) {
        const Words words = load(true, index);
        assert(words.flags == owned && !words.size && length <= 1514);
        uint8_t *data = resolve(words.address(), 2048);
        std::memset(data, byte, length);
        std::memset(data + length, 0xf5, 4);
        complete(true, index, single | (length + 4));
    }
    void checkTx(unsigned index, const uint8_t *frame, unsigned length) {
        const Words desc = load(false, index);
        assert(desc.flags == (owned | single | length) && desc.size == length);
        assert(!std::memcmp(resolve(desc.address(), length), frame, length));
        assert(reg(0x3124) == uint32_t(ring(false) + ((index + 1) % slots) * 16));
    }
} ports[2];

Port &portFor(uintptr_t address) {
    Port &p = ports[address >= ports[1].base];
    assert(address >= p.base && address - p.base < sizeof p.regs);
    return p;
}
uint32_t lanRead(uintptr_t address) {
    Port &p = portFor(address);
    return p.read(unsigned(address - p.base));
}
void lanWrite(uintptr_t address, uint32_t value) {
    Port &p = portFor(address);
    p.write(unsigned(address - p.base), value);
}
void lanFence() { ++fences; }
uint64_t lanUptimeNs() { return uint64_t(elapsed) * 1000; }
void IODelay(unsigned usec) { elapsed += usec; }
uint64_t ml_vtophys(uintptr_t va) {
    for (auto &p : ports) {
        const uintptr_t offset = va - p.va;
        if (offset >= poolSize) continue;
        assert(!(offset % 16384));
        ++p.mapChecks;
        return offset == p.badPage ? 0 : p.pa + offset;
    }
    assert(false);
    return 0;
}
} // namespace

#define RADXA_Q8B_LAN_MAC_TEST
#include "../package/RadxaQ8BLanMac.cpp"

namespace {
using Poll = RadxaQ8BLanPoll;
bool polling;
bool running() { return polling; }

struct Stack {
    unsigned received, outgoing, taken, rejectAt, stopAt;
    bool refill, stopOnTake;
    unsigned reused;
} stack[2];
} // namespace

bool radxa_q8b_lan_receive(unsigned index, const uint8_t *frame, unsigned length) {
    auto &s = stack[index];
    auto &p = ports[index];
    if (s.refill && !s.received) {
        // A full ring was completed before the poll. Immediately reuse the
        // newly advertised slots while the first handoff is in progress.
        const unsigned tail = (p.reg(0x312c) - uint32_t(p.ring(true))) / sizeof(Words);
        assert(tail > 0 && tail <= 16);
        for (unsigned i = 0; i < tail; ++i) {
            p.inject(i, 1514, uint8_t(slots + i));
            ++s.reused;
        }
        p.reg(0x3160) |= 0x80; // A new latch after the first W1C.
    }
    assert(length == 1514);
    for (unsigned i = 0; i < length; ++i) assert(frame[i] == uint8_t(s.received + index));
    if (++s.received == s.stopAt) polling = false;
    return s.received != s.rejectAt;
}

unsigned radxa_q8b_lan_take(unsigned index, uint8_t *frame, unsigned capacity) {
    auto &s = stack[index];
    if (!s.outgoing) return 0;
    assert(capacity >= 64);
    --s.outgoing;
    std::memset(frame, int(++s.taken), 64);
    if (s.stopOnTake) polling = false;
    return 64;
}

namespace {
Port &setup() {
    elapsed = fences = 0;
    polling = true;
    for (auto &s : stack) s = {};
    ports[0].init(0);
    ports[1].init(1);
    return ports[0];
}

void arguments() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    uint8_t frame[14] = {};
    assert(mac.stop() && !mac.setLink(1000) && !mac.transmit(frame, 14));
    assert(!mac.receive(frame, 14));
    assert(!mac.start(0, p.va, p.pa, station));
    assert(!mac.start(p.base + 1, p.va, p.pa, station));
    assert(!mac.start(UINTPTR_MAX - 3, p.va, p.pa, station));
    assert(!mac.start(p.base, 0, p.pa, station));
    assert(!mac.start(p.base, p.va + 8, p.pa, station));
    assert(!mac.start(p.base, UINTPTR_MAX - 16383, p.pa, station));
    assert(!mac.start(p.base, p.va, 0, station));
    assert(!mac.start(p.base, p.va, p.pa + 1, station));
    assert(!mac.start(p.base, p.va, (1ull << 36) - poolSize + 16384, station));
    assert(!mac.start(p.base, p.va, UINT64_MAX - 16383, station));
    assert(!mac.start(p.base, p.va, p.pa, nullptr));
    assert(!mac.start(p.base, p.va, p.pa, frame));
    frame[0] = 1;
    assert(!mac.start(p.base, p.va, p.pa, frame));
    PAGE_SIZE = 4096;
    assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::BadArguments);
    PAGE_SIZE = 16384;
    assert(!p.mapChecks && !p.reads && !p.writes);
    p.badPage = poolSize - 16384;
    assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::BadMapping);
    assert(mac.errorOffset() == p.badPage);
    assert(p.mapChecks == 32 && !p.reads && !p.writes);
    p.badPage = none;
    p.reg(0x110) = 0x7620;
    assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::WrongCore && !p.writes);
    p.reg(0x110) = 0x7731;
    assert(!p.start(mac) && !p.writes);
    p.reg(0x110) = 0x7631;
    assert(p.start(mac) && !mac.failed() && mac.stop());
}

void configuration() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac) && p.gated() && p.mapChecks == 32 && p.resets == 1);
    assert(!mac.speed() && !mac.failed() && !p.start(mac));
    assert(p.reg(0x300) == 0x80000706 && p.reg(0x304) == 0x85040302);
    assert(p.reg(8) == 0x410 && p.reg(0xa0) == 2 && p.reg(0xa4) == 0x8000);
    assert(!(p.reg(4) & 7) && (p.reg(4) >> 16) == 1518);
    assert(p.reg(0x1100) == 0x1f000a && p.reg(0x1140) == 0x1f00a0);
    assert(p.reg(0x1150) == 0xe000c && p.reg(0x1118) == 12 && !p.reg(0x1030));
    assert(p.reg(0x3004) == 0x1f1f88ff && p.reg(0x3100) == 0x10000);
    assert(p.reg(0x3104) == 0x200000 && p.reg(0x3108) == 0x201000);
    assert(p.reg(0x3130) == 127 && p.reg(0x3134) == 0x0300007f);
    assert((p.ring(false) >> 32) == 0x11 && (p.ring(true) >> 32) == 0x11);
    assert(p.reg(0x3124) == uint32_t(p.ring(false)));
    assert(p.reg(0x312c) == uint32_t(p.ring(true) + slots * 16));
    uint64_t previous = 0;
    for (unsigned i = 0; i < slots; ++i) {
        const auto tx = p.load(false, i), rx = p.load(true, i);
        assert(!tx.address() && !tx.size && !tx.flags);
        assert(rx.high == 0x12 && rx.address() >= previous + 2048);
        assert(rx.flags == owned && !rx.size && p.resolve(rx.address(), 2048));
        previous = rx.address();
    }
    uint8_t frame[14] = {};
    assert(mac.setLink(0) && !mac.transmit(frame, sizeof frame));
    p.master = true;
    constexpr unsigned speeds[][2] = {{1000, 3}, {10, 7}, {100, 4}, {2500, 2}};
    for (const auto &speed : speeds) {
        assert(mac.setLink(speed[0]) && mac.speed() == speed[0]);
        assert(p.reg(0) == ((speed[1] << 29) | 0x10001) && (p.reg(4) & 1));
        assert((p.reg(0x3104) & 1) && (p.reg(0x3108) & 1));
        const unsigned before = p.writes;
        assert(mac.setLink(speed[0]) && !mac.setLink(5000) && !mac.failed());
        assert(mac.speed() == speed[0] && p.writes == before);
    }
    assert(mac.setLink(0) && p.gated() && mac.setLink(0));
    assert(p.resets == 4 && mac.setLink(1000) && p.resets == 5);
    assert(mac.stop() && !mac.speed() && p.gated() && !p.ring(true) && !p.ring(false));
    assert(mac.stop() && !mac.setLink(100) && p.resets == 6);
}

void masterHandoff() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    // A reset during setup of the other port must not start DMA against
    // a stale list after the caller has opened the PCI master gate.
    constexpr unsigned targets[] = {
        0x3004, 0x3110, 0x3114, 0x3118, 0x311c, 0x3124, 0x312c, 0x3130, 0x3134
    };
    for (unsigned offset : targets) {
        setup();
        assert(p.start(mac));
        p.master = true;
        p.reg(offset) = 0;
        const unsigned writes = p.writes;
        assert(!mac.setLink(1000) && mac.error() == RadxaQ8BLanMac::ReadbackFailed);
        assert(mac.errorOffset() == offset && p.gated() && p.writes == writes);
        assert(mac.stop());
    }
    constexpr uint64_t bases[] = {0x4000, 0x80000000, 1ull << 32};
    for (uint64_t pa : bases) {
        setup();
        p.pa = pa;
        assert(p.start(mac) && p.ring(false) == 0x1000000000ull + pa);
        p.master = true;
        uint8_t frame[14] = {};
        assert(mac.setLink(1000) && mac.transmit(frame, sizeof frame));
        p.checkTx(0, frame, sizeof frame);
        assert(mac.stop());
    }
}

void txRing() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    uint8_t frame[1515] = {};
    assert(!mac.transmit(nullptr, 14) && !mac.transmit(frame, 13) && !mac.transmit(frame, 1515));
    assert(mac.stats().txErrors == 3 && !mac.failed());
    uint64_t bytes = 0;
    for (unsigned i = 0; i < slots - 1; ++i) {
        const unsigned length = i ? 1514 : 14;
        std::memset(frame, int(i), length);
        const unsigned before = fences;
        assert(mac.transmit(frame, length) && fences >= before + 2);
        p.checkTx(i, frame, length);
        bytes += length;
    }
    assert(mac.stats().txPackets == slots - 1 && mac.stats().txBytes == bytes);
    assert(!mac.transmit(frame, 14) && !p.load(false, slots - 1).flags);
    p.complete(false, 1, single);
    assert(!mac.transmit(frame, 14) && mac.stats().txBusy == 2 && !mac.stats().txCompleted);
    p.complete(false, 0, single);
    assert(mac.transmit(frame, 14) && mac.stats().txCompleted == 2);
    p.checkTx(slots - 1, frame, 14);
    assert(mac.transmit(frame, 1514));
    p.checkTx(0, frame, 1514);
    p.complete(false, 2, single | 0x08000000);  // TDES3.DERR.
    for (unsigned i = 3; i < slots; ++i) p.complete(false, i, single);
    p.complete(false, 0, 0);  // Broken single-descriptor completion.
    assert(!mac.receive(frame, sizeof frame) && mac.stats().txCompleted == slots - 1);
    assert(mac.stats().txErrors == 5 && mac.transmit(frame, 80));
    assert(mac.setLink(0) && !mac.transmit(frame, 80) && mac.setLink(100));
    assert(mac.stats().txAborted == 1 && !p.load(false, 1).flags);
    assert(mac.transmit(frame, 80));
    p.checkTx(0, frame, 80);
    assert(mac.stop() && mac.stats().txAborted == 2);
}

void txWatchdog() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    uint8_t frame[64] = {};
    assert(mac.setLink(1000));
    elapsed += 6000000;
    assert(mac.transmit(frame, sizeof frame));
    elapsed += 4900000;
    assert(mac.transmit(frame, sizeof frame));
    p.complete(false, 0, single);
    assert(!mac.receive(frame, sizeof frame) && mac.stats().txCompleted == 1);
    elapsed += 4999999;
    assert(mac.transmit(frame, sizeof frame));
    ++elapsed;
    assert(!mac.receive(frame, sizeof frame) && mac.error() == RadxaQ8BLanMac::TxTimeout);
    assert(mac.stats().txStalled == 2 && !mac.transmit(frame, sizeof frame));
    assert(mac.stop() && p.gated() && mac.stats().txAborted == 2);
}

void rxRing() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    uint8_t out[1515];
    assert(mac.setLink(1000) && !mac.receive(out, sizeof out));
    const auto first = p.load(true, 0);
    p.inject(0, 1514, 0x42);
    assert(!mac.receive(nullptr, 1514) && !mac.receive(out, 0));
    std::memset(out, 0xa5, sizeof out);
    assert(mac.receive(out, 1514) == 1514 && out[1514] == 0xa5);
    for (unsigned i = 0; i < 1514; ++i) assert(out[i] == 0x42);
    assert(p.load(true, 0).address() == first.address() && p.load(true, 0).flags == owned);
    constexpr uint32_t bad[] = {
        0x70000040, 0x20000040, 0x10000040, 0x30008040, single, single | 17,
        single | 1519, single | 0x3fff,
    };
    unsigned index = 1;
    for (uint32_t flags : bad) p.complete(true, index++, flags);
    p.inject(index++, 100, 0x43);
    p.inject(index++, 14, 0x44);
    p.reg(0x3160) = 0xc0c5;
    assert(mac.receive(out, 14) == 14 && out[0] == 0x44 && out[14] == 0x42);
    assert(!p.reg(0x3160) && mac.stats().rxUnavailable == 1);
    assert(mac.stats().rxErrors == 8 && mac.stats().rxDropped == 9);
    assert(mac.stats().rxPackets == 2 && mac.stats().rxBytes == 1528);
    for (unsigned i = 0; i < slots; ++i) {
        assert(p.load(true, i).flags == owned);
        p.complete(true, i, 0x30008040);
    }
    assert(!mac.receive(out, sizeof out) && mac.stats().rxErrors == 8 + slots);
    for (unsigned n = 0; n < slots * 3; ++n) {
        const unsigned i = index++ % slots;
        const uint64_t original = p.load(true, i).address();
        p.inject(i, 60, uint8_t(n));
        assert(mac.receive(out, sizeof out) == 60 && out[59] == uint8_t(n));
        const Words desc = p.load(true, i);
        assert(desc.address() == original && !desc.size && desc.flags == owned);
        assert(p.reg(0x312c) == uint32_t(p.ring(true) + (index % slots) * 16));
    }
    p.inject(index % slots, 60, 0x77);
    assert(mac.setLink(0) && !mac.receive(out, sizeof out));
    assert(mac.setLink(1000) && !mac.receive(out, sizeof out) && mac.stop());
}

void allFrameLengths() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    uint8_t frame[1514], out[1515];
    uint64_t total = 0;
    for (unsigned length = 14; length <= sizeof frame; ++length) {
        const unsigned index = (length - 14) % slots;
        for (unsigned j = 0; j < length; ++j) frame[j] = uint8_t(73 * j + length);
        assert(mac.transmit(frame, length));
        p.checkTx(index, frame, length);
        const auto tx = p.load(false, index), rx = p.load(true, index);
        assert(rx.flags == owned);
        uint8_t *data = p.resolve(rx.address(), 2048);
        std::memcpy(data, p.resolve(tx.address(), tx.size), tx.size);
        std::memset(data + tx.size, 0xfe, 4);
        p.complete(false, index, tx.flags & ~owned);
        p.complete(true, index, single | (tx.size + 4));
        out[length] = 0xa5;
        assert(mac.receive(out, length) == length);
        assert(!std::memcmp(frame, out, length) && out[length] == 0xa5);
        total += length;
    }
    const auto &s = mac.stats();
    assert(s.txCompleted == 1501 && s.rxPackets == 1501 && s.txBytes == total && s.rxBytes == total);
    assert(!s.txBusy && !s.txErrors && !s.rxDropped && mac.stop());
}

void faults() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    p.stuck = true;
    assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::ResetTimeout && elapsed == 100000);
    p.stuck = false;
    assert(p.start(mac) && mac.stop());
    constexpr unsigned unreadable[] = {0x110, 0x3000, 0x3110, 0x3104, 0x3108, 0x3004};
    for (unsigned offset : unreadable) {
        setup();
        p.offline = offset;
        assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::Inaccessible);
        assert(mac.errorOffset() == offset && !mac.setLink(1000));
    }
    constexpr unsigned lost[] = {0x3000, 0x3004, 0x300, 0x304, 0x3110, 0x3118, 0x3134, 0x312c};
    for (unsigned offset : lost) {
        setup();
        p.drop = offset;
        assert(!p.start(mac) && mac.error() == RadxaQ8BLanMac::ReadbackFailed && p.gated());
        assert(mac.errorOffset() == (offset == 0x3000 ? 0x3110 : offset));
        p.drop = none;
        assert(p.start(mac) && mac.stop());
    }
    constexpr unsigned enables[] = {0, 4, 0x3104, 0x3108};
    for (unsigned offset : enables) {
        setup();
        assert(p.start(mac));
        p.master = true;
        p.drop = offset;
        assert(!mac.setLink(1000) && mac.failed() && !mac.speed() && p.gated());
        assert(mac.errorOffset() == offset && mac.stop());
    }
    constexpr uint32_t faults[] = {0x1000, 0x100, 2};
    uint8_t out[64] = {};
    for (uint32_t status : faults) {
        setup();
        assert(p.start(mac));
        p.master = true;
        assert(mac.setLink(100));
        p.reg(0x3160) = status;
        assert(!mac.transmit(out, 64) && mac.failed() && mac.error() == RadxaQ8BLanMac::DmaFault);
        assert(p.gated() && mac.stats().dmaStatus == status && !mac.setLink(100) && mac.stop());
    }
    setup();
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000) && mac.transmit(out, 64));
    p.stuck = true;
    const unsigned before = elapsed;
    assert(!mac.stop() && elapsed - before == 100000 && mac.failed());
    assert(!p.start(mac) && !mac.transmit(out, 64) && (p.load(false, 0).flags & owned));
    p.stuck = false;
    assert(mac.stop() && mac.stats().txAborted == 1);
    setup();
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    p.drop = 0x3000;
    assert(!mac.stop() && !p.start(mac) && mac.errorOffset() == 0x3110);
    p.drop = none;
    assert(mac.stop());
}

void stopRetries() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    p.stopDelay = 4;
    const unsigned before = elapsed;
    assert(mac.setLink(0) && elapsed - before == 40 && p.gated());
    assert(mac.setLink(10));
    uint8_t frame[64] = {};
    assert(mac.transmit(frame, sizeof frame));
    p.withholdStop = 0x100;
    const unsigned resets = p.resets;
    for (unsigned retry = 0; retry < 2; ++retry) {
        const unsigned start = elapsed;
        assert(!mac.stop() && elapsed - start == 10000);
        assert(mac.error() == RadxaQ8BLanMac::StopTimeout && mac.errorOffset() == 0x3160);
        assert(!mac.speed() && !p.start(mac) && !mac.setLink(1000));
        assert(p.resets == resets && (p.load(false, 0).flags & owned));
        assert(p.reg(0x3160) == 2 && mac.stats().dmaStatus == 2 && !mac.stats().txAborted);
    }
    p.withholdStop = 0;
    assert(mac.stop() && p.gated() && mac.stats().txAborted == 1);

    setup();
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(2500));
    p.drop = 0x3104;
    assert(!mac.stop() && mac.errorOffset() == 0x3104 && p.resets == 1);
    p.drop = none;
    assert(mac.stop() && p.gated() && p.resets == 2);
}

void simultaneousPorts() {
    auto &a = setup();
    auto &b = ports[1];
    RadxaQ8BLanMac first, second;
    assert(a.start(first) && b.start(second));
    a.master = b.master = true;
    assert(first.setLink(100) && second.setLink(1000));
    uint8_t frame[64] = {};
    a.inject(0, 64, 0x55);
    b.inject(0, 64, 0xaa);
    assert(first.receive(frame, sizeof frame) == 64 && frame[0] == 0x55);
    assert(first.transmit(frame, 64) && second.receive(frame, sizeof frame) == 64 && frame[0] == 0xaa);
    assert(second.transmit(frame, 64));
    b.checkTx(0, frame, 64);
    assert(b.load(false, 0).high == 0x1f && a.load(false, 0).high == 0x12);
    a.offline = 0x3160;
    assert(!first.receive(frame, sizeof frame) && first.error() == RadxaQ8BLanMac::Inaccessible);
    assert(!first.stop() && !a.start(first));
    a.offline = none;
    assert(first.stop() && !second.failed() && second.speed() == 1000 && !b.gated());
    b.complete(false, 0, single);
    assert(second.stop() && second.stats().txCompleted == 1);
}

void burstRefill() {
    // Compare the old one-frame handoff with the actual worker under the
    // same full-ring burst. Count MMIO and reusable slots directly.
    for (bool batched : {false, true}) {
        auto &p = setup();
        RadxaQ8BLanMac mac;
        Poll::Queue queue{};
        assert(p.start(mac));
        p.master = true;
        assert(mac.setLink(1000));
        auto &s = stack[0];
        s.refill = true;
        s.rejectAt = 7;
        for (unsigned i = 0; i < slots; ++i) p.inject(i, 1514, uint8_t(i));
        const unsigned reads = p.statusReads, tails = p.rxTails;
        p.reg(0x3160) = 0xc0c5;
        if (batched) {
            assert(Poll::service(0, mac, queue, running) == Poll::Full);
        } else {
            uint8_t frame[1514];
            for (unsigned i = 0; i < 64; ++i) {
                const unsigned length = mac.receive(frame, sizeof frame);
                if (!radxa_q8b_lan_receive(0, frame, length)) ++queue.drops;
            }
        }
        assert(p.rxTails - tails == (batched ? 4u : 64u));
        assert(p.statusReads - reads == (batched ? 4u : 64u));
        assert(s.reused == (batched ? 16u : 1u));
        assert(p.rbuAcks == 2 && !p.reg(0x3160) && mac.stats().rxUnavailable == 2);
        assert(s.received == 64 && queue.drops == 1 && !mac.stats().rxDropped);
        std::printf("RX 64 %s: status reads=%u tails=%u reusable at first callback=%u RBU=%u\n",
                    batched ? "batch" : "single", p.statusReads - reads, p.rxTails - tails, s.reused, p.rbuAcks);
        assert(Poll::service(0, mac, queue, running) == Poll::Full);
        assert(p.reg(0x312c) == uint32_t(p.ring(true)));
        Poll::service(0, mac, queue, running);
        assert(s.received == slots + s.reused && queue.drops == 1);
        assert(mac.stats().rxPackets == s.received && mac.stats().rxBytes == 1514 * s.received);
        assert(Poll::service(0, mac, queue, running) == Poll::Idle);
        assert(mac.stats().rxUnavailable == 2 && !mac.stats().rxErrors && mac.stop());
    }
}

void sleepHeadroom() {
    // Snapshot DMA-owned slots at the first scheduled millisecond sleep.
    // This comparison uses no injected status bits or timing assumptions.
    for (bool adaptive : {false, true}) {
        auto &p = setup();
        RadxaQ8BLanMac mac;
        Poll poll;
        Poll::Queue queue{};
        assert(p.start(mac));
        p.master = true;
        assert(mac.setLink(1000));
        for (unsigned i = 0; i < slots; ++i) p.inject(i, 1514, uint8_t(i));
        unsigned rounds = 0;
        Poll::Load load;
        do {
            ++rounds;
            assert(rounds <= Poll::kMaxRounds);
            load = poll.round(running, [&](unsigned i) {
                if (i) return Poll::Idle;
                return Poll::service(i, mac, queue, running);
            });
        } while (adaptive && load == Poll::Full);
        unsigned available = 0;
        for (unsigned i = 0; i < slots; ++i) {
            if (p.load(true, i).flags == owned) ++available;
        }
        assert(available == (adaptive ? slots : 64) && available == stack[0].received);
        assert(mac.stats().rxUnavailable == 0 && !mac.stats().rxDropped);
        std::printf("RX before first 1 ms sleep %s: DMA-owned=%u/%u rounds=%u\n",
                    adaptive ? "adaptive" : "fixed", available, slots, rounds);
        assert(mac.stop());
    }
}

void rxPressure() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    Poll::Queue queue{};
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(2500));
    const unsigned tails = p.rxTails;
    // An advance warning with no writeback. No synthetic drop or doorbell.
    p.reg(0x3160) = 0x80;
    assert(Poll::service(0, mac, queue, running) == Poll::Active);
    assert(mac.stats().rxUnavailable == 1 && !mac.stats().rxDropped && p.rxTails == tails);
    p.reg(0x3160) = 0x44; // RI and TBU must not count as RBU.
    assert(Poll::service(0, mac, queue, running) == Poll::Idle);
    assert(mac.stats().rxUnavailable == 1 && !p.reg(0x3160));

    for (unsigned i = 0; i < 65; ++i) p.complete(true, i, 0x30008040);
    p.inject(65, 1514, 0);
    p.complete(true, 66, 0x70000040);
    p.inject(67, 1514, 1);
    stack[0].outgoing = 1;
    assert(Poll::service(0, mac, queue, running) == Poll::Full);
    assert(p.rxTails == tails + 4 && p.reg(0x312c) == uint32_t(p.ring(true) + 64 * 16));
    assert(mac.stats().rxDropped == 64 && !stack[0].received && mac.stats().txPackets == 1);
    p.complete(false, 0, single);
    Poll::service(0, mac, queue, running);
    assert(mac.stats().txCompleted == 1 && stack[0].received == 2);
    assert(mac.stats().rxErrors == 66 && mac.stats().rxDropped == 66 && !queue.drops);
    assert(p.rxTails == tails + 5 && p.reg(0x312c) == uint32_t(p.ring(true) + 68 * 16));
    for (unsigned i = 0; i < 68; ++i) assert(p.load(true, i).flags == owned);
    // A non-aligned batch crosses the end of the ring. The next OWN
    // descriptor ends the short batch and reserves all following slots.
    for (unsigned i = 0; i < 64; ++i) p.inject((68 + i) % slots, 1514, uint8_t(i + 2));
    p.inject(5, 1514, 67);
    assert(Poll::service(0, mac, queue, running) == Poll::Full);
    assert(p.reg(0x312c) == uint32_t(p.ring(true) + 4 * 16));
    assert(Poll::service(0, mac, queue, running) == Poll::Idle);
    assert(p.rxTails == tails + 9 && !(p.load(true, 5).flags & owned));
    p.inject(4, 1514, 66);
    assert(Poll::service(0, mac, queue, running) == Poll::Idle);
    assert(stack[0].received == 68 && p.rxTails == tails + 10);
    assert(p.reg(0x312c) == uint32_t(p.ring(true) + 6 * 16));
    p.reg(0x3160) = 0x1080; // RBU coincident with fatal bus error.
    assert(Poll::service(0, mac, queue, running) == Poll::Idle);
    assert(mac.error() == RadxaQ8BLanMac::DmaFault && mac.stats().rxUnavailable == 2);
    assert(p.gated() && p.rxTails == tails + 10 && mac.stop());
}

void pollFairness() {
    setup();
    Poll poll;
    RadxaQ8BLanMac mac[2];
    Poll::Queue queue[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        assert(ports[i].start(mac[i]));
        ports[i].master = true;
        assert(mac[i].setLink(1000));
    }
    for (unsigned n = 0; n < 16; ++n) {
        unsigned visits = 0;
        const auto load = poll.round(running, [&](unsigned i) {
            assert(i == ((n & 1) ^ visits));
            ++visits;
            for (unsigned j = 0; j < 64; ++j) {
                const unsigned number = n * 64 + j;
                ports[i].inject(number % slots, 1514, uint8_t(number + i));
            }
            return Poll::service(i, mac[i], queue[i], running);
        });
        assert(visits == 2 && stack[0].received == (n + 1) * 64 && stack[1].received == (n + 1) * 64);
        assert(load == ((n + 1) % 8 ? Poll::Full : Poll::Idle));
    }
    // The quieter port's work cannot overwrite the busy port's retry.
    for (unsigned n = 0; n < 2; ++n) {
        assert(poll.round(running, [](unsigned i) { return i ? Poll::Idle : Poll::Full; }) == Poll::Full);
    }
    assert(poll.round(running, [](unsigned) { return Poll::Idle; }) == Poll::Idle);
    assert(poll.round(running, [](unsigned) { return Poll::Active; }) == Poll::Active);
    assert(poll.round(running, [](unsigned) { return Poll::Stop; }) == Poll::Stop);
    assert(mac[0].stop() && mac[1].stop());
}

void pollStop() {
    auto &p = setup();
    Poll poll;
    Poll::Queue queue{};
    RadxaQ8BLanMac mac;
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    for (unsigned i = 0; i < slots; ++i) p.inject(i, 1514, uint8_t(i));
    stack[0].stopAt = 1;
    stack[0].outgoing = 1;
    unsigned visits = 0;
    const auto visit = [&](unsigned i) {
        assert(i == 0);
        ++visits;
        return Poll::service(i, mac, queue, running);
    };
    assert(poll.round(running, visit) == Poll::Stop && visits == 1);
    assert(stack[0].received == 16 && !stack[0].taken && !mac.stats().txPackets);
    assert(p.load(true, 15).flags == owned && !(p.load(true, 16).flags & owned));
    const unsigned reads = p.reads, writes = p.writes;
    assert(poll.round(running, visit) == Poll::Stop && visits == 1);
    assert(p.reads == reads && p.writes == writes);
    p.withholdStop = 0x100;
    const unsigned before = elapsed;
    assert(!mac.stop() && !mac.stop() && elapsed - before == 20000 && p.resets == 1);
    p.withholdStop = 0;
    assert(mac.stop() && p.gated());

    setup();
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    stack[0].outgoing = 1;
    stack[0].stopOnTake = true;
    assert(poll.round(running, visit) == Poll::Stop && visits == 2);
    assert(queue.queued == 64 && !mac.stats().txPackets && mac.stop());
}

void busyTxWithRx() {
    auto &p = setup();
    RadxaQ8BLanMac mac;
    Poll::Queue queue{};
    assert(p.start(mac));
    p.master = true;
    assert(mac.setLink(1000));
    stack[0].outgoing = slots;
    assert(Poll::service(0, mac, queue, running) == Poll::Full);
    assert(mac.stats().txPackets == 64 && !queue.queued);
    Poll::service(0, mac, queue, running);
    assert(mac.stats().txPackets == slots - 1 && queue.queued == 64 && mac.stats().txBusy == 1);
    p.complete(false, 0, single);
    p.inject(0, 1514, 0);
    Poll::service(0, mac, queue, running);
    uint8_t last[64];
    std::memset(last, slots, sizeof last);
    p.checkTx(slots - 1, last, sizeof last);
    assert(!queue.queued && mac.stats().txPackets == slots && stack[0].received == 1);
    elapsed += 5000000;
    p.inject(1, 1514, 1);
    assert(Poll::service(0, mac, queue, running) == Poll::Idle);
    assert(mac.error() == RadxaQ8BLanMac::TxTimeout && mac.stats().txStalled == slots - 1);
    assert(stack[0].received == 1 && mac.stop() && mac.stats().txAborted == slots - 1);
}
} // namespace

int main() {
    arguments();
    configuration();
    masterHandoff();
    txRing();
    txWatchdog();
    rxRing();
    allFrameLengths();
    faults();
    stopRetries();
    simultaneousPorts();
    burstRefill();
    sleepHeadroom();
    rxPressure();
    pollFairness();
    pollStop();
    busyTxWithRx();
    std::puts("PASS Q8B TC9563 dual-port XGMAC polling, DMA gates, rings, FCS, faults and reset");
}
