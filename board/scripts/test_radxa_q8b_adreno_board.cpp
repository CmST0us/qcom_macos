// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only SC8280XP cold handoff. Build this file alone with C++17.
// --strict also fails on the adversarial handoff probes printed below.
#include "../package/RadxaQ8BAdrenoPower.h"
#include "../package/RadxaQ8BAdrenoSmmu.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <vector>

namespace {
void check(bool ok, const char *expression, int line) {
    if (ok) return;
    std::fprintf(stderr, "line %d: %s\n", line, expression);
    std::abort();
}
#define CHECK(expr) check((expr), #expr, __LINE__)

constexpr uint32_t high = 1u << 31;

// Byte addresses from sc8280xp.dtsi, gcc-sc8280xp.c and gpucc-sc8280xp.c.
// GPUCC is inside the GMU aperture, which starts halfway into a 16 KiB page.
constexpr unsigned gcc = 0x00100000, gmu = 0x03d6a000, cc = 0x03d90000;
constexpr unsigned cfgAhb = gcc + 0x71004, pll = gcc + 0x52000;
constexpr unsigned memnoc = gcc + 0x71010, snoc = gcc + 0x71020, axi = gcc + 0x7115c;
constexpr unsigned cx = cc + 0x106c, cxStatus = cc + 0x1540, gx = cc + 0x100c;
constexpr unsigned gmuCmd = cc + 0x1120, hubCmd = cc + 0x117c;
constexpr unsigned ahb = cc + 0x1078, cxGmu = cc + 0x1098, cxo = cc + 0x109c;
constexpr unsigned branches[] = {cfgAhb, memnoc, snoc, axi, cc + 0x1170, cxo, ahb,
                                 cxGmu, cc + 0x1178, cc + 0x1204, cc + 0x5000};
constexpr uint32_t votes = (1u << 15) | (1u << 16);
static_assert(gmu + 0x26000 == cc && cc + 0x9000 <= gmu + 0x34000);

struct Clocks {
    // A CFG read returns the shadow. Only a completed CMD_UPDATE changes
    // the running parent and divider. Start with both roots parked on XO.
    std::map<unsigned, uint32_t> reg{
        {pll, 0x41}, {cx, 0x10001}, {cxStatus, 0}, {gx, 1},
        {gmuCmd, 0}, {gmuCmd + 4, 1}, {hubCmd, 0}, {hubCmd + 4, 1}
    };
    std::map<unsigned, unsigned> due;
    std::map<unsigned, uint32_t> active{{gmuCmd, 1}, {hubCmd, 1}};
    unsigned ticks = 0, stage = 1, reads = 0, writes = 0, checks = 0;
    unsigned stuck = 0, lose = 0, badRead = 0, loseUpdate = 0;
    uint32_t reset = 1, hfi = 0, busy = 0;
    bool lateGx = false;

    Clocks() {
        for (unsigned addr : branches) reg[addr] = high;
        // HW_CTL is set on these two idle branches. OFF can stay asserted.
        reg[memnoc] |= 2;
        reg[axi] |= 2;
    }
    void warm() {
        reg[cxStatus] = high;
        reg[cx] = high | (reg[cx] & ~1u);
        for (unsigned addr : {cfgAhb, cxo, ahb, cxGmu}) reg[addr] = 1;
    }
    void point(unsigned n) {
        CHECK(n == stage + 1);
        stage = n;
        if (stage == 6 && lateGx) reg[gx] |= high;
    }
    void delay() {
        CHECK(++ticks < 4000); // ClockIO advances by 10 us.
        for (const auto &event : due) {
            const unsigned addr = event.first;
            if (event.second != ticks || addr == stuck) continue;
            if (addr == cxStatus) {
                reg[addr] |= high;
                reg[cx] |= high;
            } else if (addr == gmuCmd || addr == hubCmd) {
                active[addr] = reg.at(addr + 4);
                reg[addr] &= ~1u;
            } else reg[addr] &= ~high;
        }
    }
    unsigned address(unsigned block, unsigned off) const {
        CHECK(block <= 1 && !(off & 3));
        const unsigned addr = (block ? cc : gcc) + off;
        CHECK(reg.count(addr) && off < (block ? 0x9000u : 0x1f0000u));
        if (block) CHECK((reg.at(cfgAhb) & (high | 1u)) == 1);
        return addr;
    }
    uint32_t read(unsigned block, unsigned off) {
        const unsigned addr = address(block, off);
        if (++reads == badRead) return UINT32_MAX;
        uint32_t value = reg.at(addr);
        // CMD_DIRTY_CFG reflects an unapplied shadow even when UPDATE is 0.
        if ((addr == gmuCmd || addr == hubCmd) && active.at(addr) != reg.at(addr + 4))
            value |= 1u << 4;
        return value;
    }
    void write(unsigned block, unsigned off, uint32_t value) {
        const unsigned addr = address(block, off);
        auto &old = reg.at(addr);
        ++writes;
        CHECK(addr != gx && addr != cxStatus);
        if (addr != cfgAhb && addr != cx) CHECK(reg.at(cxStatus) & high);
        if (addr == lose) return;
        if (addr == cx) {
            CHECK(value == (old & ~1u));
            due[cxStatus] = ticks + 3;
        } else if (addr == pll) {
            CHECK(value == (old | votes));
        } else if (addr == gmuCmd + 4 || addr == hubCmd + 4) {
            CHECK((reg.at(addr - 4) & 3) == 2);
        } else if (addr == gmuCmd || addr == hubCmd) {
            CHECK(!(old & 1) && (reg.at(pll) & votes) == votes);
            CHECK(!(value & ~0x13u));
            value &= 3; // Only ROOT_EN and UPDATE are writable here.
            if (value & 1) {
                CHECK((value & 2) && (old & 2));
                if (addr == loseUpdate) return;
                due[addr] = ticks + 2;
            }
        } else {
            CHECK(value == (old | 1u));
            if (addr == cfgAhb) value &= ~high;
            else if (!(old & 2)) due[addr] = ticks + 2;
        }
        old = value;
    }
    bool quiet() {
        ++checks;
        CHECK(reg.at(cxStatus) & high);
        for (unsigned addr : {ahb, cxGmu, cxo}) CHECK(!(reg.at(addr) & high));
        return reset == 1 && !(hfi & 1) && !busy && !(reg.at(gx) & high);
    }
    unsigned rateKhz(unsigned cmd) const {
        const uint32_t cfg = active.at(cmd);
        const unsigned parent = (cfg >> 8) & 7;
        CHECK(parent == 0 || parent == 5 || parent == 6);
        const unsigned khz = parent == 5 ? 600000 : parent == 6 ? 300000 : 19200;
        const unsigned hid = cfg & 31;
        return hid ? 2 * khz / (hid + 1) : khz;
    }
};

void powerTests() {
    Clocks q8b;
    q8b.reg[ahb] = 0;
    q8b.lose = ahb;
    CHECK(RadxaQ8BAdrenoPower{}.start(q8b) && !q8b.reg.at(ahb));
    for (bool warm : {false, true}) {
        Clocks io;
        if (warm) io.warm();
        RadxaQ8BAdrenoPower power{};
        CHECK(power.start(io) && power.state == 7 && io.stage == 6);
        CHECK(io.checks == (warm ? 2u : 1u) && io.ticks >= 4);
        CHECK(io.reg.at(cx) == (high | 0x10000) && io.reg.at(pll) == (votes | 0x41));
        CHECK(io.rateKhz(gmuCmd) == 200000 && io.rateKhz(hubCmd) == 200000);
        CHECK(io.reg.at(gmuCmd) == 0 && io.reg.at(hubCmd) == 0);
        CHECK(power.rootGmu == 0x602 && power.rootHub == 0x505);
        for (unsigned addr : branches) {
            CHECK(io.reg.at(addr) & 1);
            if (addr != axi && addr != memnoc) CHECK(!(io.reg.at(addr) & high));
        }
        // Poison each individual MMIO sample, including the last poll read.
        for (unsigned n = 1; n <= io.reads; ++n) {
            Clocks bad;
            if (warm) bad.warm();
            bad.badRead = n;
            CHECK(!RadxaQ8BAdrenoPower{}.start(bad));
        }
    }
    for (unsigned addr : branches) {
        Clocks io;
        io.lose = addr;
        RadxaQ8BAdrenoPower power{};
        CHECK(!power.start(io) && power.branch == addr - (addr >= cc ? cc : gcc));
        CHECK(io.ticks >= 200 && !io.checks);
        if (addr == cfgAhb || addr == axi || addr == memnoc) continue;
        Clocks halted;
        halted.stuck = addr;
        CHECK(!RadxaQ8BAdrenoPower{}.start(halted) && !halted.checks);
        CHECK((halted.reg.at(addr) & (high | 1)) == (high | 1));
    }
    for (unsigned addr : {cxStatus, gmuCmd, hubCmd}) {
        Clocks io;
        io.stuck = addr;
        RadxaQ8BAdrenoPower power{};
        CHECK(!power.start(io) && power.state == (addr == cxStatus ? 2u : 3u));
        CHECK(io.ticks >= (addr == cxStatus ? 1000u : 200u) && !io.checks);
    }
    for (unsigned addr : {cx, pll, gmuCmd + 4, hubCmd + 4}) {
        Clocks io;
        io.lose = addr;
        CHECK(!RadxaQ8BAdrenoPower{}.start(io) && !io.checks);
    }
    for (unsigned addr : {gmuCmd, hubCmd}) {
        Clocks io;
        io.reg[addr] = 1; // A firmware update is pending.
        CHECK(!RadxaQ8BAdrenoPower{}.start(io) && io.reg.at(addr) == 1);
    }
    for (unsigned addr : {gx, ahb, cxGmu, cxo}) {
        Clocks io;
        io.warm();
        io.reg[addr] |= high;
        CHECK(!RadxaQ8BAdrenoPower{}.start(io) && !io.writes && !io.checks);
    }
    Clocks race;
    race.warm();
    race.lateGx = true;
    CHECK(!RadxaQ8BAdrenoPower{}.start(race) && race.checks == 2);
    for (bool warm : {false, true}) {
        for (auto field : {&Clocks::reset, &Clocks::hfi, &Clocks::busy}) {
            Clocks io;
            if (warm) io.warm();
            io.*field ^= 1;
            RadxaQ8BAdrenoPower power{};
            CHECK(!power.start(io) && io.checks == 1);
            CHECK(warm ? !io.writes : power.state == 6);
        }
    }
}

// Dedicated 0x03da0000/0x20000 MMU-500. Synthetic ID registers encode
// S1, SMS, 10 groups, 16 global 4 KiB pages, 10 CBs, VA48 and PA36.
constexpr unsigned smr(unsigned i) { return 0x800 + i * 4; }
constexpr unsigned route(unsigned i) { return 0xc00 + i * 4; }
constexpr unsigned bank(unsigned i) { return 0x10000 + i * 0x1000; }
constexpr uint32_t fault = 2u << 16, bypass = 1u << 16, exidValid = 1u << 10;
constexpr uint32_t resetFault = 0x007220ff;

struct Smmu {
    std::vector<uint32_t> reg;
    uint64_t ttbr[10]{};
    unsigned reads = 0, writes = 0, badRead = 0, drop = 0;
    unsigned change = 0, afterWrite = 0;
    uint32_t changedValue = 0;

    explicit Smmu(bool extended = false) : reg(0x20000 / 4) {
        at(0x20) = extended ? 0x4800010a : 0x4800180a;
        at(0x24) = 0x3000000a;
        at(0x28) = 0x5511;
        at(0) = extended ? 0x40e : 0x406;
        for (unsigned i = 0; i < 10; ++i) at(route(i)) = fault;
    }
    uint32_t &at(unsigned off) {
        CHECK(off / 4 < reg.size() && !(off & 3));
        return reg[off / 4];
    }
    void install(unsigned i, unsigned sid, unsigned mask, uint32_t target) {
        const bool extended = at(0x20) & 0x100;
        at(smr(i)) = (extended ? 0 : high) | (mask << 16) | sid;
        at(route(i)) = target | (extended ? exidValid : 0);
    }
    uint32_t read(unsigned off) {
        CHECK(off == 0 || off == 0x20 || off == 0x24 || off == 0x28 || off == 0x48 ||
              (off >= smr(0) && off < smr(10)) || (off >= route(0) && off < route(10)) ||
              (off >= bank(0) && off < bank(10) && (off % 4096 == 0 || off % 4096 == 0x58)));
        return ++reads == badRead ? UINT32_MAX : at(off);
    }
    uint64_t read64(unsigned off) const {
        CHECK(off >= bank(0) && off < bank(10) && off % 4096 == 0x20);
        return ttbr[(off - bank(0)) / 4096];
    }
    bool set(unsigned off, uint32_t value) {
        // No CB/SMR changes, bypass writes, global reset or fault clear.
        if (off == 0) {
            CHECK(value == ((at(0) & ~1u) | 0x406u));
            for (unsigned i = 0; i < 3; ++i) CHECK(at(route(i)) == fault);
        } else {
            CHECK(off >= route(0) && off < route(10) && value == fault);
            CHECK(!at(smr((off - route(0)) / 4)));
            if (at(0) & 8) CHECK(!(at(off) & exidValid));
        }
        if (++writes != drop) at(off) = value;
        if (writes == afterWrite) at(change) = changedValue;
        return read(off) == value; // Window::set includes an actual readback.
    }
};

void reject(Smmu &io, unsigned phase) {
    RadxaQ8BAdrenoSmmu lease{};
    CHECK(!lease.claim(io) && lease.phase == phase && !io.writes);
}

void handoffTests(bool extended) {
    Smmu cold(extended);
    cold.at(0) = 0x2001 | (extended ? 8 : 0);
    cold.at(route(0)) = 0;
    cold.at(route(1)) = bypass;
    cold.at(route(2)) = resetFault;
    for (unsigned i = 0; i < 10; ++i) cold.ttbr[i] = (uint64_t(i + 1) << 48) | 0x84000000;
    Smmu io = cold;
    RadxaQ8BAdrenoSmmu lease{};
    CHECK(lease.claim(io) && lease.phase == 5 && !lease.kept);
    CHECK(lease.asid[0] == 11 && lease.asid[1] == 12);
    CHECK(io.at(0) == (extended ? 0x240eu : 0x2406u) && io.writes == 4);
    for (unsigned i = 0; i < 3; ++i) CHECK(lease.slot[i] == i && io.at(route(i)) == fault);
    for (unsigned n = 1; n <= io.reads; ++n) {
        Smmu bad = cold;
        bad.badRead = n;
        CHECK(!RadxaQ8BAdrenoSmmu{}.claim(bad));
    }
    for (unsigned n = 1; n <= io.writes; ++n) {
        Smmu bad = cold;
        bad.drop = n;
        CHECK(!RadxaQ8BAdrenoSmmu{}.claim(bad) && bad.writes == n && bad.at(0) == cold.at(0));
    }
    for (unsigned off : {smr(1), route(1), 0x48u}) {
        Smmu bad = cold;
        bad.afterWrite = 1;
        bad.change = off;
        bad.changedValue = 1;
        CHECK(!RadxaQ8BAdrenoSmmu{}.claim(bad));
        if (off != 0x48) CHECK(bad.writes == 1);
    }

    // Preserve SID 3 -> CB7 and skip stale, invalid SMRs. Scatter our slots.
    Smmu boot(extended);
    boot.install(9, 3, 0xc00, 7);
    for (unsigned i : {0u, 2u, 4u, 5u, 6u, 8u}) boot.at(smr(i)) = 0x123;
    for (unsigned i : {1u, 3u, 7u}) boot.at(route(i)) = resetFault;
    boot.ttbr[7] = uint64_t(1) << 48;
    boot.ttbr[9] = uint64_t(3) << 48;
    io = boot;
    RadxaQ8BAdrenoSmmu kept{};
    CHECK(kept.claim(io) && kept.kept == (1u << 9));
    CHECK(kept.slot[0] == 1 && kept.slot[1] == 3 && kept.slot[2] == 7);
    CHECK(kept.asid[0] == 2 && kept.asid[1] == 4);
    CHECK(io.at(smr(9)) == boot.at(smr(9)) && io.at(route(9)) == boot.at(route(9)));
    for (unsigned off : {smr(9), route(9)}) {
        Smmu bad = boot;
        bad.afterWrite = 1;
        bad.change = off;
        bad.changedValue = 0;
        CHECK(!RadxaQ8BAdrenoSmmu{}.claim(bad));
    }
    boot.at(0) |= 1;
    reject(boot, 4);
    boot.at(0) &= ~1u;
    boot.at(smr(7)) = 0x123;
    reject(boot, 3);
}

unsigned admissionTests() {
    Smmu q8b;
    q8b.at(0x20) = 0x4c017e09;
    q8b.at(0x24) = 0x30000007;
    q8b.at(0) = 0x210406;
    q8b.at(bank(7)) = 1; // Outside the non-secure view on the board.
    q8b.install(9, 5, 0xc00, 7);
    CHECK(RadxaQ8BAdrenoSmmu{}.claim(q8b));
    q8b.install(8, 5, 0xc00, 6);
    reject(q8b, 3);
    struct Invalid { unsigned off; uint32_t flip; };
    for (Invalid change : {Invalid{0x20, 1}, {0x20, 1u << 27}, {0x20, 1u << 30},
                           {0x20, 7u << 9}, {0x24, high}, {0x24, 1u << 28},
                           {0x24, 1u << 16}, {0x24, 1}, {0x28, 1u << 12},
                           {0x28, 0x10}, {0, 8}, {0x48, 2}}) {
        Smmu io;
        io.at(change.off) ^= change.flip;
        reject(io, 1);
    }
    Smmu apps;
    apps.at(0x24) = 0x6000006e;
    reject(apps, 1);
    for (unsigned i = 0; i < 10; ++i) {
        Smmu io;
        io.at(bank(i)) = 1;
        reject(io, 2);
        io.at(bank(i)) = 0;
        for (uint32_t bit : {2u, 0x100u, 1u << 30, high}) {
            io.at(bank(i) + 0x58) = bit;
            reject(io, 2);
        }
    }
    unsigned comparisons = 0;
    for (bool extended : {false, true}) {
        handoffTests(extended);
        for (unsigned target : {0u, 1u, 10u, 3u << 16}) {
            Smmu io(extended);
            io.install(9, 3, 0xc00, target);
            reject(io, 3);
        }
        // Independent oracle: enumerate every concrete GPU/GMU stream ID.
        Smmu io(extended);
        for (unsigned mask : {0u, 1u, 4u, 0xc00u, 0x803u, 0xfffu}) {
            for (unsigned sid = 0; sid < 4096; ++sid) {
                bool overlap = false;
                for (unsigned base : {0u, 1u, 5u})
                    for (unsigned alias = base; alias < 4096; alias += 0x400)
                        if ((alias & ~mask) == (sid & ~mask)) overlap = true;
                io.install(9, sid, mask, 7);
                RadxaQ8BAdrenoSmmu lease{};
                CHECK(lease.claim(io) == !overlap && !io.writes);
                if (!overlap) CHECK(lease.kept == (1u << 9));
                ++comparisons;
            }
        }
        for (unsigned type : {bypass, fault}) {
            io.install(9, 0x805, 0, type);
            reject(io, 3);
        }
    }
    Smmu ex(true);
    ex.install(9, 0x8005, 0, 7);
    CHECK(RadxaQ8BAdrenoSmmu{}.claim(ex));
    ex.install(9, 0x8005, 0x8000, 7);
    reject(ex, 3);
    return comparisons;
}

// Keep disputed handoff assumptions reproducible independently of the
// baseline cases. Expose both false admissions and clock compatibility gaps.
unsigned probes() {
    unsigned findings = 0;
    auto risk = [&](bool observed, const char *message) {
        if (!observed) return;
        std::fprintf(stderr, "RISK: %s\n", message);
        ++findings;
    };
    Clocks vote;
    vote.warm();
    vote.reg[cx] |= 1; // CX is on thanks to a different voter.
    vote.lose = cx;
    risk(RadxaQ8BAdrenoPower{}.start(vote) && (vote.reg.at(cx) & 1), "CX SW_COLLAPSE still set");
    Clocks bus;
    bus.reg[memnoc] = high; // HW_CTL disabled, so OFF is a meaningful halt.
    bus.stuck = memnoc;
    risk(RadxaQ8BAdrenoPower{}.start(bus) && (bus.reg.at(memnoc) & high), "MEMNOC halted without HW_CTL");
    // clk_branch2_check_halt accepts NOC_FSM_STATUS=2 even with CLK_OFF.
    Clocks noc;
    noc.reg[snoc] = high | (2u << 28);
    noc.stuck = snoc;
    risk(!RadxaQ8BAdrenoPower{}.start(noc), "SNOC rejected with NoC FSM ON (CBCR 0xa0000001)");
    for (unsigned cmd : {gmuCmd, hubCmd}) {
        Clocks io;
        io.loseUpdate = cmd;
        risk(RadxaQ8BAdrenoPower{}.start(io) && io.rateKhz(cmd) == 19200,
             cmd == gmuCmd ? "GMU lost UPDATE, still on XO" : "HUB lost UPDATE, still on XO");
    }
    Smmu unreadable;
    unreadable.ttbr[7] = UINT64_MAX;
    risk(RadxaQ8BAdrenoSmmu{}.claim(unreadable), "CB7 TTBR0 returned all ones");
    Smmu width;
    width.at(0x28) |= 0xf;
    risk(RadxaQ8BAdrenoSmmu{}.claim(width), "ID2.IAS reserved, context output width invalid");
    for (unsigned off : {bank(7), smr(9), 0u}) {
        Smmu changed;
        changed.at(route(0)) = 0;
        changed.afterWrite = 1;
        changed.change = off;
        changed.changedValue = off == smr(9) ? 0x8c000005 : 1;
        risk(RadxaQ8BAdrenoSmmu{}.claim(changed), off == bank(7) ? "CB7 became active during claim" :
             off == smr(9) ? "new SID 5 conflict during claim" : "sCR0 changed during claim");
    }
    return findings;
}
} // namespace

int main(int argc, char **argv) {
    const bool strict = argc == 2 && !std::strcmp(argv[1], "--strict");
    if (argc > 1 && !strict) return 2;
    powerTests();
    const unsigned comparisons = admissionTests();
    const unsigned findings = probes();
    std::printf("Q8B power and SMMU baseline passed, %u masked comparisons, %u probe findings\n",
                comparisons, findings);
    return strict && findings ? 1 : 0;
}
