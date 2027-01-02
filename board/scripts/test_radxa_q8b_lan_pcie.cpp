// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only model. CPU addresses are register keys, never host pointers.
// Geometry: Q8B sc8280xp-radxa-dragon-q8b.dts (pcie@1c10000) and the
// enumerated 0004:01:00.0 -> 02:03.0 -> 03:00.{0,1} Linux BAR layout.
// iATU and TAMAP: radxa/kernel linux-7.0.11, pcie-designware-host.c and
// tc956x_pci.c at d054b30afa13c93b0488f3eed1b8a8927c7f4fc1.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>

namespace {
constexpr uint64_t dbi = 0x34000000, atu = dbi + 0x1000;
constexpr uint64_t swUp = 0x480100000, swDown = 0x480218000;
constexpr uint64_t functions[] = {0x480300000, 0x480301000};
constexpr uint64_t sfrPA[] = {0x490000000, 0x490800000};
constexpr uint64_t shared = 0x491400000, tamap = shared + 0x800;
constexpr uintptr_t vaBias = 0x1000000000;
constexpr uint64_t path[] = {dbi, swUp, swDown, functions[0], functions[1]};
constexpr uint32_t assigned[2][3] = {
    {0x41400004, 0x41000004, 0x40000004},
    {0x41410004, 0x41200004, 0x40800004},
};
constexpr uint32_t sizeMask[] = {0xffffc000, 0xfff80000, 0xffe00000};
constexpr uint32_t enabled = 0x80000000, shifted = 0x90000000;
constexpr uint32_t pending = 1u << 21; // Device Status bit 5 in the dword at PCIe + 8.

struct Region {
    uint64_t first, last;
    uint32_t type, control, target;
};
constexpr Region type0{swUp, 0x4801fffff, 4, shifted, 0};
constexpr Region type1{0x480200000, 0x4803fffff, 5, shifted, 0};
constexpr Region memory{0x490000000, 0x4914fffff, 0, enabled, 0x40000000};

struct Model {
    std::map<uint64_t, uint32_t> words;
    Region routes[3] = {type0, type1, memory};
    uint64_t refuseMap, dropWrite, badMask;
    unsigned maps, writes, atuWrites, probes, usec, allowed, accesses;
    unsigned statusOffset[2] = {0x78, 0x78};
    unsigned statusReads[2], pendingReads[2];
    bool watchDrain, loseDuringDrain;
    bool noStart, started, lost, loseAfterTranslation, loseAfterEnable;

    uint32_t &operator[](uint64_t address) { return words[address]; }

    void seed(uint64_t slot, Region region) {
        words[slot] = region.type;
        words[slot + 4] = region.control;
        words[slot + 8] = uint32_t(region.first);
        words[slot + 0xc] = region.first >> 32;
        words[slot + 0x10] = uint32_t(region.last);
        words[slot + 0x14] = region.target;
        words[slot + 0x18] = 0;
        words[slot + 0x20] = region.last >> 32;
    }

    // Decode CPU transactions independently of the driver's selected slots.
    void checkRoute(uint64_t address, const Region &expected) {
        unsigned matches = 0;
        for (uint64_t slot = atu; slot < atu + 0x1000; slot += 0x200) {
            if (!(words[slot + 4] & enabled)) continue;
            const uint64_t first = uint64_t(words[slot + 0xc]) << 32 | words[slot + 8];
            const uint64_t last = uint64_t(words[slot + 0x20]) << 32 | words[slot + 0x10];
            if (address < first || address > last) continue;
            assert(first == expected.first && last == expected.last);
            assert(words[slot] == expected.type && words[slot + 4] == expected.control);
            assert(words[slot + 0x14] == expected.target && !words[slot + 0x18]);
            ++matches;
        }
        assert(matches == 1);
    }

    void checkMaster(unsigned mask) {
        for (uint64_t base : {dbi, swUp, swDown})
            assert(bool(words[base + 4] & 4) == bool(mask));
        for (unsigned i = 0; i < 2; ++i)
            assert(bool(words[functions[i] + 4] & 4) == bool(mask & (1u << i)));
    }

    uint32_t readStatus(unsigned port, uint32_t value) {
        // Stop both requesters before waiting, with the completion path still open.
        for (uint64_t base : functions) assert(!(words[base + 4] & 4));
        for (uint64_t base : {dbi, swUp, swDown}) assert(words[base + 4] & 4);
        if (++statusReads[port] <= pendingReads[port]) return value | pending;
        return value;
    }

    void checkBars() {
        for (unsigned i = 0; i < 2; ++i) {
            for (unsigned j = 0; j < 3; ++j) {
                const uint64_t low = functions[i] + 0x10 + 8 * j;
                assert(words[low] == assigned[i][j] && !words[low + 4]);
            }
        }
    }

    void checkTamap(bool active) {
        for (unsigned i = 0; i < 4; ++i) {
            const uint64_t entry = tamap + 0x20 * i;
            assert(words[entry] == (active && !i ? 0x47u : 0u));
            assert(words[entry + 4] == (i ? 0u : 0x10u));
            assert(!words[entry + 8] && !words[entry + 12] && !words[entry + 16]);
        }
    }

    void access(uint64_t base, unsigned off) {
        ++accesses;
        assert(started && accesses < 10000);
        if (base == dbi) {
            if (off >= 0x1000) assert((off & 0x1ff) <= 0x20); // No inbound bank.
            return;
        }
        assert(!lost);
        if (base == swUp || base == swDown || base == functions[0] || base == functions[1]) {
            checkRoute(base + off, routes[base == swUp ? 0 : 1]);
            assert(words[dbi + 0x18] == 0x5aff0100);
            if (base != swUp) assert(words[swUp + 0x18] == 0x5a030201);
            if (base == functions[0] || base == functions[1])
                assert(words[swDown + 0x18] == 0x5a030302);
            return;
        }
        checkRoute(base + off, routes[2]);
        for (uint64_t device : path) assert(words[device + 4] & 2);
        for (uint64_t device : {dbi, swUp, swDown}) assert(words[device + 0x20] == 0x41404000);
        checkBars();
        if (base == shared) {
            assert(off >= 0x800 && off < 0x880 && (off & 0x1f) <= 0x10);
        } else {
            assert(base == sfrPA[0] && !off);
            checkMaster(0);
        }
    }

    void write(uint64_t base, unsigned off, uint32_t value, bool half) {
        const uint64_t address = base + off;
        uint32_t &old = words[address];
        ++writes;
        if (off == 4) {
            // PCI_STATUS is W1C. Require a 16-bit command update.
            constexpr uint16_t preserve = uint16_t(~(2u | 4u | 0x400u));
            assert(half && !((old ^ value) & preserve));
            if (watchDrain && base == swUp) assert(!(words[swDown + 4] & 4));
            if (watchDrain && base == dbi && !lost) assert(!(words[swUp + 4] & 4));
            if (value & 4) {
                assert(allowed && (value & 2));
                if (base != dbi) assert(words[dbi + 4] & 4);
                if (base == swDown) assert(words[swUp + 4] & 4);
                if (base == functions[0] || base == functions[1]) {
                    assert(words[swDown + 4] & 4);
                    assert(allowed & (base == functions[0] ? 1u : 2u));
                }
            }
            value |= old & 0xffff0000;
        } else if (half) {
            assert((base == functions[0] || base == functions[1]) && off == 0x44);
            assert(!(value & 0x8003)); // D0 without acknowledging PME status.
            value |= old & 0xffff8000;
        } else if (base == dbi && off >= 0x1000) {
            assert(!(words[(address & ~0x1ffULL) + 4] & enabled) ||
                   ((off & 0x1ff) == 4 && !value));
            ++atuWrites;
        } else if (base == dbi || base == swUp || base == swDown) {
            assert((off == 0x18 || off == 0x20) && !(words[base + 4] & 6));
        } else if (base == shared) {
            checkMaster(0);
            if (off == 0x800 && (value & 1)) checkTamap(false);
            if (off & 0x1f) assert(!words[address & ~0x1fULL]);
        } else {
            assert(base == functions[0] || base == functions[1]);
            assert(off >= 0x10 && off <= 0x24 && (words[base + 4] & 0x406) == 0x400);
            const bool probe = value == UINT32_MAX;
            if (probe) ++probes;
            if (!(off & 4)) value = (value & sizeMask[(off - 0x10) / 8]) | 4;
            if (probe && address == badMask) value &= 0x7fffffff;
        }
        if (address != dropWrite) old = value;
    }
} model;

struct RadxaQ8BPcieWindow {
    uintptr_t va;
    unsigned bytes;

    bool open(uint64_t pa, unsigned length) {
        if (va) {
            assert(va == vaBias + pa && bytes == length);
            return true;
        }
        if (pa == model.refuseMap) return false;
        if (pa == swUp || pa == swDown || pa == functions[0] || pa == functions[1]) {
            assert(length == 4096);
        } else if (pa == shared) {
            assert(length == 0x4000);
        } else {
            assert((pa == sfrPA[0] || pa == sfrPA[1]) && length == 0x200000);
        }
        ++model.maps;
        // Preserve the 4 KiB function offset within the 16 KiB host page.
        va = vaBias + pa;
        bytes = length;
        return true;
    }

    uint64_t checked(unsigned off) const {
        assert(va && !(off & 3));
        const uint64_t base = va - vaBias;
        assert(off < (base == dbi ? 0x2000u : bytes));
        model.access(base, off);
        return base;
    }

    uint32_t read(unsigned off) const {
        const uint64_t base = checked(off);
        const uint32_t value = model[base + off];
        if (model.watchDrain && (base == functions[0] || base == functions[1])) {
            const unsigned port = base == functions[0] ? 0 : 1;
            if (off == model.statusOffset[port]) return model.readStatus(port, value);
        }
        if (model.loseAfterTranslation && base + off == tamap + 0x60) model.lost = true;
        if (model.loseAfterEnable && base == functions[1] && off == 4 && (value & 4))
            model.lost = true;
        return value;
    }
    void write(unsigned off, uint32_t value) { model.write(checked(off), off, value, false); }
    void write16(unsigned off, uint16_t value) { model.write(checked(off), off, value, true); }
};

uintptr_t radxa_q8b_lan_link_start() {
    assert(model.maps == 7);
    model.started = !model.noStart;
    return model.started ? vaBias + dbi : 0;
}
bool radxa_q8b_lan_link_up() { return model.started && !model.lost; }
void IODelay(unsigned us) { model.usec += us; }
void IOSleep(unsigned ms) {
    model.usec += 1000 * ms;
    if (model.loseDuringDrain) model.lost = true;
}
void IOLog(const char *fmt, ...) {
    assert(!std::strncmp(fmt, "[q8b-lan] ", 10) || !std::strncmp(fmt, "[q8b-pcie] ", 11));
}
} // namespace

#define RADXA_Q8B_LAN_PCIE_TEST
#include "../package/RadxaQ8BLanPcie.cpp"

namespace {
RadxaQ8BLanBridge lan;

void setup(bool inherited = false) {
    model = {};
    lan = {};
    root = upstream = downstream = pf[0] = pf[1] = bridge = regs[0] = regs[1] = {};
    cfg0Slot = cfg1Slot = memorySlot = 0;
    prepared = false;
    model[dbi + 0x70] = 0x00420010;
    for (uint64_t base : path) model[base + 4] = inherited ? 0xa5100147 : 0xa5100141;
    for (uint64_t base : {dbi, swUp, swDown}) {
        model[base] = base == dbi ? 0x010e17cb : 0x06231179;
        model[base + 8] = 0x06040001;
        model[base + 0xc] = 0x00010000;
        model[base + 0x18] = 0x5a000000;
    }
    for (uint64_t base : functions) {
        model[base] = 0x02201179;
        model[base + 8] = 0x02000001;
        model[base + 0xc] = 0x00800000;
        model[base + 0x34] = 0x40;
        model[base + 0x40] = 0x7001;
        model[base + 0x70] = 0x20010;
        for (unsigned off = 0x10; off <= 0x20; off += 8) {
            model[base + off] = 0x60000004;
            model[base + off + 4] = 1;
        }
    }
    model[sfrPA[0]] = 1;
    for (unsigned i = 0; i < 4; ++i)
        for (unsigned off = 0; off <= 16; off += 4)
            model[tamap + i * 0x20 + off] = 0x55555555;
}

bool request(unsigned mask) {
    model.allowed = mask;
    const bool result = lan.master(mask);
    model.allowed = 0;
    return result;
}

void rejected() {
    assert(!lan.prepare() && !lan.sfr[0] && !lan.sfr[1]);
    assert(!lan.master(2) && !(model[dbi + 4] & 4));
}

void bringUp() {
    setup();
    model[dbi + 8] = 0; // DWC has not yet had its class programmed.
    assert(lan.prepare() && request(2) && request(0));
    setup();
    model[dbi + 0x70] = 0x00020010; // an endpoint may never serve as the RC
    rejected();
    setup(true);
    assert(!lan.master(2) && !model.writes);
    model[functions[1] + 0x44] = 0x8103;
    assert(lan.prepare() && model.maps == 7 && model.probes == 12);
    assert(model.usec == 10000 && model[functions[1] + 0x44] == 0x8100);
    for (uint64_t base : {dbi, swUp, swDown}) assert(model[base + 4] == 0xa5100143);
    for (unsigned i = 0; i < 2; ++i) {
        assert(model[functions[i] + 4] == 0xa5100543);
        assert(lan.sfr[i] == vaBias + sfrPA[i]);
    }
    model.checkBars();
    model.checkTamap(true);
    model.checkMaster(0);
    const unsigned writes = model.writes;
    assert(!lan.prepare() && !lan.master(4) && model.writes == writes);
    for (unsigned mask : {2u, 3u, 1u, 2u, 0u}) {
        assert(request(mask));
        model.checkMaster(mask);
        const unsigned before = model.writes;
        assert(request(mask) && model.writes == before);
    }
}

void firmwareWindows() {
    for (bool fixed : {true, false}) {
        setup();
        // Same low address as ECAM on another 4 GiB page must be preserved.
        model.seed(atu, {0x80000000, 0x8fffffff, 0, enabled, 0});
        if (fixed) {
            model.routes[0].control = enabled;
            model.routes[0].target = 0x01000000;
        }
        model.routes[1].last = 0x48fffffff;
        model.routes[2].last = 0x49fffffff;
        model.seed(atu + 0xe00, model.routes[0]);
        model.seed(atu + 0x600, model.routes[1]);
        model.seed(atu + 0xa00, model.routes[2]);
        assert(lan.prepare() && !model.atuWrites && request(2) && request(0));
    }
    for (Region conflict : {Region{swUp, type0.last, 4, enabled, 0},
                            Region{type1.first, type1.last, 5, enabled, 0},
                            Region{memory.first, memory.last, 0, enabled, 0},
                            Region{swUp - 0x1000, swUp, 0, enabled, 0},
                            Region{swUp, swUp - 1, 4, shifted, 0}}) {
        setup();
        model.seed(atu + 0xe00, conflict);
        rejected();
        assert(model[atu + 0xe04] == conflict.control);
    }
    setup();
    model.seed(atu, type0);
    model.seed(atu + 0xe00, type0);
    rejected();
    assert(!model.atuWrites);
    setup();
    for (unsigned i = 0; i < 8; ++i) {
        const uint64_t first = 0x100000ULL * i;
        model.seed(atu + 0x200 * i, {first, first + 0xfffff, 0, enabled, 0});
    }
    rejected();
    assert(!model.atuWrites);
    setup();
    model[atu + 0xe04] = UINT32_MAX;
    rejected();
    assert(!model.atuWrites);
    setup();
    model.dropWrite = atu + 4;
    rejected();
    assert(model.usec == 2000 && !model[atu + 4]);
    setup();
    model.dropWrite = atu + 0x414;
    rejected();
    assert(!model[atu + 0x404]);
}

void preparationFailures() {
    setup();
    model.refuseMap = sfrPA[1];
    rejected();
    assert(!model.started && !model.writes);
    model.refuseMap = 0;
    assert(lan.prepare() && model.maps == 7);
    setup();
    model.noStart = true;
    rejected();
    assert(!model.accesses);
    setup();
    model.lost = true;
    rejected();
    assert(!model.accesses);
    for (uint64_t base : path) {
        setup();
        model[base] ^= 1u << 16;
        rejected();
        setup();
        model[base + 4] = 0xffff;
        assert(!lan.prepare() && !lan.master(2));
        setup();
        model.dropWrite = base + 4;
        rejected();
    }
    for (uint64_t base : functions) {
        for (unsigned off = 0x10; off <= 0x24; off += 4) {
            setup();
            model.badMask = base + off;
            rejected();
            const uint64_t low = model.badMask & ~7ULL;
            assert(model[low] == 0x60000004 && model[low + 4] == 1);
            assert(!(model[base + 4] & 6));
        }
    }
    setup();
    model[dbi + 0x10] = 0x41000000;
    rejected();
    setup();
    model[swDown + 8] = 0x02000001;
    rejected();
    setup();
    model[functions[0] + 0xc] = 0x00810000;
    rejected();
    setup();
    model[functions[1] + 0x10] = 0x60000000; // 32-bit BAR.
    rejected();
    setup();
    model[swDown] = 0xffff0001; // Configuration request retry status.
    rejected();
    assert(model.usec == 100000);
    setup();
    model[functions[1] + 0x40] = 0x4001;
    rejected();
    setup();
    model[functions[1] + 0x78] = pending;
    rejected();
    assert(model.usec == 100000);
    setup();
    model[sfrPA[0]] = UINT32_MAX;
    rejected();
    for (uint64_t address : {tamap + 4, tamap + 8, tamap + 0x70}) {
        setup();
        model.dropWrite = address;
        rejected();
        model.checkMaster(0);
    }
}

void transactionDrain() {
    for (unsigned port : {0u, 1u}) {
        setup();
        assert(lan.prepare() && request(3));
        model.watchDrain = true;
        model[functions[port] + 0x78] = pending;
        assert(!request(0));
        assert(model.statusReads[port] == 100 && model.statusReads[1 - port] == 1);
        assert(model.usec == 100000);
        model.checkMaster(0);
        // A second stop must still check outstanding requests with BME already clear.
        model.watchDrain = false;
        assert(!request(0) && model.usec == 200000);
        model[functions[port] + 0x78] = 0;
        assert(request(0) && model.usec == 200000);
    }

    setup();
    assert(lan.prepare() && request(3));
    // Relocate the PCIe capability and leave a misleading pending bit at its old address.
    model[functions[1] + 0x40] = 0xb001;
    model[functions[1] + 0xb0] = 0x20010;
    model[functions[1] + 0x78] = pending;
    model.statusOffset[1] = 0xb8;
    model.watchDrain = true;
    model.pendingReads[0] = 2;
    model.pendingReads[1] = 99;
    const unsigned writes = model.writes;
    assert(request(0) && model.writes == writes + 5);
    assert(model.statusReads[0] == 3 && model.statusReads[1] == 100 && model.usec == 101000);
    model.checkMaster(0);

    for (uint32_t header : {0x4001u, 1u, 0xf801u, UINT32_MAX}) {
        setup();
        assert(lan.prepare() && request(3));
        model.watchDrain = true;
        model[functions[0] + 0x40] = header;
        model[functions[0] + 0xf8] = 0x20010; // Device Status would be outside conventional config.
        assert(!request(0) && !model.statusReads[0] && model.statusReads[1] == 1);
        model.checkMaster(0);
    }

    setup();
    assert(lan.prepare() && request(3));
    model.watchDrain = true;
    model[functions[0] + 0x78] = UINT32_MAX;
    assert(!request(0) && !model.usec && model.statusReads[1] == 1);
    model.checkMaster(0);

    setup();
    assert(lan.prepare() && request(2));
    model.watchDrain = true;
    model.loseDuringDrain = true;
    model[functions[0] + 0x78] = pending;
    assert(!request(0) && model.lost && model.usec == 1000);
    assert(!(model[dbi + 4] & 4) && !(model[functions[1] + 4] & 4));
}

void masterFailures() {
    for (uint64_t base : path) {
        setup();
        assert(lan.prepare());
        model.dropWrite = base + 4;
        assert(!request(3));
        model.checkMaster(0);
    }
    for (uint64_t address : {atu + 0x14, atu + 0x214, atu + 0x414, swDown + 0x20,
                             functions[1], functions[0] + 0x14, functions[1] + 0x20,
                             swDown, swUp, swUp + 0x18, swDown + 0x18,
                             tamap, tamap + 4, tamap + 8, tamap + 12, tamap + 16,
                             tamap + 0x20, tamap + 0x40, tamap + 0x60}) {
        setup();
        assert(lan.prepare());
        model[address] ^= 1;
        assert(!lan.master(2)); // Even a transient BME write is invalid here.
        model.checkMaster(0);
    }
    setup();
    assert(lan.prepare() && request(2));
    model[atu + 0x214] ^= 1; // Stale CFG1 prevents a safe endpoint command.
    assert(!request(0) && !(model[dbi + 4] & 4));
    assert(!(model[swUp + 4] & 4) && (model[swDown + 4] & 4));
    setup();
    assert(lan.prepare() && request(3));
    model[swDown + 0x18] ^= 1; // Both bridges are reachable, neither PF is.
    assert(!request(0));
    for (uint64_t base : {dbi, swUp, swDown}) assert(!(model[base + 4] & 4));
    for (uint64_t base : functions) assert(model[base + 4] & 4);
    for (uint64_t stuck : path) {
        setup();
        assert(lan.prepare() && request(3));
        model.dropWrite = stuck + 4;
        assert(!request(0));
        for (uint64_t base : path) assert(bool(model[base + 4] & 4) == (base == stuck));
    }
    setup();
    assert(lan.prepare() && request(2));
    model.lost = true;
    assert(!request(0) && !(model[dbi + 4] & 4));
    model.lost = false;
    assert(request(0));
    model.checkMaster(0);
    setup();
    assert(lan.prepare());
    model.loseAfterTranslation = true;
    // A failed live guard after the last TAMAP read must precede even root BME.
    assert(!lan.master(2) && model.lost);
    model.checkMaster(0);
    setup();
    assert(lan.prepare());
    model.loseAfterEnable = true;
    assert(!request(2) && model.lost && !(model[dbi + 4] & 4));
}
} // namespace

int main() {
    bringUp();
    firmwareWindows();
    preparationFailures();
    transactionDrain();
    masterFailures();
    std::puts("PASS Q8B PCIe3a TC9563 CFG0/CFG1, dual PF BARs, TAMAP, DMA gating and transaction drain");
}
