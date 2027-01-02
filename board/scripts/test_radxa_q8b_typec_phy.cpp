// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO model for the two SC8280XP Type-C ports. Address keys below
// are independent of the driver's tables. No platform headers or devices.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <vector>

namespace {
constexpr unsigned gcc = 0x100000, high = 1u << 31;
struct Port {
    unsigned usb, hs, qmp, scratch, hsReset, ssReset, commonReset, ref;
};
constexpr Port primary{0x10f000, 0x88e5000, 0x88eb000, 0xa6f8800,
                       0x112000, 0x150000, 0x14a008, 0x18c02c};
constexpr Port secondary{0x110000, 0x8902000, 0x8903000, 0xa8f8800,
                         0x112004, 0x15000c, 0x1b9020, 0x18c010};
constexpr unsigned fabric[] = {0x15d000, 0x15d01c, 0x15d020, 0x15d024};

struct Model {
    std::map<unsigned, uint32_t> regs;
    std::vector<unsigned> writes;
    unsigned elapsed, opens, releases, refuse, stuck, drop, externalAccess;
    bool noPower, noLock;

    uint32_t &operator[](unsigned address) { return regs[address]; }

    void cold(const Port &p) {
        regs[gcc] = high;
        regs[gcc + 0xc] = 1u << 21;
        regs[gcc + 0x52028] = 0x80;
        for (unsigned reg : fabric) regs[reg] = high | 2;
        regs[p.usb] = 1;
        regs[p.usb + 4] = 7;
        regs[p.usb + 0x80] = high | 2;
        regs[p.usb + 0x84] = high | (2u << 28);
        regs[p.usb + 0x5c] = high;
        regs[p.usb + 0x60] = 2;
        regs[p.usb + 0x64] = 3;
        regs[p.hsReset] = regs[p.ssReset] = regs[p.commonReset] = 1;
        regs[p.hs + 0x54] = 0xfc;
        regs[p.hs + 0xa0] = 0x81;
        regs[p.qmp + 4] = regs[p.qmp + 0x1400] = 1;
        regs[p.qmp + 0x1414] = 0x40;
        regs[p.scratch + 8] = 0x4000;
        regs[p.scratch + 0x10] = 0x10100040;
        regs[p.scratch + 0x30] = 0x01000008;
    }

    bool wrote(unsigned start, unsigned size = 4) const {
        for (unsigned address : writes)
            if (address >= start && address - start < size) return true;
        return false;
    }

    void checkAccess(unsigned base) {
        if (base == gcc) return;
        ++externalAccess;
        for (const auto &p : {primary, secondary}) {
            if (base != p.hs && base != p.qmp && base != p.scratch) continue;
            assert((regs[p.usb + 4] & high) && !(regs[p.usb] & 1));
            for (unsigned offset : {0x10, 0x18, 0x1c, 0x80, 0x84})
                assert(regs[p.usb + offset] & 1);
            for (unsigned reg : fabric) assert(regs[reg] & 1);
            if (base == p.hs) assert(!(regs[p.hsReset] & 1));
            if (base == p.qmp) {
                assert(!(regs[p.commonReset] & 1));
                assert((regs[p.usb + 0x54] & regs[p.usb + 0x58] & regs[p.ref] & 1) == 1);
            }
            return;
        }
        assert(false);
    }

    void write(unsigned addr, uint32_t value) {
        writes.push_back(addr);
        if (addr == drop) return;
        uint32_t &old = regs[addr];
        if (addr == gcc + 0x52028) assert(value == (old | 1));
        for (unsigned reg : fabric)
            if (addr == reg) assert(value == (old | 1));
        for (const auto &p : {primary, secondary}) {
            if (addr == p.usb || addr == p.commonReset) assert(!(value & 1));
            if (addr == p.usb + 4 && !(value & 1) && !noPower) value |= high;
            for (unsigned offset : {0x20, 0x38, 0x68}) {
                const unsigned cmd = p.usb + offset;
                if (addr == cmd + 4) {
                    assert(regs[cmd] & 2);
                    regs[cmd] |= 16;
                }
                if (addr == cmd && (value & 1) && addr != stuck) value &= ~17u;
            }
            if (addr == p.ssReset && (value & 1)) {
                assert((regs[p.scratch + 8] & 0x109) == 9);
                regs[p.qmp + 0x1400] = 1;
                regs[p.qmp + 0x1444] = 0;
                regs[p.qmp + 0x1414] = 0x40;
            }
            if (addr == p.scratch + 8 && ((value ^ old) & 9))
                assert((value & old & 0x100) != 0);
            if (addr >= p.qmp && addr < p.qmp + 0x4000) {
                const unsigned offset = addr - p.qmp;
                assert(offset < 0x2000); // Keep DP PLL, AUX and DP PHY private.
                if (offset == 0 || offset == 0x10) assert((regs[p.qmp + 0x1c] & 15) == 15);
                if (offset == 0x1400) assert((value & ~1u) == 0);
                if (offset == 0x1444 && (value & 3) == 3) {
                    assert(regs[p.usb + 0x5c] & 1);
                    assert((regs[p.qmp + 0x1440] & 1) && !(regs[p.qmp + 0x1400] & 1));
                    assert(regs[p.qmp + 0x1058] == 0xff && regs[p.qmp + 0x14c4] == 0xc4);
                    assert(regs[p.qmp + 0x1718] == 0xf8 && regs[p.qmp + 0x173c] == 7);
                    assert(regs[p.qmp + 0x1700] == 0x68);
                    if (!noLock) regs[p.qmp + 0x1414] = 0;
                }
            }
        }
        old = value;
    }
} model;

void IODelay(unsigned us) { model.elapsed += us; }
void IOLog(const char *, ...) {}
}

struct RadxaQ8BPcieWindow {
    struct Mapping {
        void release() { ++model.releases; }
    };
    Mapping *mapping;
    unsigned va, size;

    bool open(unsigned address, unsigned length) {
        assert(!mapping && !va);
        if (address == model.refuse) return false;
        ++model.opens;
        static Mapping mappingObject;
        mapping = &mappingObject;
        va = address;
        size = length;
        return true;
    }
    uint32_t read(unsigned offset) const {
        assert(mapping && offset < size && !(offset & 3));
        model.checkAccess(va);
        return model[va + offset];
    }
    void write(unsigned offset, uint32_t value) {
        assert(mapping && offset < size && !(offset & 3));
        model.checkAccess(va);
        model.write(va + offset, value);
    }
};

#define RADXA_Q8B_TYPEC_PHY_TEST
#include "../package/RadxaQ8BTypeCPhy.h"

namespace {
using Phy = RadxaQ8BTypeCPhy;

void takeoverAndSwitch() {
    model = {};
    model.cold(primary);
    model.cold(secondary);
    Phy a, b;
    const auto &p = primary;
    assert(a.power(2) == -EINVAL && a.orient(false, 0) == -ENXIO && !model.opens);
    assert(a.power(0) == 0 && a.power(0) == 0 && model.opens == 4);
    assert(!model.externalAccess && !model.wrote(p.ssReset) && !model.wrote(p.ref));
    assert(!model.wrote(p.hsReset) && !model.wrote(p.commonReset));
    assert(!model.wrote(p.usb + 0x54, 0x20) && a.orient(false, 0) == -ENXIO);
    assert((model[p.usb + 4] & (high | 0x807)) == (high | 0x800));
    assert(model[p.usb + 0x24] == 0x105 && model[p.usb + 0x3c] == 1);
    assert(a.prepare(1, true) == -EBUSY && a.prepare(0, false) == 0);
    assert(model.opens == 4 && a.orient(false, 1) == -EINVAL);
    assert(model[p.hs + 0x54] == 0x88 && model[p.hs + 0xa0] == 0x82);
    assert(model[p.hs + 0x3c] == 1 && model[p.hs + 0x64] == 4);
    assert(model[p.scratch + 0x10] == 0x40 && model[p.scratch + 0x30] == 8);
    assert(model[p.scratch + 8] == 0x4000 && model[p.usb + 0x6c] == 1);
    assert(model[p.qmp] == 1 && model[p.qmp + 0x10] == 2);
    assert(model[p.qmp + 0x480] == 0x10 && model[p.qmp + 0xa80] == 0x10);
    assert(model[p.qmp + 0x910] == 0x3f && model[p.qmp + 0xf10] == 0x3f);
    assert(!model.wrote(secondary.usb, 0x100) && !model.wrote(secondary.qmp, 0x4000));
    assert(!model.wrote(0x1ab000, 0x100)); // fixed USB MP

    model.writes.clear();
    assert(b.prepare(1, true) == 0 && model[secondary.qmp + 0x10] == 3);
    assert(!model.wrote(p.usb, 0x100) && !model.wrote(p.qmp, 0x4000));
    assert(!model.wrote(p.ref) && !model.wrote(p.commonReset) && !model.wrote(p.ssReset));
    model.writes.clear();
    assert(a.orient(false, 0) == 0 && model.writes.empty());
    for (bool flipped : {false, true}) {
        model.writes.clear();
        assert(a.orient(flipped, 2) == 0);
        assert(model[p.qmp] == 3 && model[p.qmp + 0x10] == (flipped ? 3u : 2u));
        assert(!(model[p.qmp + 0x1c] & 15) && !model.wrote(p.hsReset));
        assert(!model.wrote(p.qmp + (flipped ? 0x400 : 0xa00), 0x600));
        assert(model.wrote(p.qmp + (flipped ? 0xa80 : 0x480)));
        model[p.qmp + 0x2218] = 0x67; // DP AUX already in use
        model.writes.clear();
        assert(a.orient(flipped, 2) == 0 && a.orient(!flipped, 2) == -EBUSY);
        assert(a.orient(flipped, 4) == -EBUSY && model.writes.empty());
        model[p.qmp + 0x2218] = 2;
        assert(a.orient(flipped, 4) == 0 && model[p.qmp] == 2);
        assert((model[p.qmp + 0x1c] & 15) == 12 && !model[p.qmp + 0x1444]);
        assert((model[p.usb + 0x5c] & 1) && model[p.scratch + 8] == 0x4009);
        assert(!model.wrote(p.qmp + 0x400, 0x1000));
        model.writes.clear();
        assert(a.orient(flipped, 4) == 0 && model.writes.empty());
        assert(a.orient(!flipped, 0) == 0 && model[p.scratch + 8] == 0x4000);
        assert(!model.wrote(p.commonReset) && !model.wrote(p.usb));
    }
    model.writes.clear();
    b.close();
    a.close();
    a.close();
    assert(model.opens == model.releases && model.writes.empty());
}

void handoffWithDisplay() {
    model = {};
    const auto &p = secondary;
    model.cold(p);
    Phy phy;
    assert(phy.prepare(1, true) == 0 && phy.orient(true, 4) == 0);
    phy.close();
    model[p.qmp + 0x2218] = 0x7d;
    model.writes.clear();
    assert(phy.power(1) == 0 && phy.prepare(1, true) == Phy::kUsb2Only);
    assert(phy.orient(true, 4) == 0 && model.writes.empty());
    assert(phy.orient(false, 0) == -EBUSY && model.writes.empty());
    model[p.qmp + 0x2218] = 2;
    assert(phy.orient(true, 2) == 0);
    phy.close();
    model[p.qmp + 0x2218] = 0x6d;
    model.writes.clear();
    assert(phy.power(1) == 0 && phy.prepare(1, true) == 0 && model.writes.empty());
    assert(phy.orient(true, 2) == 0 && model.writes.empty());
    model[p.qmp + 0x2218] = 2;
    phy.close();
}

void runningFirmware() {
    model = {};
    const auto &p = primary;
    model.cold(p);
    Phy phy;
    assert(phy.prepare(0, false) == 0);
    phy.close();
    // Valid 240 MHz firmware rate, firmware session, live calibrated QMP.
    model[p.usb + 0x24] = 0x104;
    model[p.scratch + 0x30] = 0x01000008;
    model[p.scratch + 0x10] = 0x10100040;
    model.writes.clear();
    const unsigned before = model.externalAccess;
    assert(phy.power(0) == 0 && model.writes.empty() && model.externalAccess == before);
    assert(phy.prepare(0, false) == 0 && model[p.usb + 0x24] == 0x105);
    assert(model[p.scratch + 0x30] == 8 && model[p.scratch + 0x10] == 0x40);
    assert(!model.wrote(p.qmp, 0x4000) && !model.wrote(p.hs, 0x400));
    assert(!model.wrote(p.ssReset) && !model.wrote(p.hsReset) && !model.wrote(p.usb));
    phy.close();
}

void coldDisplay() {
    for (bool flipped : {false, true}) {
        for (unsigned lanes : {2, 4}) {
            model = {};
            const auto &p = primary;
            model.cold(p);
            Phy phy;
            assert(phy.prepare(0, flipped, 3) == -EINVAL && !model.opens);
            assert(phy.power(0) == 0 && phy.prepare(0, flipped, lanes) == 0);
            assert((model[p.qmp + 0x10] & 3) == (flipped ? 3u : 2u));
            if (lanes == 4) {
                assert(model[p.qmp] == 2 && (model[p.qmp + 0x1c] & 15) == 12);
                assert(!model.wrote(p.qmp + 0x400, 0x1000) && !model.wrote(p.qmp + 0x1444));
                assert((model[p.scratch + 8] & 0x109) == 9 && (model[p.usb + 0x5c] & 1));
            } else {
                assert(model[p.qmp] == 3 && (model[p.qmp + 0x1c] & 15) == 0);
                assert(!model.wrote(p.qmp + (flipped ? 0x400 : 0xa00), 0x600));
                assert(model.wrote(p.qmp + (flipped ? 0xa80 : 0x480)));
            }
            phy.close();
            model[p.qmp + 0x2218] = 0x67;
            model.writes.clear();
            assert(phy.power(0) == 0 && phy.prepare(0, flipped, lanes) == 0);
            assert(model.writes.empty());
            model[p.qmp + 0x2218] = 2;
            phy.close();
            assert(model.opens == model.releases);
        }
    }
}

void peripheralSession() {
    model = {};
    const auto &p = secondary;
    model.cold(p);
    Phy phy;
    assert(phy.role(true) == -ENXIO);
    assert(phy.power(1) == 0 && phy.role(false) == -ENXIO && !model.externalAccess);
    assert(phy.prepare(1, false) == 0 && phy.orient(false, 2) == 0);
    const unsigned ss = p.scratch + 0x30, hs = p.scratch + 0x10;
    assert(model[ss] == 8 && model[hs] == 0x40);
    model.writes.clear();
    assert(phy.role(true) == 0 && phy.role(true) == 0);
    assert(model.writes.size() == 2 && model.writes[0] == ss && model.writes[1] == hs);
    assert(model[ss] == 0x01000008 && model[hs] == 0x10100040);
    assert(phy.role(false) == 0 && model[ss] == 8 && model[hs] == 0x40);
    model.drop = hs;
    assert(phy.role(true) == -EIO && model[ss] == 8 && model[hs] == 0x40);
    model.drop = 0;
    assert(phy.orient(true, 4) == 0 && phy.role(true) == 0);
    assert(model[p.scratch + 8] == 0x4009 && model[hs] == 0x10100040);
    model.drop = ss;
    assert(phy.role(false) == -EIO && model[hs] == 0x40);
    model.drop = 0;
    assert(phy.role(false) == 0 && model[ss] == 8);
    model[p.usb + 4] = 1;
    const unsigned before = model.externalAccess;
    assert(phy.role(true) < 0 && model.externalAccess == before);
    phy.close();
    assert(phy.role(true) == -ENXIO);
}

void failureAndRetry() {
    model = {};
    const auto &p = primary;
    model.cold(p);
    Phy phy;
    model.refuse = p.qmp;
    assert(phy.power(0) == -ENOMEM && model.releases == model.opens && model.writes.empty());
    model.refuse = 0;
    model.noPower = true;
    assert(phy.power(0) < 0 && !model.externalAccess && model.opens == model.releases);
    model.noPower = false;
    model[p.usb + 4] |= 1;
    model.stuck = p.usb + 0x20;
    assert(phy.power(0) < 0 && !(model[model.stuck] & 2) && !model.externalAccess);
    model[model.stuck] = 0;
    model.stuck = 0;
    model[p.usb + 0x10] = high;
    assert(phy.power(0) < 0 && !model.externalAccess);
    model[p.usb + 0x10] = 0;
    model.drop = p.hs + 0x58;
    assert(phy.prepare(0, true) < 0 && !model.wrote(p.qmp, 0x4000));
    assert(model.releases == model.opens);
    model.drop = 0;
    model.noLock = true;
    const unsigned start = model.elapsed;
    assert(phy.prepare(0, true) == Phy::kUsb2Only && model.elapsed - start >= 10000);
    assert(model[p.scratch + 8] == 0x4009 && !model[p.qmp + 0x1444]);
    assert(phy.orient(true, 2) == Phy::kUsb2Only && model[p.qmp] == 3);
    model.noLock = false;
    assert(phy.orient(true, 2) == 0 && model[p.scratch + 8] == 0x4000);
    model[p.qmp + 0x1708] = 0x13;
    assert(phy.orient(true, 2) == 0 && !model[p.qmp + 0x1708]);
    assert((model[p.qmp + 0x148c] & 1) && model.wrote(p.qmp + 0x1714));
    model[p.qmp] = 4;
    model.writes.clear();
    assert(phy.orient(false, 0) == -EBUSY && model.writes.empty());
    phy.close();
    assert(model.opens == model.releases);
}
}

int main() {
    takeoverAndSwitch();
    runningFirmware();
    handoffWithDisplay();
    coldDisplay();
    peripheralSession();
    failureAndRetry();
    std::puts("PASS: Q8B Type-C PHY handoff, DP lanes, UFP session, UTMI fallback and retry");
}
