// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host register model. Addresses are keys, never hardware pointers.
#include "../package/RadxaQ8BLanLink.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>

namespace {
constexpr uint64_t clocks = 0x100000, split = 0x1fca044, tlmm = 0xf100000;
constexpr uint64_t port = 0x1c10000, qmp = 0x1c14000, root = 0x34000000;
constexpr uint64_t snoopReg = port + 0x3d4;
constexpr uintptr_t mapped = 0x123480000ull;
constexpr uint32_t off = 0x80000000;
constexpr uint64_t pin(unsigned n) { return tlmm + n * 4096; }

struct Model {
    std::map<uint64_t, uint32_t> regs;
    uint64_t badMap, dropped;
    unsigned maps, reads, writes, portReads, phyReads, rootReads, calibration, gpioWrites;
    unsigned elapsed, released, linked, rail09, rail18, oscillator;
    bool stuckUpdate, noPower, noPll, noLink, loseClock, loseClockBeforeRelease, loseSnoop, reenter;

    uint32_t &operator[](uint64_t addr) { return regs[addr]; }

    bool highPin(unsigned n) {
        return (regs[pin(n)] & 0x23c) == 0x200 && (regs[pin(n) + 4] & 2);
    }

    void checkAccess(uint64_t addr) {
        if (addr >= clocks && addr < clocks + 0xc0000) return;
        if (addr == split) return;
        if (addr >= tlmm && addr < tlmm + 0x300000) {
            const unsigned n = (addr - tlmm) / 4096;
            assert(n == 108 || n == 148 || n == 150 || n == 151 || n == 160 || n == 161);
            assert((addr & 4095) <= 4);
            return;
        }
        assert(!(regs[split] & 2));
        assert(regs[clocks + 0xa0004] != UINT32_MAX && (regs[clocks + 0xa0004] & off));
        assert(!((regs[clocks + 0xa0000] | regs[clocks + 0xa00f0]) & 1));
        for (unsigned cbcr : {0xa0028, 0xa0024, 0xa001c, 0xa0014, 0xa0010})
            assert(!(regs[clocks + cbcr] & off));
        if (addr >= port && addr < port + 0x3000) {
            assert(addr <= port + 0x1000);
            ++portReads;
            return;
        }
        assert(!(regs[clocks + 0xa00e0] & 1));
        assert(!((regs[clocks + 0x8c038] | regs[clocks + 0xa0040]) & off));
        if (addr >= qmp && addr < qmp + 0x2000) {
            assert(addr < qmp + 0x1a00);
            ++phyReads;
            return;
        }
        // No downstream access, including the first iATU register.
        assert(addr >= root && addr < root + 0xf1d);
        assert(!((regs[clocks + 0xa0030] | regs[clocks + 0xa0038]) & off));
        assert(!(regs[clocks + 0xa00fc] & 1) && !(regs[clocks + 0xa005c] & 3));
        assert(regs[port + 0x350] == root && !regs[port + 0x354]);
        assert(regs[port + 0x634] == root + 0x1000 && !regs[port + 0x638]);
        assert(!(regs[port] & (1u << 26)) && !(regs[port + 0x1b0] & 0x800));
        assert((regs[port + 0x1000] & 15) == 4 && !(regs[port + 0x40] & 1));
        assert((regs[qmp + 0x240] & regs[qmp + 0x244] & 3) == 3);
        assert(!(regs[qmp + 0x200] & 1) && !(regs[qmp + 0x214] & 0x40));
        ++rootReads;
    }

    void writeClock(unsigned offset, uint32_t value) {
        uint32_t &old = regs[clocks + offset];
        uint32_t mask = 0;
        switch (offset) {
            case 0x52128:
                mask = 1u << 4;
                if (!noPower) regs[clocks + 0xa0004] |= off;
                break;
            case 0xa0004: mask = 1u << 11; break;
            case 0x52010:
                mask = 0x3f800000;
                if (value & (1u << 23)) regs[clocks + 0xa0010] = 1;
                if (value & (1u << 24)) regs[clocks + 0xa0014] = 1;
                if (value & (1u << 25)) regs[clocks + 0xa001c] = 1;
                if (value & (1u << 26)) regs[clocks + 0xa0024] = 1;
                if (value & (1u << 27)) regs[clocks + 0xa0028] = 1;
                if (value & (1u << 28)) regs[clocks + 0xa0030] = 1;
                if (value & (1u << 29)) regs[clocks + 0xa0040] = 1;
                break;
            case 0x52018:
                mask = 1u << 24;
                if (value & mask) regs[clocks + 0xa0038] = 1;
                break;
            case 0x8c038:
                assert((value & 1) && !((value ^ old) & ~1u));
                old = value & ~off;
                return;
            case 0xa0044: case 0xa0064:
                mask = 3;
                if (!stuckUpdate) value &= ~1u;
                break;
            case 0xa005c: mask = 3; break;
            case 0xa0048: case 0xa0068: mask = 0x10371f; break;
            case 0xa0000:
                mask = 1;
                if (value & 1) {
                    assert(!highPin(151) && (regs[pin(151)] & 0x200));
                    regs[port] = (regs[port] & 0x80000000) | 0x2000361c;
                    regs[port + 0x1b0] = 0;
                    regs[port + 0x40] = 1;
                    regs[root + 0x80] = 0;
                }
                break;
            case 0xa00e0:
                mask = 1;
                if (value & 1) {
                    regs[qmp + 0x200] = 1;
                    regs[qmp + 0x214] = 0x40;
                    regs[qmp + 0x240] = regs[qmp + 0x244] = 0;
                }
                break;
            case 0xa00f0: case 0xa00fc: mask = 1; break;
            default: assert(false);
        }
        // No changes to PCIe4, PCIe3b or any unrelated vote or clock.
        assert(!((old ^ value) & ~mask));
        old = value;
    }

    void writePin(uint64_t addr, uint32_t value) {
        const unsigned n = (addr - tlmm) / 4096;
        const uint32_t mask = (addr & 4) ? 2 : 0x3ff;
        assert(!((regs[addr] ^ value) & ~mask));
        ++gpioWrites;
        regs[addr] = value;
        if (!highPin(n)) return;
        switch (n) {
            case 160:
                assert(!highPin(108) && !highPin(151));
                rail09 = elapsed;
                break;
            case 161:
                assert(highPin(160) && elapsed >= rail09 + 1000);
                rail18 = elapsed;
                break;
            case 108:
                assert(highPin(160) && highPin(161) && elapsed >= rail18 + 50000);
                oscillator = elapsed;
                break;
            case 151:
                assert(highPin(108) && elapsed >= 100000);
                assert((regs[snoopReg] & 0xa) == 0xa);
                if (oscillator) assert(elapsed >= oscillator + 110000);
                assert((regs[qmp + 0x244] & 3) == 3 && !(regs[qmp + 0x214] & 0x40));
                released = elapsed;
                break;
            default: assert(false);
        }
    }

    void write(uint64_t addr, uint32_t value, bool half = false) {
        checkAccess(addr);
        ++writes;
        if (addr == dropped) return;
        assert(half == (addr == root + 0xa0));
        if (addr >= clocks && addr < clocks + 0xc0000) return writeClock(addr - clocks, value);
        if (addr >= tlmm && addr < tlmm + 0x300000) return writePin(addr, value);
        if (addr >= qmp && addr < qmp + 0x2000) {
            if (addr == qmp + 0x244 && !noPll) regs[qmp + 0x214] = 0;
            if (addr != qmp + 0x200 && addr != qmp + 0x240 && addr != qmp + 0x244) {
                assert(regs[clocks + 0xa00fc] & 1);
                assert(value <= 255);
                ++calibration;
            }
        } else if (addr >= port && addr < port + 0x3000) {
            if (addr == port + 0x1b0 && (value & 0x100)) {
                assert(highPin(151) && released && elapsed >= released + 1000);
                assert((regs[root + 0x7c] & 0x7ff) == 0x23 && !(regs[root + 0x8bc] & 1));
                if (!noLink) {
                    value |= 0x11;
                    regs[root + 0x80] = 0x3023004a;
                    linked = elapsed;
                }
            }
        } else {
            switch (addr - root) {
                case 0xa0:
                    assert(regs[root + 0x8bc] & 1);
                    value |= regs[addr] & 0xffff0000;
                    break;
                case 0x7c: case 0x710: assert(regs[root + 0x8bc] & 1); break;
                case 0x8bc: case 0x80c: case 0x890: case 0x8a8: case 0x8ac: break;
                default: assert(false);
            }
        }
        regs[addr] = value;
    }
} model;

struct Window {
    uint64_t base;
    unsigned bytes;
    uintptr_t va;

    bool open(uint64_t addr, unsigned length) {
        if (va) return base == addr && bytes == length;
        if (model.badMap == addr) return false;
        ++model.maps;
        base = addr;
        bytes = length;
        va = addr == root ? mapped : addr;
        return true;
    }
    uint32_t read(unsigned offset) const {
        assert(va && !(offset & 3) && offset + 4 <= bytes);
        ++model.reads;
        model.checkAccess(base + offset);
        return model[base + offset];
    }
    void write(unsigned offset, uint32_t value) {
        assert(va && !(offset & 3) && offset + 4 <= bytes);
        model.write(base + offset, value);
    }
    void write16(unsigned offset, uint16_t value) {
        assert(va && !(offset & 1) && offset + 2 <= bytes);
        model.write(base + offset, value, true);
    }
};

void IOLog(const char *fmt, ...) { assert(std::strncmp(fmt, "[q8b-lan-link] ", 15) == 0); }
void IODelay(unsigned us) { model.elapsed += us; }
void IOSleep(unsigned ms) {
    model.elapsed += ms * 1000;
    if (model.reenter) {
        model.reenter = false;
        assert(!radxa_q8b_lan_link_up() && !radxa_q8b_lan_link_start());
    }
    if (model.linked && model.loseClock) model[clocks + 0xa0028] = off;
    if (model.linked && model.loseSnoop) model[snoopReg] &= ~8u;
    if (ms == 100 && !model.released && model.loseClockBeforeRelease)
        model[clocks + 0xa0024] = off;
}
}

#ifndef RADXA_Q8B_PCIE_TEST
#define RADXA_Q8B_PCIE_TEST
#endif
#include "../package/RadxaQ8BLanLink.cpp"

namespace {
void setup(bool cold = false) {
    model = {};
    gcc = tcsr = parf = phy = dbi = resetBank = portBank = powerBank = {};
    ready = retryTraining = false;
    model[split] = 1; // 2a/2b may be combined, 3a/3b are split
    model[clocks + 0x52128] = cold ? 0x7f : 0x6f;
    model[clocks + 0x52010] = cold ? 0x80481234 : 0xbfc81234;
    model[clocks + 0x52018] = cold ? 0x80012000 : 0x81012000;
    model[clocks + 0x6b1b8] = 0xa0000001;
    model[clocks + 0xbf13c] = 0x80000002;
    model[clocks + 0xa602c] = 0x80000003;
    model[clocks + 0xa0004] = cold ? 0 : off;
    for (unsigned cbcr : {0xa0010, 0xa0014, 0xa001c, 0xa0024, 0xa0028, 0xa0030, 0xa0038, 0xa0040, 0x8c038})
        model[clocks + cbcr] = cold ? off : 1;
    model[root] = 0x010e17cb;
    model[root + 0x0c] = 0x10000;
    model[root + 0x70] = 0x01420010;
    model[root + 0x7c] = 0xc43;
    model[root + 0x710] = 0x70080;
    model[root + 0xa0] = 0x70000042;
    model[root + 0x890] = 0x03000201;
    model[root + 0x8a8] = 0x81ffff1f;
    if (cold) {
        model[qmp + 0x200] = 1;
        model[qmp + 0x214] = 0x40;
        return;
    }
    model[port + 0x1000] = 4;
    model[port + 0x350] = root;
    model[port + 0x634] = root + 0x1000;
    model[port + 0x35c] = off;
    model[port + 0x1b0] = 0x111;
    model[qmp + 0x244] = model[qmp + 0x240] = 3;
    model[root + 0x80] = 0x3023004a;
}

void ecamHandoff(bool blocked) {
    setup();
    model[port] = blocked ? 0x6400361c : 0x6000361c;
    model[port + 0x350] = 0x80000000;
    model[port + 0x634] = 0x80001000;
    model[port + 0x354] = model[port + 0x638] = 4;
    model[port + 0x35c] = 0x200;
}

void trial168() {
    ecamHandoff(true);
    model[clocks + 0xa0004] = 0xf822f001;
    model[clocks + 0x52010] = 0x3fc0022f;
    model[clocks + 0xa0028] = 0x220;
    model[clocks + 0xa0024] = 8;
    model[clocks + 0xa001c] = 0x220;
    model[clocks + 0xa0014] = 0x228;
    model[clocks + 0xa0010] = 0;
    model[port + 0x1b0] = 0x114; // LTSSM enabled, DW_PCIE_LTSSM_L1_IDLE
    model[port] = 0xe400361c;
}

void handoff() {
    setup();
    model[snoopReg] = 0xa; // Firmware already enabled both overrides.
    assert(!radxa_q8b_lan_link_up() && !model.reads);
    assert(radxa_q8b_lan_link_start() == mapped && radxa_q8b_lan_link_up());
    assert(dbi.base == root && dbi.bytes == 0x2000 && !model.writes && !model.elapsed);
    assert(!resetBank.va && !portBank.va && !powerBank.va);
    const unsigned maps = model.maps;
    assert(radxa_q8b_lan_link_start() == mapped && model.maps == maps && !model.writes);
    for (uint32_t status : {0u, 0x20200000u, 0x20240000u, 0x20030000u, 0x20330000u,
                            0x20430000u, 0x28230000u, 0x00230000u, UINT32_MAX}) {
        model[root + 0x80] = status;
        assert(!radxa_q8b_lan_link_up() && !radxa_q8b_lan_link_start());
    }
    model[root + 0x80] = 0x20110000;
    assert(radxa_q8b_lan_link_up());
    for (uint32_t state : {0u, 0x11u, 0x100u, 0x112u, 0x114u, 0x911u, UINT32_MAX}) {
        model[port + 0x1b0] = state;
        assert(!radxa_q8b_lan_link_up());
    }
    model[port + 0x1b0] = 0x111;
    for (uint64_t addr : {clocks + 0xa0004, clocks + 0xa0000, clocks + 0xa00f0, clocks + 0xbf13c,
                          clocks + 0x8c038, clocks + 0xa0038, clocks + 0xa00e0, clocks + 0xa00fc,
                          port + 0x354, port + 0x638, qmp + 0x214, root}) {
        const uint32_t old = model[addr];
        model[addr] = UINT32_MAX;
        assert(!radxa_q8b_lan_link_up() && !radxa_q8b_lan_link_start());
        model[addr] = old;
    }
    assert(radxa_q8b_lan_link_up() && !model.writes && !model.elapsed);

    setup();
    model[port + 0x350] = 0;
    model[port + 0x634] = 0x1000;
    assert(radxa_q8b_lan_link_start() == mapped && !model.gpioWrites && !model.calibration);
    assert(model[snoopReg] == 0xa);
    ecamHandoff(false);
    assert(radxa_q8b_lan_link_start() == mapped && !model.gpioWrites && !model.elapsed);
    assert(model[snoopReg] == 0xa);
    assert(!model[port + 0x354] && !model[port + 0x638] && model[port + 0x35c] == off);
    ecamHandoff(true);
    for (unsigned n : {108, 160, 161}) {
        model[pin(n)] = 0x200;
        model[pin(n) + 4] = 2;
    }
    assert(radxa_q8b_lan_link_start() == mapped && !model.calibration && model.linked);
    assert(!model.oscillator && !model.rail09 && !model.rail18);
    trial168();
    assert(radxa_q8b_lan_link_start() == mapped && radxa_q8b_lan_link_up());
    assert(model[snoopReg] == 0xa);
    assert(model.linked && !model.calibration && model[port + 0x1b0] == 0x111);
    assert(model[port] == 0x8000361c && model[clocks + 0x52010] == 0x3fc0022f);
    assert(model[port + 0x350] == root && !model[port + 0x354]);
    assert(model[port + 0x634] == root + 0x1000 && !model[port + 0x638]);
}

void snoopOverride() {
    for (uint32_t bits : {0u, 2u, 8u, 0xau}) {
        setup();
        model[snoopReg] = 0x50000041 | bits;
        assert(radxa_q8b_lan_link_start() == mapped && radxa_q8b_lan_link_up());
        assert(model[snoopReg] == 0x5000004b && model.writes == unsigned(bits != 0xa));
        assert(!model.gpioWrites && !model.elapsed && !model.calibration);
        const unsigned writes = model.writes;
        for (uint32_t bad : {0x50000043u, 0x50000049u, UINT32_MAX}) {
            model[snoopReg] = bad;
            assert(!radxa_q8b_lan_link_up() && !radxa_q8b_lan_link_start());
            assert(model.writes == writes); // A live probe must never repair an active DMA path.
        }
    }
    setup();
    model[snoopReg] = UINT32_MAX;
    assert(!radxa_q8b_lan_link_start() && !radxa_q8b_lan_link_up() && !model.writes);
    setup();
    model[snoopReg] = 2;
    model.dropped = snoopReg;
    assert(!radxa_q8b_lan_link_start() && !radxa_q8b_lan_link_up() && model.writes == 1);
    model.dropped = 0;
    assert(radxa_q8b_lan_link_start() == mapped && model[snoopReg] == 0xa);
    ecamHandoff(false);
    model.dropped = snoopReg;
    assert(!radxa_q8b_lan_link_start() && !radxa_q8b_lan_link_up() && !model.gpioWrites);
    assert(model[port + 0x350] == 0x80000000 && model[port + 0x354] == 4);
    assert(model[port + 0x634] == 0x80001000 && model[port + 0x638] == 4);
    assert(model[port + 0x35c] == 0x200);
    setup(true);
    model.loseSnoop = true;
    assert(!radxa_q8b_lan_link_start() && model.linked && !radxa_q8b_lan_link_up());
    assert(!model.highPin(151) && !(model[port + 0x1b0] & 0x100));
}

void coldBoot() {
    setup(true);
    model.reenter = true;
    assert(radxa_q8b_lan_link_start() == mapped && !model.reenter && radxa_q8b_lan_link_up());
    assert(model[clocks + 0x52010] == 0xbfc81234 && model[clocks + 0x52018] == 0x81012000);
    assert(model[clocks + 0x52128] == 0x6f && model[clocks + 0xa0068] == 1);
    assert(model[clocks + 0xa0048] == 0x605 && model[split] == 1);
    assert(model[pin(150)] == 7 && model[pin(148)] == 3 && model.highPin(151));
    assert(model.rail09 && model.rail18 && model.oscillator && model.linked);
    assert(model.elapsed >= model.linked + 100000);
    assert(model.calibration == 94 && model[qmp + 0x44] == 0x14);
    assert(model[qmp + 0xee4] == 2 && model[qmp + 0x16e4] == 4);
    for (unsigned delta : {0u, 0x800u}) {
        assert(model[qmp + delta + 0xe84] == 0xd5 && model[qmp + delta + 0xe3c] == 0x11);
        assert(model[qmp + delta + 0x1168] == 0x34 && model[qmp + delta + 0x11a4] == 0x38);
    }
    assert(model[qmp + 0x388] == 0x88 && model[qmp + 0x3e4] == 0x0f);
    assert(model[qmp + 0x60c] == 0x1d && model[qmp + 0x614] == 7);
    assert(model[root + 0x710] == 0x30020 && model[root + 0x80c] == 0x20100);
    assert(model[root + 0x7c] == 0x823 && model[root + 0xa0] == 0x70000043);
    assert(model[root + 0x890] == 0x200 && model[root + 0x8a8] == 0x80000000);
    assert(model[root + 0x8ac] == 0x155a1 && !model[root + 0x8bc]);
    assert(model[snoopReg] == 0xa);
    setup(true);
    model[clocks + 0xa0000] = model[clocks + 0xa00f0] = 1;
    model[clocks + 0xa00e0] = model[clocks + 0xa00fc] = 1;
    assert(radxa_q8b_lan_link_start() == mapped && model.calibration == 94);
}

void failures() {
    setup();
    model.badMap = root;
    assert(!radxa_q8b_lan_link_start() && !model.writes && !model.reads);
    model.badMap = 0;
    assert(radxa_q8b_lan_link_start() == mapped && model.maps == 5);
    for (uint64_t addr : {split, clocks + 0xa0004, clocks + 0xa0000, clocks + 0xa00f0,
                          clocks + 0xbf13c, port, port + 0x1b0, port + 0x350, port + 0x638, port + 0x35c,
                          qmp + 0x240, qmp + 0x244, qmp + 0x214}) {
        setup();
        model[addr] = UINT32_MAX;
        assert(!radxa_q8b_lan_link_start() && !model.writes && !model.rootReads);
    }
    setup(true);
    model[split] = 2;
    assert(!radxa_q8b_lan_link_start() && !model.writes && !model.portReads);
    setup();
    model[clocks + 0x52018] = 0;
    assert(!radxa_q8b_lan_link_start() && !model.portReads && !model.writes);
    ecamHandoff(true);
    model[port + 0x354] = 5;
    assert(!radxa_q8b_lan_link_start() && !model.rootReads && !model.writes);
    for (uint32_t state : {0x115u, 0x142u, 0x914u}) {
        trial168();
        model[port + 0x1b0] = state;
        assert(!radxa_q8b_lan_link_start() && !model.rootReads && !model.writes);
    }
    trial168();
    model[port] ^= 1u << 30;
    assert(!radxa_q8b_lan_link_start() && !model.rootReads && !model.writes);
    ecamHandoff(false);
    model.dropped = port + 0x638;
    assert(!radxa_q8b_lan_link_start() && !model.rootReads);
    assert(model[port + 0x350] == 0x80000000 && model[port + 0x354] == 4);
    assert(model[port + 0x634] == 0x80001000 && model[port + 0x638] == 4);
    assert(model[port + 0x35c] == 0x200);
    model.dropped = 0;
    assert(radxa_q8b_lan_link_start() == mapped && !model.calibration);
    for (uint64_t addr : {root, root + 0x0c, root + 0x70}) {
        setup();
        model[addr] = 0;
        assert(!radxa_q8b_lan_link_start() && !model.writes && !radxa_q8b_lan_link_up());
    }
    setup(true);
    model.noPower = true;
    assert(!radxa_q8b_lan_link_start() && !model.portReads && model.elapsed == 2000);
    setup(true);
    model.stuckUpdate = true;
    assert(!radxa_q8b_lan_link_start() && !(model[clocks + 0xa0064] & 2) && !model.phyReads);
    for (unsigned n : {108, 148, 150, 151, 160, 161}) {
        setup(true);
        model[pin(n)] = n == 108 ? 0x800 : 0x08;
        assert(!radxa_q8b_lan_link_start() && !model.gpioWrites && !model.phyReads);
    }
    for (uint64_t addr : {clocks + 0x52010, clocks + 0x8c038, clocks + 0x52018,
                          port + 0x350, port + 0x634, port + 0x35c, snoopReg, qmp + 0x244, pin(161) + 4}) {
        setup(true);
        model.dropped = addr;
        assert(!radxa_q8b_lan_link_start() && !model.rootReads && !model.released);
    }
    setup(true);
    model.noPll = true;
    assert(!radxa_q8b_lan_link_start() && !model.rootReads && !model.released && model.elapsed < 20000);
    model.noPll = false;
    assert(radxa_q8b_lan_link_start() == mapped && model.calibration == 2 * 94);
    setup(true);
    model.dropped = root + 0xa0;
    assert(!radxa_q8b_lan_link_start() && !model[root + 0x8bc] && !model.released);
    setup(true);
    model.noLink = true;
    assert(!radxa_q8b_lan_link_start() && !radxa_q8b_lan_link_up() && !model.highPin(151));
    assert(!(model[port + 0x1b0] & 0x100) && model.elapsed < 1200000);
    model.noLink = false;
    assert(radxa_q8b_lan_link_start() == mapped && model.calibration == 94);
    setup(true);
    model.loseClockBeforeRelease = true;
    assert(!radxa_q8b_lan_link_start() && !model.released && !model.highPin(151));
    setup(true);
    model.loseClock = true;
    assert(!radxa_q8b_lan_link_start() && !model.highPin(151) && !radxa_q8b_lan_link_up());
    model.loseClock = false;
    model[clocks + 0xa0028] = 1;
    assert(radxa_q8b_lan_link_start() == mapped && model.highPin(151) && radxa_q8b_lan_link_up());
}
}

int main() {
    snoopOverride();
    handoff();
    coldBoot();
    failures();
    std::puts("PASS Q8B PCIe3a handoff, snoop overrides, Gen3 x2 QMP, reset sequencing and live guards");
}
