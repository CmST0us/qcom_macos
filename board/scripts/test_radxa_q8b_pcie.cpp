// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only exercise of both exported entry points. All addresses below
// are keys in the register model, never native pointers.
#include "../package/RadxaQ8BPcie.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>

namespace {
constexpr uint64_t clockBase = 0x100000, gpioBase = 0xf100000, port = 0x1c00000;
constexpr uint64_t qmp = 0x1c06000, root = 0x30000000, atu = 0x30001000;
constexpr uint64_t endpoint = 0x400100000ull, resource = 0x410000000ull;
constexpr uintptr_t mockVA = 0x123480000ull;
constexpr uint32_t on = 0x80000000;
constexpr uint64_t resetPin = gpioBase + 141 * 4096;

struct Model {
    std::map<uint64_t, uint32_t> regs;
    uint64_t refuseMap, dropWrite;
    unsigned writes, maps, cfgReads, qmpWrites, atuWrites, usec, released, linked;
    bool noPower, noPll, noLink, brokenBar, enableAllowed, reenter, ax210;

    uint32_t &operator[](uint64_t addr) { return regs[addr]; }

    void checkAccess(uint64_t addr) {
        if (addr >= port && addr < port + 0x8000) {
            assert((*this)[clockBase + 0x6b004] & on);
            assert(!((*this)[clockBase + 0x6b000] & 1));
        }
        if (addr >= root && addr < root + 0x2000) {
            assert((*this)[port + 0x350] == root && (*this)[port + 0x634] == atu);
            assert(!((*this)[qmp + 0x214] & 0x40));
            if (addr >= atu) assert(((addr - atu) & 0x1ff) <= 0x20);
        }
        if (addr >= endpoint && addr < endpoint + 0x1000) {
            assert(((*this)[root + 0x80] & 0x28000000) == 0x20000000);
            if (linked) assert(usec >= linked + 100000);
            assert((*this)[atu + 4] & on);
            assert((*this)[atu] == 4 && (*this)[atu + 8] == 0x100000);
            assert((*this)[atu + 12] == 4 && (*this)[atu + 0x20] == 4);
            ++cfgReads;
        }
        if (addr >= resource && addr < resource + 0x200000) {
            if (ax210) {
                assert(addr == resource + 0x028 || addr == resource + 0x024 || addr == resource + 0x09c);
                assert((regs[root + 4] & 6) == 2 && (regs[endpoint + 4] & 0x406) == 0x402);
                assert(regs[root + 0x20] == 0x40004000 && regs[endpoint + 0x10] == 0x40000004);
            } else {
                assert(addr == resource + 0xe0010);
                assert((regs[root + 4] & 6) == 2 && (regs[endpoint + 4] & 6) == 2);
                assert(regs[root + 0x20] == 0x40204000 && regs[endpoint + 0x10] == 0x40000004);
            }
        }
    }

    void write(uint64_t addr, uint32_t value, bool half) {
        checkAccess(addr);
        ++writes;
        uint32_t &v = regs[addr];
        if (addr == root + 4 || addr == endpoint + 4) {
            assert(half && (!(value & 4) || enableAllowed));
            if (value & 4) {
                assert(value & 2);
                if (addr == endpoint + 4) assert(regs[root + 4] & 4);
            }
        }
        if (dropWrite == addr) return;
        if (half) {
            assert(addr == root + 4 || addr == root + 0x80 || addr == root + 0xa0 ||
                   addr == endpoint + 4 || addr == endpoint + 0x44 ||
                   addr == endpoint + 0x50 || addr == endpoint + 0xcc);
            v = (v & 0xffff0000) | value;
            return;
        }
        if (addr >= clockBase && addr < clockBase + 0xc0000) {
            // Any change outside the per-port bit masks is a test failure.
            uint32_t mask = 0;
            switch (addr - clockBase) {
                case 0x52000: mask = 1u << 22; break;
                case 0x52008: mask = 0x3f; break;
                case 0x52018: mask = 1u << 16; break;
                case 0x52020: mask = 1u << 10; break;
                case 0x52128: mask = 1u << 6; break;
                case 0x6b004: mask = 1u << 11; break;
                case 0x6b044: case 0x6b064: case 0x6b05c: mask = 3; break;
                case 0x6b048: case 0x6b068: mask = 0x10371f; break;
                case 0x6b000: case 0x6b300: case 0x6b308: case 0x6b30c:
                case 0x8c030: mask = 1; break;
                default: assert(false);
            }
            assert(!((value ^ v) & ~mask));
            if (addr == clockBase + 0x52128 && !noPower) regs[clockBase + 0x6b004] |= on;
            if (addr == clockBase + 0x6b000 && value == 1) {
                regs[port + 0x1b0] = 0;
                regs[port] = 0x361c;
            }
            if (addr == clockBase + 0x52008) regs[clockBase + 0x6b028] = 1;
            if (addr == clockBase + 0x6b044 || addr == clockBase + 0x6b064) value &= ~1u;
        } else if (addr >= gpioBase && addr < gpioBase + 0x300000) {
            const unsigned pin = (addr - gpioBase) >> 12;
            assert(pin == 134 || pin == 139 || pin == 140 || pin == 141);
            assert((addr & 4095) <= 4);
            if (addr == resetPin + 4 && (value & 2)) {
                assert(usec >= 100000 && regs[qmp + 0x244] == 3);
                released = usec;
            }
        } else if (addr >= qmp && addr < qmp + 0x2000) {
            assert(addr < qmp + 0x1200);
            if (addr == qmp + 0x244 && !noPll) regs[qmp + 0x214] = 0;
            if (addr != qmp + 0x200 && addr != qmp + 0x240 && addr != qmp + 0x244) ++qmpWrites;
        } else if (addr >= port && addr < port + 0x3000) {
            assert(addr <= port + 0x1000);
            if (addr == port + 0x1b0 && (value & 0x100) && !noLink) {
                assert(released && usec >= released + 1000);
                linked = usec;
                regs[root + 0x80] = 0x30120000;
            }
        } else if (addr >= endpoint && addr < endpoint + 0x1000) {
            assert(!(regs[endpoint + 4] & 6));
            assert(addr >= endpoint + 0x10 && addr <= endpoint + 0x1c);
            if (ax210) {
                if (addr == endpoint + 0x10) value = (value & (brokenBar ? 0xffff8000 : 0xffffc000)) | 4;
                if (addr == endpoint + 0x18) value = 0;
            } else {
                if (addr == endpoint + 0x10) value = (value & (brokenBar ? 0xfff00000 : 0xffe00000)) | 4;
                if (addr == endpoint + 0x18) value = (value & 0xffff8000) | 4;
            }
        } else {
            assert(addr >= root && addr < root + 0x2000);
            if (addr >= atu) ++atuWrites;
        }
        v = value;
    }
} model;

struct Window {
    uint64_t base;
    unsigned bytes;
    uintptr_t va;

    bool open(uint64_t addr, unsigned size) {
        if (va) return true;
        if (model.refuseMap == addr) return false;
        ++model.maps;
        base = addr;
        bytes = size;
        va = addr == resource ? mockVA : addr;
        return true;
    }
    uint32_t read(unsigned offset) const {
        assert(va && !(offset & 3) && offset < bytes);
        model.checkAccess(base + offset);
        return model[base + offset];
    }
    void write(unsigned offset, uint32_t value) {
        assert(va && !(offset & 3) && offset < bytes);
        model.write(base + offset, value, false);
    }
    void write16(unsigned offset, uint16_t value) {
        assert(va && !(offset & 1) && offset < bytes);
        model.write(base + offset, value, true);
    }
};

void IOLog(const char *fmt, ...) { assert(std::strncmp(fmt, "[q8b-pcie] ", 11) == 0); }
void IODelay(unsigned us) { model.usec += us; }
void IOSleep(unsigned ms) {
    model.usec += 1000 * ms;
    if (model.reenter) {
        model.reenter = false;
        assert(!radxa_q8b_pcie_wifi_start() && !radxa_q8b_pcie_wifi_master(true));
    }
}
}

#define RADXA_Q8B_PCIE_TEST
#include "../package/RadxaQ8BPcie.cpp"

namespace {
void setup(bool cold = false) {
    model = {};
    gcc = pins = parf = phy = dbi = ep = bar = {};
    ready = false;
    configSlot = memSlot = 0;
    model[clockBase + 0x52000] = 0x89abc;
    model[clockBase + 0x52008] = 0x780000;
    model[clockBase + 0x52018] = 0x80002000;
    model[clockBase + 0x52020] = 0x10;
    model[clockBase + 0x52128] = cold ? 0x7f : 0x3f;
    model[clockBase + 0x6b004] = cold ? 0 : on;
    model[clockBase + 0x6b028] = cold ? on : 1;
    model[clockBase + 0xa602c] = 0xa0000001;
    model[clockBase + 0xbf13c] = 0x80000003;
    model[root] = 0x010e17cb;
    model[root + 0x0c] = 0x10000;
    model[root + 0x70] = 0x01420010;
    model[root + 0x7c] = 0xc13;
    model[root + 0xa0] = 0x70000003;
    model[endpoint] = 0x792514c3;
    model[endpoint + 0x34] = 0x40;
    model[endpoint + 0x40] = 0x7001;
    model[endpoint + 0x70] = 0x20010;
    model[resource + 0xe0010] = 4;
    if (cold) {
        model[qmp + 0x200] = 1;
        model[qmp + 0x214] = 0x40;
        model[endpoint + 0x10] = model[endpoint + 0x18] = 4;
        return;
    }
    model[port + 0x1000] = 4;
    model[port + 0x350] = root;
    model[port + 0x634] = atu;
    model[port + 0x1b0] = 0x111;
    model[qmp + 0x244] = model[qmp + 0x240] = 3;
    // Q8B Linux sysfs capture including inherited bus mastering.
    model[root + 4] = 0x00100507;
    model[root + 0x10] = 0x40300000;
    model[root + 0x18] = 0x00ff0100;
    model[root + 0x20] = 0x40204000;
    model[root + 0x24] = 0x20112001;
    model[root + 0x28] = model[root + 0x2c] = 4;
    model[root + 0x80] = 0x3012004a;
    model[endpoint + 4] = 0x00100406;
    model[endpoint + 0x10] = 0x40000004;
    model[endpoint + 0x18] = 0x40200004;
}

void handoff() {
    setup();
    model[port + 0x350] = 0;
    model[port + 0x634] = 0x1000;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.qmpWrites);
    assert(model[port + 0x350] == root && model[port + 0x634] == atu);
    setup();
    model[port + 0x350] = 0;
    model[port + 0x634] = 0x1000;
    model.dropWrite = port + 0x350;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads);
    setup();
    assert(!radxa_q8b_pcie_wifi_master(true));
    assert(radxa_q8b_pcie_wifi_start() == mockVA);
    assert(bar.base == resource && bar.bytes == 0x200000 && !pins.va && !model.qmpWrites);
    assert(model[root + 4] == 0x00100503 && model[endpoint + 4] == 0x00100402);
    assert(model[root + 0x24] == 0x20112001 && model[root + 0x10] == 0x40300000);
    assert(model[atu + 4] == 0x90000000 && !model[atu + 0x14]);
    assert(model[atu + 0x208] == 0x10000000 && model[atu + 0x20c] == 4);
    assert(model[atu + 0x210] == 0x102fffff && model[atu + 0x214] == 0x40000000);
    assert(!model[atu + 0x218] && model[atu + 0x220] == 4);
    model.enableAllowed = true;
    assert(radxa_q8b_pcie_wifi_master(true) && (model[endpoint + 4] & model[root + 4] & 4));
    const unsigned writes = model.writes, maps = model.maps;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && radxa_q8b_pcie_wifi_master(true));
    assert(model.writes == writes && model.maps == maps);
    model.enableAllowed = false;
    assert(radxa_q8b_pcie_wifi_master(false) && !((model[endpoint + 4] | model[root + 4]) & 4));
    model.enableAllowed = true;
    model.dropWrite = endpoint + 4;
    assert(!radxa_q8b_pcie_wifi_master(true) && !(model[root + 4] & 4));
    model.dropWrite = 0;
    assert(radxa_q8b_pcie_wifi_master(true));
    model[root + 0x80] = 0;
    assert(!radxa_q8b_pcie_wifi_master(false) && !(model[root + 4] & 4));
    assert(!radxa_q8b_pcie_wifi_start());
}

void existingWindows() {
    for (bool shift : {true, false}) {
        setup();
        // Inherited CFG0, CFG1 and the complete non-prefetchable DT range.
        model[atu] = 4;
        model[atu + 4] = shift ? 0x90000000 : on;
        model[atu + 8] = 0x100000;
        model[atu + 0xc] = model[atu + 0x20] = 4;
        model[atu + 0x10] = 0x1fffff;
        model[atu + 0x14] = shift ? 0 : 0x1000000;
        model[atu + 0x200] = 5;
        model[atu + 0x204] = 0x90000000;
        model[atu + 0x208] = 0x200000;
        model[atu + 0x20c] = model[atu + 0x220] = 4;
        model[atu + 0x210] = 0xfffffff;
        model[atu + 0x404] = on;
        model[atu + 0x408] = 0x10000000;
        model[atu + 0x40c] = model[atu + 0x420] = 4;
        model[atu + 0x410] = 0x1fffffff;
        model[atu + 0x414] = 0x40000000;
        model[clockBase + 0xbf13c] = 0x80000002;
        assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.atuWrites);
        model[atu + 0x414] = 0x10000000;
        assert(!radxa_q8b_pcie_wifi_master(true) && !radxa_q8b_pcie_wifi_start());
        assert(!(model[root + 4] & 4) && !(model[endpoint + 4] & 4));
    }
}

void training() {
    setup();
    model[port] = 0x6400361c;
    model[port + 0x350] = 0;
    model[port + 0x354] = 4;
    model[port + 0x634] = 0x1000;
    model[port + 0x638] = 4;
    model[port + 0x35c] = 0x200;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.qmpWrites && model.linked);
    assert(model[port + 0x350] == root && !model[port + 0x354]);
    assert(model[port + 0x634] == atu && !model[port + 0x638]);
    setup(true);
    model.reenter = true;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.reenter);
    assert(model.qmpWrites == 72 && model[qmp + 0x50] == 7 && model[qmp + 0x11a4] == 0x38);
    assert(model[clockBase + 0x6b068] == 1 && model[clockBase + 0x6b048] == 0x605);
    assert(model[gpioBase + 134 * 4096 + 4] == 2 && model[gpioBase + 140 * 4096] == 7);
    assert(model[root + 0x7c] == 0x812 && model[root + 0xa0] == 0x70000002);
    assert(model[root + 0x18] == 0xff0100 && !model[root + 0x8bc]);
    assert(model[root + 4] == 2 && model[endpoint + 4] == 2 && model[root + 0x20] == 0x40204000);
    assert(model[endpoint + 0x10] == 0x40000004 && model[endpoint + 0x18] == 0x40200004);
    setup();
    model[port + 0x1b0] = model[root + 0x80] = 0;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.qmpWrites && model.linked);
}

void failures() {
    setup();
    model.refuseMap = resource;
    assert(!radxa_q8b_pcie_wifi_start() && !model.writes);
    model.refuseMap = 0;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && model.maps == 6);
    for (uint64_t addr : {clockBase + 0x6b004, clockBase + 0xa602c, port + 0x1b0,
                          port + 0x350, qmp + 0x244, root, root + 0x80}) {
        setup();
        model[addr] = UINT32_MAX;
        assert(!radxa_q8b_pcie_wifi_start() && !model.writes && !model.cfgReads);
    }
    setup(true);
    model.noPower = true;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && !model.qmpWrites);
    setup(true);
    model.noPll = true;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && !model.released);
    setup(true);
    model.dropWrite = root + 0xa0;
    assert(!radxa_q8b_pcie_wifi_start() && !model[root + 0x8bc] && !model.released);
    setup(true);
    model[gpioBase + 134 * 4096] = 4;
    assert(!radxa_q8b_pcie_wifi_start() && !model[gpioBase + 134 * 4096 + 4] && !model.qmpWrites);
    setup(true);
    model.noLink = true;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && !model[resetPin + 4]);
    model.noLink = false;
    assert(radxa_q8b_pcie_wifi_start() == mockVA);
    setup();
    model[port] = 1u << 26;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && !model.writes);
    setup();
    model[clockBase + 0xbf13c] = 0x80000002;
    model[clockBase + 0x52018] = 0;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && !model.writes);
    setup();
    model[endpoint] = 0x123414c3;
    assert(!radxa_q8b_pcie_wifi_start() && model[endpoint + 4] == 0x00100406);
    setup();
    model[atu + 4] = on;
    model[atu + 8] = 0x100000;
    model[atu + 0xc] = model[atu + 0x20] = 4;
    model[atu + 0x10] = 0x1fffff;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads && model[atu + 4] == on);
    setup();
    model.dropWrite = atu + 4;
    assert(!radxa_q8b_pcie_wifi_start() && !model.cfgReads);
    setup();
    model.dropWrite = atu + 0x214;
    assert(!radxa_q8b_pcie_wifi_start() && !model[atu + 0x204] && !(model[endpoint + 4] & 6));
    setup();
    model[endpoint + 0x78] = 1u << 21;
    assert(!radxa_q8b_pcie_wifi_start() && !(model[endpoint + 4] & 4) && model.usec == 100000);
    setup();
    model[endpoint + 0x40] = 0x4001;
    assert(!radxa_q8b_pcie_wifi_start() && !(model[endpoint + 4] & 4));
    setup();
    model.brokenBar = true;
    assert(!radxa_q8b_pcie_wifi_start() && !(model[endpoint + 4] & 6));
    assert(model[endpoint + 0x10] == 0x40000004 && !model[endpoint + 0x14]);
    setup();
    model[resource + 0xe0010] = UINT32_MAX;
    assert(!radxa_q8b_pcie_wifi_start() && !((model[endpoint + 4] | model[root + 4]) & 6));
    assert(!radxa_q8b_pcie_wifi_master(true));
    model[resource + 0xe0010] = 0;
    assert(radxa_q8b_pcie_wifi_start() == mockVA);
    setup();
    model[endpoint + 0x44] = 3;
    assert(radxa_q8b_pcie_wifi_start() && !model[endpoint + 0x44]);
    model[endpoint + 0x14] = 1;
    assert(!radxa_q8b_pcie_wifi_master(true) && !(model[root + 4] & 4));
}
void ax210Handoff() {
    setup();
    model.ax210 = true;
    // Live Q8B UEFI Shell capture of 0006:01:00.0 (Intel AX210 8086:2725, subsys 8086:0024).
    model[root + 4] = 0x00100003;
    model[root + 0x10] = 0x20000004;
    model[root + 0x18] = 0x00010100;
    model[root + 0x20] = 0x40004000;
    model[root + 0x80] = 0x3012004a;
    model[endpoint] = 0x27258086;
    model[endpoint + 0x08] = 0x0280001a;
    model[endpoint + 0x10] = 0x40000004;
    model[endpoint + 0x14] = 0;
    model[endpoint + 0x18] = 0;
    model[endpoint + 0x1c] = 0;
    model[endpoint + 0x2c] = 0x00248086;
    model[endpoint + 0x34] = 0xc8;
    model[endpoint + 0x40] = 0x00028010;
    model[endpoint + 0x48] = 0x00100c10;
    model[endpoint + 0x50] = 0x10120042;
    model[endpoint + 0x80] = 0x000f0011;
    model[endpoint + 0xc8] = 0xc823d001;
    model[endpoint + 0xcc] = 0x0d000008;
    model[endpoint + 0xd0] = 0x00804005;
    model[endpoint + 4] = 0x00100000;
    model[resource + 0x028] = 0x00000420;
    model[resource + 0x024] = 0x040003d8;
    model[resource + 0x09c] = 0x00000041;
    uint32_t id = 0, subsys = 0, bar0 = 0;
    assert(!radxa_q8b_pcie_wifi_info(&id, &subsys, &bar0));
    assert(radxa_q8b_pcie_wifi_start() == mockVA);
    assert(radxa_q8b_pcie_wifi_info(&id, &subsys, &bar0) &&
           id == 0x27258086 && subsys == 0x00248086 && bar0 == 0x4000);
    assert((model[endpoint + 0x50] & 3) == 0 && (model[root + 0x80] & 3) == 0);
    assert((model[endpoint + 4] & 0x406) == 0x402 && (model[root + 4] & 6) == 2);
    model.enableAllowed = true;
    assert(radxa_q8b_pcie_wifi_master(true) && (model[endpoint + 4] & 0x406) == 0x406 && (model[root + 4] & 6) == 6);
    model.enableAllowed = false;
    assert(radxa_q8b_pcie_wifi_master(false) && !((model[endpoint + 4] | model[root + 4]) & 4));
    // Reject unexpected BAR0 size and unreadable CSR_HW_REV.
    setup();
    model.ax210 = true;
    model[endpoint] = 0x27258086;
    model[endpoint + 0x10] = 0x40000004;
    model[endpoint + 0x18] = 0;
    model[endpoint + 0x34] = 0xc8;
    model[endpoint + 0x40] = 0x00028010;
    model[endpoint + 0x80] = 0x000f0011;
    model[endpoint + 0xc8] = 0xc823d001;
    model[endpoint + 0xd0] = 0x00804005;
    model[endpoint + 4] = 0x00100000;
    model[resource + 0x028] = UINT32_MAX;
    assert(!radxa_q8b_pcie_wifi_start() && !((model[endpoint + 4] | model[root + 4]) & 6));
    model.brokenBar = true;
    model[resource + 0x028] = 0x00000420;
    assert(!radxa_q8b_pcie_wifi_start());
    // Real Q8B UEFI ECAM handoff with AX210 in ASPM L1_IDLE (ltssm=0x114).
    setup();
    model.ax210 = true;
    model[port + 0] = 0x6400361c;
    model[port + 0x1b0] = 0x114;
    model[port + 0x350] = 0;
    model[port + 0x354] = 4;
    model[port + 0x634] = 0x1000;
    model[port + 0x638] = 4;
    model[port + 0x358] = 0;
    model[port + 0x35c] = 0x200;
    model[endpoint] = 0x27258086;
    model[endpoint + 0x10] = 0x40000004;
    model[endpoint + 0x18] = 0;
    model[endpoint + 0x2c] = 0x00248086;
    model[endpoint + 0x34] = 0xc8;
    model[endpoint + 0x40] = 0x00028010;
    model[endpoint + 0x50] = 0x10120042;
    model[endpoint + 0x80] = 0x000f0011;
    model[endpoint + 0xc8] = 0xc823d001;
    model[endpoint + 0xd0] = 0x00804005;
    model[endpoint + 4] = 0x00100000;
    model[resource + 0x028] = 0x00000420;
    assert(radxa_q8b_pcie_wifi_start() == mockVA && !model.qmpWrites && model.linked);
    assert(radxa_q8b_pcie_wifi_info(&id, &subsys, &bar0) && id == 0x27258086 && bar0 == 0x4000);
}
}

int main() {
    handoff();
    existingWindows();
    training();
    failures();
    ax210Handoff();
    std::puts("PASS Q8B PCIe4 domain 0006 handoff, QMP, CFG0, BARs, AX210, DMA gate and failure paths");
}
