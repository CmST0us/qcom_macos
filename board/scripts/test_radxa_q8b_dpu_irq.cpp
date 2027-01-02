// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent MDSS0 offsets and W1C model for the SC8280XP INTF6 IRQ pair.
#include "../package/RadxaQ8BDpuIrq.h"
#include <cassert>
#include <cstdio>

namespace {
constexpr uint32_t vsync = 0x20000, underrun = 0x10000, pair = 0x30000;
constexpr uint32_t dp2 = 0x4000, otherEnable = 0x80000400, otherRaw = 0x80000;
constexpr unsigned summary = 0x10, enable = 0x1010, raw = 0x1014, clear = 0x1018;
static_assert(RadxaQ8BDpuIrq::vsync == vsync && RadxaQ8BDpuIrq::underrun == underrun);

struct Change {
    unsigned offset;
    uint32_t value;
};

struct Peer {
    uint32_t top = 0, en = otherEnable, status = otherRaw;
    uint32_t writable = pair;
    bool stuck = false;
    Change badRead = {UINT32_MAX, 0}, afterClear = {};
    Change log[12] = {};
    unsigned writes = 0;

    uint32_t read(unsigned offset) const {
        if (badRead.offset == offset) return badRead.value;
        switch (offset) {
            case 0: case 0x1000: return 0x80000000;
            case 0x180f4: return 0x40;
            case 0x3b000: case 0x3b26c: return 1;
            case 0x3b25c: return 0xf0002;
            case summary: return top;
            case enable: return en;
            case raw: return status;
            default: assert(false); return 0;
        }
    }

    void write(unsigned offset, uint32_t value) {
        assert(writes < sizeof(log) / sizeof(log[0]));
        log[writes++] = {offset, value};
        if (offset == enable) {
            assert(!((en ^ value) & ~pair));
            en = (value & writable) | (en & ~writable);
        } else {
            assert(offset == clear && value && !(value & ~pair));
            if (!stuck) status &= ~value;
            if (afterClear.offset == enable) en = afterClear.value;
            if (afterClear.offset == raw) status |= afterClear.value;
            if (afterClear.offset == summary) top |= afterClear.value;
            afterClear = {};
        }
    }

    void expect(unsigned index, unsigned offset, uint32_t value) const {
        assert(index < writes && log[index].offset == offset && log[index].value == value);
    }
};

void refuseBeforeWrites() {
    const Change invalid[] = {
        {0, 0x70000000}, {0x1000, UINT32_MAX}, {0x180f4, 0x60},
        {0x3b000, 0}, {0x3b000, 2}, {0x3b26c, 0}, {0x3b26c, 2},
        {0x3b26c, UINT32_MAX}, {0x3b25c, 0xf0003},
        {summary, 1}, {summary, dp2}, {summary, UINT32_MAX}, {enable, vsync},
        {enable, underrun}, {enable, pair}, {enable, UINT32_MAX},
        {enable, ~pair}, {raw, UINT32_MAX}, {raw, otherEnable}
    };
    for (auto change : invalid) {
        Peer io;
        RadxaQ8BDpuIrq irq;
        assert(irq.probe(io));
        io.badRead = change;
        assert(!irq.enable(io) && !irq.probe(io));
        assert(!irq.active && !irq.ack(io) && irq.disable(io) && !io.writes);
    }
}

void deliverAndStop() {
    Peer io;
    RadxaQ8BDpuIrq irq;
    io.status |= pair;
    assert(irq.probe(io) && irq.status == (otherRaw | pair) && !io.writes);
    assert(irq.enable(io) && irq.active && !irq.fault && io.writes == 2);
    io.expect(0, clear, pair);
    io.expect(1, enable, otherEnable | pair);
    assert(io.status == otherRaw && io.en == irq.en);
    RadxaQ8BDpuIrq second;
    assert(!second.enable(io) && second.disable(io));
    assert(!irq.enable(io) && irq.active && !irq.ack(io) && io.writes == 2);

    // An edge between the summary read and STATUS belongs to the next IRQ.
    io.status |= vsync;
    assert(!irq.ack(io) && !irq.fault && io.writes == 2);
    io.top = 1;
    assert(irq.ack(io) == vsync && irq.active && !irq.fault);
    assert(irq.top == 1 && irq.status == (otherRaw | vsync) && io.status == otherRaw);
    io.expect(2, clear, vsync);
    io.top = 0;
    assert(!irq.ack(io) && io.writes == 3);

    // Preserve both newly enabled and newly disabled firmware bits.
    io.en = pair | 0x20;
    io.status |= pair;
    assert(irq.disable(io) && !irq.active && !irq.fault);
    io.expect(3, enable, 0x20);
    io.expect(4, clear, pair);
    assert(io.status == otherRaw && io.en == 0x20);
    io.en |= vsync;
    assert(irq.disable(io) && !irq.ack(io) && io.writes == 5 && (io.en & vsync));
}

void preserveOtherSources() {
    // Exercise the reset state and every unrelated TOP0 bit independently.
    for (unsigned i = 0; i <= 32; ++i) {
        const uint32_t bit = i == 32 ? 0 : 1u << i;
        if (bit & pair) continue;
        Peer io;
        RadxaQ8BDpuIrq irq;
        io.en = bit;
        io.status = 0;
        assert(irq.enable(io) && io.en == (bit | pair));
        io.en = pair;
        io.status = bit | vsync;
        io.top = 1;
        assert(irq.ack(io) == vsync && !irq.fault && io.status == bit);
        io.expect(2, clear, vsync);
        assert(irq.disable(io) && !io.en && io.status == bit);
    }
}

void rejectFailedArm() {
    Peer io;
    RadxaQ8BDpuIrq irq;
    io.status |= vsync;
    io.stuck = true;
    assert(!irq.enable(io) && irq.fault && !irq.active && io.writes == 1);
    io.stuck = false;
    io.afterClear = {summary, dp2};
    assert(!irq.enable(io) && io.writes == 2);
    io.top = 0;
    io.afterClear = {enable, otherEnable | underrun};
    assert(!irq.enable(io) && irq.disable(io) && io.writes == 3 && (io.en & underrun));
    io.en = otherEnable;
    io.writable = vsync;
    assert(!irq.enable(io) && irq.fault && !irq.active && io.en == otherEnable);
    io.expect(4, enable, otherEnable | pair);
    io.expect(5, enable, otherEnable);
    io.writable = pair;
    io.afterClear = {enable, 0x20};
    assert(irq.enable(io) && !irq.fault && io.en == (0x20 | pair));
    assert(irq.disable(io) && io.en == 0x20);
}

void maskOnFault() {
    struct Event {
        uint32_t top, rawBits, enabled, result;
    };
    const Event cases[] = {
        {1, underrun, pair, underrun}, {1, pair, pair, pair},
        {dp2, vsync, pair, 0}, {dp2 | 1, vsync, pair, vsync},
        {1, otherEnable, pair, 0}, {1, otherEnable | vsync, pair, vsync},
        {1, 0, pair, 0}, {1, vsync, underrun, 0},
        {UINT32_MAX, vsync, pair, 0}, {1, UINT32_MAX, pair, 0}
    };
    for (auto event : cases) {
        Peer io;
        RadxaQ8BDpuIrq irq;
        assert(irq.enable(io));
        io.top = event.top;
        io.status |= event.rawBits;
        io.en = otherEnable | event.enabled;
        assert(irq.ack(io) == event.result && irq.fault && !irq.active);
        assert(io.en == otherEnable && io.status == (irq.status & ~event.result));
        if (event.result) io.expect(2, clear, event.result);
        io.expect(io.writes - 1, enable, otherEnable);
        assert(irq.disable(io) && !irq.ack(io) && io.writes == (event.result ? 4u : 3u));
    }
}

void handleLateAndStuckEvents() {
    Peer io;
    RadxaQ8BDpuIrq irq;
    assert(irq.enable(io));
    io.top = 1;
    io.status |= vsync;
    io.afterClear = {raw, underrun};
    assert(irq.ack(io) == vsync && !irq.fault && io.status == (otherRaw | underrun));
    assert(irq.ack(io) == underrun && irq.fault && !irq.active);
    io.expect(2, clear, vsync);
    io.expect(3, clear, underrun);
    io.top = 0;
    assert(irq.enable(io) && !irq.fault);
    io.top = 1;
    io.status |= vsync;
    io.stuck = true;
    assert(!irq.ack(io) && irq.fault && !irq.active && io.en == otherEnable);
    assert(io.status == (otherRaw | vsync));
}

void retryMask() {
    Peer io;
    RadxaQ8BDpuIrq irq;
    assert(irq.enable(io));
    io.top = 1;
    io.status |= vsync;
    io.badRead = {enable, UINT32_MAX};
    assert(!irq.ack(io) && irq.fault && !irq.active);
    assert(!irq.disable(io) && !irq.enable(io) && io.writes == 2);
    io.badRead = {UINT32_MAX, 0};
    io.writable = underrun;
    assert(!irq.disable(io) && io.en == (otherEnable | vsync) && io.writes == 4);
    io.expect(3, clear, underrun);
    // The released source has a new owner by the time shutdown retries.
    io.en |= underrun;
    io.status |= underrun;
    io.writable = pair;
    assert(irq.disable(io) && io.en == (otherEnable | underrun));
    io.expect(4, enable, otherEnable | underrun);
    io.expect(5, clear, vsync);
    assert(io.status == (otherRaw | underrun) && !irq.enable(io));
    assert(irq.disable(io) && !irq.ack(io) && io.writes == 6);
}

void stopWithLostOwnership() {
    Peer io;
    RadxaQ8BDpuIrq irq;
    assert(irq.enable(io));
    io.en &= ~vsync;
    io.status |= pair;
    assert(irq.disable(io) && !irq.active && io.en == otherEnable);
    io.expect(3, clear, underrun);
    assert(io.status == (otherRaw | vsync) && io.writes == 4);
}
} // namespace

int main() {
    refuseBeforeWrites();
    deliverAndStop();
    preserveOtherSources();
    rejectFailedArm();
    maskOnFault();
    handleLateAndStuckEvents();
    retryMask();
    stopWithLostOwnership();
    std::puts("PASS Q8B INTF6 IRQ ownership, W1C, VSync, underrun, mask and retry");
}
