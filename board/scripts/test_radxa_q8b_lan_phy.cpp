// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone host test. Model the two BAR4 windows, both MDIO buses and
// indirect PCS pages. No IOKit, PCI hardware or real-time waits.
#include "../package/RadxaQ8BLanPhy.h"
#include <cassert>
#include <cstdio>
#include <map>

namespace {
constexpr uintptr_t bars[] = {0x100000000ull, 0x100200000ull};
constexpr uint32_t maskReset = 0xc0000080, done = 0x200000;
constexpr unsigned pinDir = 0x1208, pinOut = 0x1210;
unsigned now;

struct Lane {
    std::map<unsigned, uint16_t> mmd{{0x10015, 1}, {0x38007, 0x4000}};
    std::map<unsigned, uint16_t> pcs{{0x30008, 1}};
    uint16_t regs[32] = {0x1000, 0x7809, 0x004d, 0xd101, 0xde1, 0, 0, 0, 0, 0x300};
    uint16_t fifo = 0x9811;
    unsigned page = 0, addr = 0, mode = 0xffffffff, data = 0, mmdReg = 0;
    unsigned ready = 0, released = 0, asserted = 0, phyReady = 0, pcsReady = 0;
    unsigned pcsResets = 0, tuning = 0, pmaWrites = 0, fifoWrites = 0, mdioOps = 0;
    unsigned pcsWrites = 0, latched = 0;
    bool noPma = false, noPcs = false, noPhy = false, busy = false, noFifo = false;
    bool restarting = false, dropFifoWrite = false;

    uint16_t &reg(unsigned index) {
        if (index == 14 && (regs[13] & 0x4000))
            return mmd[((regs[13] & 31u) << 16) | mmdReg];
        if (index == 30) return mmd[0x80000000u | regs[29]];
        return regs[index];
    }

    void command(uint32_t cmd) {
        assert(released && now >= released + 70000 && now >= ready);
        assert(!(data & 0x400000));
        ++mdioOps;
        const unsigned pa = (addr >> 16) & 31;
        const unsigned op = cmd >> 16;
        const uint16_t bits = cmd & 0xffff;
        if (pa == 29) {
            assert(!(mode & (1u << 29)) && addr == 0x3d9072);
            if (op == 0x43) data = noFifo ? 0xffff : fifo;
            else {
                assert(op == 0x41 && !((bits ^ fifo) & ~0x800));
                ++fifoWrites;
                if (!dropFifoWrite) fifo = bits;
                data = bits;
            }
        } else {
            assert(pa == 28 && (mode & (1u << 28)) && (addr & ~31u) == 0x1c0000);
            const unsigned index = addr & 31;
            if (op == 0x43) {
                if (index == 0 && !noPhy && now >= phyReady) {
                    regs[0] &= ~0x8000;
                    if (!restarting) regs[0] &= ~0x0200;
                }
                data = reg(index);
                if (index == 1 && latched) {
                    --latched;
                    data &= ~4u;
                }
            } else {
                assert(op == 0x45);
                if (index == 0 && (bits & 0x8000)) phyReady = now + 8500;
                if (index == 14 && !(regs[13] & 0x4000)) mmdReg = bits;
                reg(index) = bits;
                data = bits;
            }
        }
        data |= 0x400000;
        ready = now + 30;
    }

    void setSpeed(unsigned code) {
        regs[1] = 0x782d;
        // Legacy speed bits [15:14] intentionally disagree with [9:7].
        regs[17] = 0xe800 | (code << 7);
    }

    void pma(unsigned off, uint32_t value) {
        if (off == 0x1b8) {
            assert(value == 0);
            pmaWrites = 0;
        } else {
            const unsigned i = pmaWrites / 3;
            assert(i < 5);
            switch (pmaWrites % 3) {
                case 0: assert(off == 0x1080 + 20 * i && !value); break;
                case 1: assert(off == 0x1090 + 20 * i && !value); break;
                case 2: assert(off == 0x1888 + 8 * i && value == 0x1ef04); break;
            }
            ++pmaWrites;
        }
    }
};

struct Model {
    Lane lane[2];
    uint32_t clk[2] = {0x67012011, 0x60000008}, rst[2] = {0x200, 0x400};
    uint32_t ctl[2] = {0x480, 0x4c0}, irq[2] = {7, 3};
    uint32_t dir = UINT32_MAX, out = 0x100f;
    unsigned writes = 0;
    uintptr_t missing = 0, stuck = 0;

    uint32_t io(uintptr_t addr, bool write, uint32_t value = 0) {
        assert(!(addr & 3) && addr >= bars[0] && now < 10000000);
        if (!write && addr == missing) return UINT32_MAX;
        if (write) {
            ++writes;
            if (addr == stuck) return 0;
        }
        const unsigned pf = addr >= bars[1];
        unsigned off = addr - bars[pf];
        if (!pf && !off && !write) return 0x95630001;
        if (!pf && (off == pinDir || off == pinOut)) {
            uint32_t &word = off == pinDir ? dir : out;
            const unsigned change = word ^ value;
            if (!write) return word;
            assert(change == 0 || change == 1 || change == 2);
            word = value;
            if (!change) return word;
            Lane &phy = lane[change - 1];
            if (off == pinDir) assert(!(out & change));
            if (!(dir & change)) {
                if (out & change) {
                    assert(now >= phy.asserted + 11000);
                    phy.released = now;
                } else phy.asserted = now;
            }
            return word;
        }
        if (!pf && off >= 0x1004 && off <= 0x1010) {
            const unsigned id = off >= 0x100c;
            const bool reset = !(off & 4);
            uint32_t &word = reset ? rst[id] : clk[id];
            if (!write) return word;
            const uint32_t delta = word ^ value;
            const uint32_t sharedMask = id ? 0 : (reset ? 0x50013 : 0x7052011);
            const uint32_t localMask = reset ? maskReset : (id ? 0xe000c080 : 0xe0004080);
            assert(!(delta & ~(sharedMask | localMask)));
            // A running sibling allows enabling MSIGEN, never gating or
            // resetting it. Other shared blocks require both ports idle.
            const bool releaseMsi = delta == 0x40000 && bool(value & 0x40000) != reset;
            if ((delta & sharedMask) && !releaseMsi) {
                for (unsigned k = 0; k < 2; ++k)
                    assert(!(clk[k] & 0x80000000) || (rst[k] & 0x80));
            }
            if (reset && (delta & 0x40000000)) {
                if (value & 0x40000000) ctl[id] &= ~done;
                else {
                    assert(lane[id].pmaWrites == 15 && !(value & 0x80));
                    ++lane[id].tuning;
                    if (!lane[id].noPma) ctl[id] |= done;
                }
            }
            if (reset && (delta & 0x80000000) && !(value & 0x80000000))
                assert(ctl[id] & done);
            return word = value;
        }
        if (off == 0x1070 + 4 * pf) {
            if (write) {
                assert(!((value ^ ctl[pf]) & ~0x17f));
                ctl[pf] = value;
            }
            return ctl[pf];
        }
        if (off == 0xf000 + 0x100 * pf) {
            assert((clk[0] & 0x40000) && !(rst[0] & 0x40000));
            if (write) irq[pf] = value;
            return irq[pf];
        }
        assert(off >= 0x40000 + pf * 0x8000);
        off -= 0x40000 + pf * 0x8000;
        const uint32_t required = pf ? 0x8000c080 : 0x80004080;
        assert((clk[pf] & required) == required && !(rst[pf] & 0x80));
        Lane &phy = lane[pf];
        if (off >= 0x4000) {
            assert(write && (rst[pf] & 0x40000000));
            phy.pma(off - 0x4000, value);
            return 0;
        }
        assert(!(rst[pf] & maskReset) && (ctl[pf] & done));
        if (off >= 0x3a00 && off < 0x3e00) {
            if (off == 0x3dfc) {
                assert(write && (value == 0x300 || value == 0x1f00 || value == 0x1f80));
                return phy.page = value;
            }
            const unsigned key = phy.page << 8 | ((off - 0x3a00) >> 2);
            uint16_t &reg = phy.pcs[key];
            if (write) {
                ++phy.pcsWrites;
                assert(value <= 0xffff);
                if (key == 0x1f0000 && (value & 0x8000)) {
                    ++phy.pcsResets;
                    phy.pcsReady = now + 23000;
                    phy.pcs[0x1f8000] = 0x240;
                    phy.pcs[0x1f8001] = 0x108;
                }
                reg = value;
            } else if (key == 0x1f0000 && (reg & 0x8000) && !phy.noPcs && now >= phy.pcsReady)
                reg = 0x1140;
            return reg;
        }
        if (off == 0x220) {
            if (write) phy.mode = value;
            return phy.mode;
        }
        if (off == 0x200 && write) return phy.addr = value;
        assert(off == 0x204);
        if (write) phy.command(value);
        else if (phy.busy) return 0x400000;
        else if (now >= phy.ready) phy.data &= ~0x400000;
        return phy.data;
    }
} model;

uint32_t read32(uintptr_t addr) { return model.io(addr, false); }
void write32(uintptr_t addr, uint32_t value) { model.io(addr, true, value); }
void IOSleep(unsigned ms) { now += ms * 1000; }
void IODelay(unsigned us) { now += us; }
uint64_t mach_absolute_time() { return now * 24ull + 13; }
void IOLog(const char *, ...) {}
} // namespace

#define RADXA_Q8B_LAN_PHY_TEST 1
#include "../package/RadxaQ8BLanPhy.cpp"

namespace {
void fresh() {
    model = Model{};
    now = 0;
}

void stopped(unsigned id) {
    assert((model.rst[id] & maskReset) == maskReset);
    assert(!(model.clk[id] & (id ? 0x8000c080 : 0x80004080)));
    assert(!(model.out & (1u << id)) && (model.out & 0xc) == 0xc);
}

void dualPorts() {
    fresh();
    model.clk[0] |= 0x80004080;
    model.rst[0] |= 0x40000;
    RadxaQ8BLanPhy inherited;
    assert(inherited.start(bars[0], bars[1], 1));
    assert(model.clk[0] == 0xe7056091 && model.rst[0] == 0x200);
    inherited.stop();
    fresh();
    RadxaQ8BLanPhy first, second;
    assert(first.link() == -1 && !first.start(0, bars[1], 1));
    assert(!first.start(bars[0], 0, 0) && !first.start(bars[0], bars[1], 2));
    assert(!first.start(bars[0], bars[1] + 1, 1) && model.writes == 0);
    assert(second.start(bars[0], bars[1], 1));
    const unsigned afterStart = model.writes;
    assert(second.start(bars[0], bars[1], 1) && !second.start(bars[0], bars[0], 0));
    assert(model.writes == afterStart && model.clk[0] == 0x60040000);
    assert(model.rst[0] == 0x10213 && model.irq[0] == 7 && !model.irq[1]);
    assert(model.dir == 0xfffffffd && model.out == 0x100f);
    Lane &b = model.lane[1];
    assert(b.pcs[0x30007] == 4 && b.pcs[0x1f8001] == 0x104 && b.pcs[0x1f8000] == 0x40);
    assert(b.regs[0] == 0x1200 && b.regs[4] == 0x141 && b.regs[9] == 0x200);
    assert(b.mmd[0x70020] == 0xa0 && b.mmd[0x38007] == 0x4090 && b.mmd[0x38008] == 0x1c32);
    assert(b.mmd[0x10093] == 1 && b.mmd[0x3a101] == 0x48ad && b.mmd[0x80002c80] == 0xf0);
    assert(b.fifo == 0x9011 && second.link() == 0);
    b.setSpeed(2);
    b.latched = 1;
    b.mode = 0; // MAC reset between start and first poll
    assert(second.link() == 1000 && b.fifo == 0x9811 && !b.latched);
    assert(model.ctl[1] == (done | 0x595) && b.pcs[0x1f0000] == 0x1140 && b.tuning == 2);
    const unsigned writes = b.pcsWrites, fifoCount = b.fifoWrites;
    assert(second.link() == 1000 && b.pcsWrites == writes && b.fifoWrites == fifoCount && b.tuning == 2);

    Lane &a = model.lane[0];
    a.mmd[0x7901d] = 1;
    a.pcs[0x30008] = 0;
    assert(first.start(bars[0], bars[0], 0) && first.link() == 0);
    assert(!a.mmd[0x70020] && !a.mmd.count(0x3a101) && !a.pcs.count(0x30007));
    assert(second.link() == 1000 && b.pcsWrites == writes && b.fifoWrites == fifoCount);
    a.setSpeed(4);
    assert(first.link() == 0);
    a.setSpeed(1);
    assert(first.link() == 100 && a.pcs[0x1f0000] == 0x3100 && model.ctl[0] == (done | 0x596));
    second.stop();
    stopped(1);
    assert((model.clk[0] & 0x40000) && first.link() == 100 && model.out == 0x100d);
    first.stop();
    stopped(0);
    assert(!(model.clk[0] & 0x40000) && first.link() == -1);
    const unsigned stoppedWrites = model.writes;
    first.stop();
    assert(model.writes == stoppedWrites);
}

void changes() {
    fresh();
    RadxaQ8BLanPhy device;
    assert(device.start(bars[0], bars[1], 1));
    Lane &port = model.lane[1];
    port.setSpeed(4);
    assert(device.link() == 2500 && (model.ctl[1] & 15) == 4);
    assert(port.pcs[0x1f0000] == 0x140 && port.pcs[0x1f8000] == 0x44);
    port.regs[1] &= ~4u;
    assert(device.link() == 0 && port.fifo == 0x9011);
    port.setSpeed(0);
    assert(device.link() == 10 && port.pcsResets == 2 && (model.ctl[1] & 15) == 7);
    assert(port.pcs[0x1f0000] == 0x1100 && port.pcs[0x1f8000] == 0x40);
    port.setSpeed(1);
    assert(device.link() == 100 && port.pcsResets == 2);
    port.regs[17] &= ~0x2000;
    assert(device.link() == 0 && port.fifo == 0x9011);
    port.setSpeed(2);
    port.regs[17] &= ~0x0800;
    assert(device.link() == 0);
    port.setSpeed(3);
    assert(device.link() == 0);
    port.setSpeed(2);
    port.regs[1] &= ~0x20;
    assert(device.link() == 0);
    port.setSpeed(2);
    assert(device.link() == 1000 && port.tuning == 5);
    port.latched = 1;
    assert(device.link() == 0 && port.fifo == 0x9011);
    assert(device.link() == 1000 && port.tuning == 6);
    port.restarting = true;
    port.regs[0] |= 0x200;
    assert(device.link() == 0);
    port.restarting = false;
    assert(device.link() == 1000 && port.tuning == 7);
    port.regs[17] = 0xffff;
    assert(device.link() == -1);
    port.setSpeed(2);
    assert(device.link() == -1);
    device.stop();
    stopped(1);
    assert(device.start(bars[0], bars[1], 1));
    port.dropFifoWrite = true;
    port.setSpeed(2);
    assert(device.link() == -1 && !(port.fifo & 0x800));
    device.stop();
    stopped(1);
}

void failures() {
    for (unsigned scenario = 0; scenario < 8; ++scenario) {
        fresh();
        RadxaQ8BLanPhy device;
        Lane &b = model.lane[1];
        switch (scenario) {
            case 0: b.noPma = true; break;
            case 1: b.noPcs = true; break;
            case 2: b.noPhy = true; break;
            case 3: b.busy = true; break;
            case 4: b.regs[3] ^= 1; break;
            case 5: b.noFifo = true; break;
            case 6: model.stuck = bars[1] + 0x1074; break;
            case 7: model.stuck = bars[0] + pinDir; break;
        }
        assert(!device.start(bars[0], bars[1], 1) && device.link() == -1);
        assert(now <= 1100000 && !model.lane[0].mdioOps);
        stopped(1);
        fresh();
        assert(device.start(bars[0], bars[1], 1));
        device.stop();
    }
    fresh();
    RadxaQ8BLanPhy a, b;
    model.missing = bars[0];
    assert(!b.start(bars[0], bars[1], 1) && model.writes == 0);
    model.missing = 0;
    assert(a.start(bars[0], bars[0], 0));
    model.lane[0].setSpeed(2);
    assert(a.link() == 1000);
    model.lane[1].busy = true;
    assert(!b.start(bars[0], bars[1], 1));
    stopped(1);
    assert(a.link() == 1000 && (model.out & 1));
    model.lane[1].busy = false;
    assert(b.start(bars[0], bars[1], 1));
    model.lane[1].noPma = true;
    model.lane[1].setSpeed(2);
    assert(b.link() == -1 && (model.clk[1] & 0x80000000));
    b.stop();
    stopped(1);
    assert(a.link() == 1000);
    model.lane[0].busy = true;
    const unsigned before = now;
    assert(a.link() == -1 && now - before == 10000);
    a.stop();
    stopped(0);
}
} // namespace

int main() {
    dualPorts();
    changes();
    failures();
    std::puts("PASS: Q8B TC9563 dual-port PHY, four speeds, reconnect and bounded recovery");
}
