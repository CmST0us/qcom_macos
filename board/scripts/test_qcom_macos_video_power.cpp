// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone C++17 host test. Only the three MMIO/delay primitives are replaced.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <vector>

namespace {
void check(bool ok, const char *condition, int line) {
    if (ok) return;
    std::fprintf(stderr, "video power line %d: %s\n", line, condition);
    std::abort();
}
#define CHECK(expr) check((expr), #expr, __LINE__)

// Independent register list. Unknown accesses include PLL1, MVS1, block
// resets, the SM8350 XO offset and writes past either mapped window.
constexpr unsigned gccAhb = 0x28004, axi = 0x28010, gccXo = 0x28028;
constexpr unsigned pll = 0x42c, user = 0x438, op = 0x464;
constexpr unsigned cmd = 0xb94, cfg = 0xb98, venus = 0xbf8, core = 0xc34;
constexpr unsigned codec = 0xd18, hw = 0xd34, ahb = 0xe58, xo = 0xf34;
constexpr uint32_t high = 1u << 31, keep = 1u << 25;
constexpr uint32_t latch = 1u << 14, ack = 1u << 13;
alignas(4) uint8_t gccWindow[4], ccWindow[4];

struct Model {
    std::map<unsigned, uint32_t> reg = {
        {gccAhb, high}, {gccXo, high}, {axi, high | 2}, {ahb, high}, {xo, high},
        {venus, keep | 5}, {codec, keep | 5}, {core, high}, {hw, high},
        {0xc54, 0x101}, {0xd54, 0x202}, {cmd, high}, {cfg, keep | 1},
        {pll, 0}, {op, 0}, {user, keep}, {0x430, 0}, {0x434, 0}, {0x46c, 0},
        {0x444, 0}, {0x448, 0}, {0x44c, 0}, {0x43c, 0}, {0x458, 0}
    };
    unsigned elapsed = 0, reads = 0, runs = 0;
    unsigned badRead = 0, stuck = 0, drop = 0, stuckUpdate = 0, updates = 0;
    bool hiddenRequests = false, hardwareIdle = true, fast = false;
    unsigned latches = 0, stableAt = 0;
    uint64_t pllHz = 0;
    uint32_t active = 1;
    std::vector<unsigned> writes;
    std::map<unsigned, unsigned> due;
    std::map<unsigned, unsigned> resetStart;
    std::vector<unsigned> resets;

    // Lucid rate registers are shadows once the PLL is out of reset.
    void loadRate() {
        const uint64_t multiplier = ((reg[0x430] & 0xffff) << 16) | (reg[0x46c] & 0xffff);
        pllHz = 19200000 * multiplier / 65536;
    }

    void access(volatile uint8_t *base, unsigned offset) {
        CHECK(reg.count(offset) == 1);
        CHECK(base == (offset >= 0x10000 ? gccWindow : ccWindow));
        if (base == ccWindow) {
            CHECK((reg[gccAhb] & (high | 1)) == 1);
            CHECK((reg[gccXo] & (high | 1)) == 1);
        }
    }

    void tick(unsigned us) {
        elapsed += us;
        CHECK(elapsed < 30000);
        for (auto &event : due) {
            const unsigned addr = event.first;
            if (!event.second || event.second > elapsed || addr == stuck) continue;
            auto &value = reg.at(addr);
            if (addr == cmd && (value & 1) && updates == stuckUpdate) continue;
            event.second = 0;
            if (addr == cmd) {
                value &= ~high;
                if (value & 1) {
                    active = reg[cfg] & 0x10371f;
                    value &= ~0x11u;
                }
            } else if (addr == pll && (value & latch)) {
                loadRate();
                value |= ack;
            } else if (addr == pll) {
                value |= high | (1u << 11);
            } else if (addr == codec || addr == venus) {
                if ((value & 1) || ((value & 2) && hardwareIdle)) value &= ~high;
                else value |= high;
            } else if (value & 1) {
                value &= ~high;
            } else {
                value |= high;
            }
        }
    }

    void branch(unsigned addr, uint32_t value) {
        const uint32_t old = reg[addr];
        CHECK(!((old ^ value) & ~((addr == axi || addr == core) ? 5u : 1u)));
        if ((old ^ value) & 4) {
            CHECK((reg[venus] & (high | 0x800)) == (high | 0x800));
            CHECK(!(value & 1));
            if (value & 4) {
                resetStart[addr] = elapsed;
            } else {
                CHECK(elapsed - resetStart.at(addr) >= 400);
                resets.push_back(addr);
            }
        }
        if (value & 1) {
            if (addr == axi) CHECK(resets.size() >= 2 && resets.back() == core);
            if (addr == core || addr == hw) {
                CHECK(active == 0x101 && !(reg[cmd] & 0x13));
                CHECK((reg[pll] & (high | 5)) == (high | 5));
                CHECK(pllHz / ((reg[0xc54] & 15) + 1) == (fast ? 840000000 : 360000000));
                CHECK(pllHz / ((reg[0xd54] & 15) + 1) == (fast ? 560000000 : 240000000));
                CHECK(reg[axi] & 1);
                reg[cmd] &= ~high;
            }
            if (addr == hw) CHECK((reg[codec] & (high | 0x803)) == (high | 0x800));
        } else if ((old & 1) && addr == hw) {
            CHECK((reg[codec] & (high | 3)) == high);
        }
        reg[addr] = value;
        // AXI0 is HALT_SKIP. Simulate an idle, hardware-gated MVS0 too.
        if (addr != axi && !(addr == hw && (value & 2))) due[addr] = elapsed + 3;
    }

    void write(unsigned addr, uint32_t value) {
        CHECK(addr != 0xc54 && addr != 0xd54);
        writes.push_back(addr);
        if (writes.size() == drop) return;
        auto &old = reg.at(addr);
        if (addr == venus || addr == codec) {
            CHECK(!((old ^ value) & ~0xfff807u));
            if ((old & 1) && !(value & 1)) {
                CHECK((value & 0xfff006) == 0x282000);
                if (addr == codec) CHECK(reg[core] & 1);
            }
            if (addr == venus && (value & 1)) {
                CHECK(!(reg[axi] & 1) && !(reg[core] & 1) && !(reg[codec] & high));
            }
            if (addr == codec && (value & 1)) CHECK(!(reg[hw] & 1));
            if (value & 2) CHECK(addr == codec && (reg[hw] & 1));
            if ((old ^ value) & 3) due[addr] = elapsed + ((value & 2) ? 1 : 4);
        } else if (addr == cfg) {
            CHECK((reg[cmd] & (high | 3)) == 2);
            CHECK(!((old ^ value) & ~0x10371fu));
            CHECK(!(reg[core] & 1) && !(reg[hw] & 1));
            if ((value & 0x10371f) != active) reg[cmd] |= 16;
        } else if (addr == cmd) {
            CHECK(!(old & 1));
            if (value & 1) {
                CHECK((old & 2) && (value & 2));
                ++updates;
            }
            old = (old & ~3u) | (value & 3);
            if (value & 2) due[cmd] = elapsed + 3;
            else old |= high;
            return;
        } else if (addr >= pll && addr <= 0x46c) {
            CHECK(active == 0);
            if (addr == op && value) {
                CHECK((reg[pll] & (latch | 4)) == 4 && elapsed >= stableAt);
                CHECK(pllHz == (fast ? 1680000000 : 720000000));
                ++runs;
                // Model a failed lock if a required analog write was lost.
                if (reg[0x444] == 0x20485699 && reg[0x448] == 0x2261 &&
                    reg[0x44c] == 0x2a9a699c && reg[0x458] == 0x01800000)
                    due[pll] = elapsed + 7;
            } else if (addr == op) {
                CHECK(!(reg[pll] & 1));
                reg[pll] &= ~high;
                due[pll] = 0;
            } else if (addr == pll) {
                if (!(old & 4) && (value & 4)) loadRate();
                if ((old ^ value) & latch) {
                    CHECK(!reg[op] && !(value & 1) && (value & 4));
                    if (value & latch) {
                        ++latches;
                        due[pll] = elapsed + 1;
                    } else {
                        if (old & ack) stableAt = elapsed + 100;
                        value &= ~ack;
                        due[pll] = 0;
                    }
                }
                if (value & 1) CHECK((old & high) && (reg[user] & 7) == 7);
            } else if (addr != user) {
                CHECK(!reg[op] && !(reg[pll] & 1));
            }
        } else {
            branch(addr, value);
            return;
        }
        old = value;
    }

    void off() {
        CHECK(!(reg[axi] & 5) && !(reg[core] & 5) && !(reg[hw] & 1));
        CHECK((reg[venus] & (high | 3)) == 1 && (reg[codec] & (high | 3)) == 1);
        CHECK(!(reg[pll] & (latch | ack | 1)) && !reg[op] && !(reg[user] & 7));
        CHECK(active == 0 && !(reg[cmd] & 0x13));
    }
};
Model model;

namespace RadxaQ8BVideoPowerTestIO {
uint32_t read(volatile uint8_t *base, unsigned offset) {
    model.access(base, offset);
    if (++model.reads == model.badRead) return UINT32_MAX;
    if (model.hiddenRequests && (offset == ahb || offset == xo))
        return model.reg.at(offset) & ~1u;
    return model.reg.at(offset);
}
void write(volatile uint8_t *base, unsigned offset, uint32_t value) {
    model.access(base, offset);
    model.write(offset, value);
}
void delay(unsigned us) { model.tick(us); }
}
}

#define QCOM_MACOS_VIDEO_POWER_TEST
#include "../package/RadxaQ8BVideoPower.h"

namespace {
using Power = RadxaQ8BVideoPower;

void setup(Power &power, bool fast = false) {
    model = Model{};
    model.fast = fast;
    CHECK(power.setup(gccWindow, ccWindow, fast));
    CHECK(!model.reads && model.writes.empty());
}

void cycle(Power &power) {
    CHECK(power.controllerOn() == 0);
    CHECK(power.hardwareOn() == 0);
    CHECK(power.hwmode() == 0);
    CHECK(!(model.reg[codec] & high) && (model.reg[codec] & 2));
    power.hardwareOff();
    CHECK((model.reg[codec] & (high | 3)) == 1);
    CHECK(model.reg[core] & 1);
    power.controllerOff();
    CHECK(!power.stage && !power.status);
}

void coldAndResume(bool fast) {
    Power power;
    setup(power, fast);
    cycle(power);
    model.off();
    CHECK(model.runs == 2 && !model.latches);
    CHECK(model.reg[0x430] == (fast ? 0x57u : 0x25u) && model.reg[0x46c] == 0x8000);
    CHECK(model.reg[0x434] == 0x44 && model.reg[0x444] == 0x20485699);
    CHECK(model.reg[0x448] == 0x2261 && model.reg[0x44c] == 0x2a9a699c);
    CHECK(model.reg[0x43c] == 0x805 && model.reg[0x458] == 0x01800000);
    CHECK(model.reg[user] == keep && model.reg[cfg] == keep);
    for (unsigned addr : {gccAhb, gccXo, ahb, xo}) CHECK(model.reg[addr] == 1);
    const auto writes = model.writes.size();
    power.hardwareOff();
    power.controllerOff();
    CHECK(model.writes.size() == writes);
    model.reg[hw] |= 2;
    cycle(power);
    model.off();
    CHECK(model.runs == 3 && !model.latches);
    for (auto i = writes; i < model.writes.size(); ++i) {
        const unsigned addr = model.writes[i];
        if (addr >= pll && addr <= 0x46c) CHECK(addr == pll || addr == op || addr == user);
    }
    CHECK(model.resets == std::vector<unsigned>({axi, core, axi, core}));
    model.stuck = pll;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::PllLock);
    model.off();
    model.stuck = 0;
    cycle(power);
    model.off();
    CHECK(model.runs == 5 && !model.latches);

    // Losing VideoCC state in suspend requires cold calibration again.
    model.reg[pll] = model.reg[0x430] = model.reg[0x46c] = 0;
    model.pllHz = 0;
    cycle(power);
    model.off();
    CHECK(model.runs == 7 && !model.latches);
}

void standbyRateChange() {
    Power power;
    model = Model{};
    CHECK(power.setup(gccWindow, ccWindow));
    CHECK(!power.controllerOn());
    CHECK(!power.setup(gccWindow, ccWindow, true));
    power.controllerOff();
    model.off();
    CHECK(model.pllHz == 720000000);

    CHECK(power.setup(gccWindow, ccWindow, true));
    model.fast = true;
    model.stuck = pll;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::PllLatch);
    CHECK((power.status & (latch | ack)) == latch);
    model.off();
    CHECK(model.reg[0x430] == 0x57 && model.pllHz == 720000000);
    CHECK(model.latches == 1 && model.runs == 2);
    model.stuck = 0;
    cycle(power);
    model.off();
    CHECK(model.latches == 2 && model.runs == 3 && model.pllHz == 1680000000);

    CHECK(power.setup(gccWindow, ccWindow));
    model.fast = false;
    cycle(power);
    model.off();
    CHECK(model.latches == 3 && model.runs == 4 && model.pllHz == 720000000);

    // An incorrect fractional multiplier alone also needs a latch.
    model.reg[0x46c] = 0x4000;
    model.loadRate();
    cycle(power);
    model.off();
    CHECK(model.latches == 4 && model.pllHz == 720000000);
}

void videoAhbReadback() {
    Power power;
    setup(power);
    model.hiddenRequests = true;
    model.reg[ahb] = 0;
    cycle(power);
    model.off();
    CHECK(model.reg[ahb] == 1 && model.reg[xo] == 1);
    setup(power);
    model.hiddenRequests = true;
    model.stuck = ahb;
    CHECK(power.controllerOn() == -EIO);
    CHECK(power.stage == Power::VideoAhb && power.status == high);
    CHECK(model.reg[xo] == 1 && model.resets.empty());
}

void linuxRunningState(bool fast) {
    // Q8B Linux 7.0.11+, simultaneous 1080p encode and decode. Keep the
    // measured branch wait fields and GDSC status bits across our cycle.
    Power power;
    setup(power, fast);
    model.hardwareIdle = false;
    model.hiddenRequests = true;
    model.reg[ahb] = model.reg[xo] = 0;
    model.reg[0xc54] = 1;
    model.reg[0xd54] = 2;
    model.reg[venus] = model.reg[codec] = 0x78000001;
    model.reg[core] = model.reg[hw] = high | 0x220;
    model.reg[cfg] = 1;
    model.reg[pll] = 0x1000;
    model.reg[user] = 0;
    CHECK(!power.controllerOn() && !power.hardwareOn() && !power.hwmode());
    CHECK(model.reg[cmd] == 0 && model.reg[cfg] == 0x101);
    CHECK(model.reg[venus] == 0xf8282800 && model.reg[codec] == 0xf8282802);
    CHECK(model.reg[core] == 0x221 && model.reg[hw] == 0x221);
    CHECK(model.reg[pll] == 0x80801805 && model.reg[user] == 7 && model.reg[op] == 1);
    // Linux's loaded 560 MHz OPP uses L=0x57, the 240 MHz baseline uses L=0x25.
    CHECK(model.reg[0x430] == (fast ? 0x57u : 0x25u) && model.reg[0x46c] == 0x8000);
    power.hardwareOff();
    power.controllerOff();
    CHECK(!power.stage);
    model.off();

    model.reg[pll] = 0x80801805;
    model.reg[0x430] = 0x57;
    model.reg[op] = 1;
    model.reg[user] = 7;
    model.reg[core] = model.reg[hw] = 0x221;
    model.reg[venus] = 0xf8282800;
    model.reg[codec] = 0xf8282802;
    model.reg[cmd] = 0;
    model.reg[cfg] = model.active = 0x101;
    const auto snapshot = model.reg;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::CheckCore);
    CHECK(power.status == 0x221 && model.reg == snapshot);
}

void rejectUnsafeHandoff(bool fast) {
    Power power;
    CHECK(!power.setup(nullptr, ccWindow) && power.stage == Power::Mapping);
    CHECK(!power.setup(gccWindow, gccWindow));
    CHECK(!power.setup(gccWindow, ccWindow + 1));
    CHECK(power.controllerOn() == -EINVAL);
    setup(power, fast);
    CHECK(power.hardwareOn() == -EINVAL && power.hwmode() == -EINVAL);
    CHECK(!model.reads && model.writes.empty());
    for (unsigned addr : {axi, core, hw, 0xc54u, 0xd54u}) {
        setup(power, fast);
        model.reg[addr] ^= 1;
        CHECK(power.controllerOn() == -EIO && power.status == model.reg[addr]);
        if (addr == 0xc54) CHECK(power.stage == Power::CoreDivider);
        if (addr == 0xd54) CHECK(power.stage == Power::CodecDivider);
        CHECK(model.resets.empty() && !model.updates);
    }
    setup(power, fast);
    model.reg[user] |= 1u << 21;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::PllCheck);
    CHECK(!model.runs && !model.reg[0x430]);
    setup(power, fast);
    model.reg[pll] = high | 5;
    model.reg[op] = model.reg[user] = 1;
    model.reg[0x430] = fast ? 0x57 : 0x25;
    model.reg[0x46c] = 0x8000;
    model.loadRate();
    cycle(power);
    CHECK(!model.runs && model.reg[pll] == (high | 5));
    model.reg[0x46c] = 0x4000;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::PllCheck);
    CHECK(power.status == 0x4000);
    model.reg[0x46c] = 0x8000;
    model.reg[0x430] = fast ? 0x25 : 0x57;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::PllCheck);
    CHECK(power.status == model.reg[0x430] && model.reg[pll] == (high | 5));
    for (unsigned addr : model.writes) CHECK(addr < pll || addr > 0x46c);
}

void timeoutAndRetry(bool fast) {
    Power power;
    for (unsigned addr : {gccAhb, gccXo, ahb, xo, venus, pll, core, codec, hw}) {
        setup(power, fast);
        model.stuck = addr;
        if (addr == codec || addr == hw) {
            CHECK(!power.controllerOn() && power.hardwareOn() == -EIO);
            CHECK(power.stage == (addr == hw ? Power::CodecClock : Power::CodecPower));
        } else {
            CHECK(power.controllerOn() == -EIO);
        }
        const uint32_t stage = power.stage, status = power.status;
        CHECK(stage && model.elapsed < 5000);
        power.controllerOff();
        CHECK(stage == power.stage && status == power.status);
        model.stuck = 0;
        cycle(power);
        model.off();
    }
    setup(power, fast);
    model.stuckUpdate = 2;
    CHECK(power.controllerOn() == -EIO && power.stage == Power::RootSelect);
    CHECK((power.status & 1) && (model.reg[pll] & 1) && !(model.reg[core] & 1));
    model.stuckUpdate = 0;
    power.controllerOff();
    model.off();
    cycle(power);
    model.off();

    setup(power, fast);
    CHECK(!power.controllerOn() && !power.hardwareOn() && !power.hwmode());
    model.stuck = codec;
    power.hardwareOff();
    CHECK(power.stage == Power::SoftwareMode && !(power.status & high));
    power.controllerOff();
    CHECK(!power.idle() && (model.reg[hw] & 1) && (model.reg[core] & 1));
    model.stuck = 0;
    power.controllerOff();
    CHECK(power.idle() && power.stage == Power::SoftwareMode);
    model.off();
}

void singleFaults(bool fast, bool retune) {
    Power power;
    setup(power, retune ? !fast : fast);
    if (retune) {
        cycle(power);
        model.off();
        // Retain the calibrated PLL across a fresh controller mapping.
        const auto saved = model.reg;
        setup(power, fast);
        for (const auto &[addr, value] : saved) {
            if (addr >= pll && addr <= 0x46c) model.reg[addr] = value;
        }
        model.loadRate();
    }
    const Model initial = model;
    cycle(power);
    const unsigned reads = model.reads;
    const unsigned writes = static_cast<unsigned>(model.writes.size());
    for (unsigned i = 1; i <= reads + writes; ++i) {
        Power trial;
        model = initial;
        CHECK(trial.setup(gccWindow, ccWindow, fast));
        if (i <= reads) model.badRead = i;
        else model.drop = i - reads;
        if (!trial.controllerOn() && !trial.hardwareOn()) (void)trial.hwmode();
        trial.hardwareOff();
        trial.controllerOff();
        CHECK(trial.stage);
        if (i <= reads) CHECK(trial.status == UINT32_MAX);
        trial.controllerOff();
        CHECK(trial.idle());
        CHECK(!(model.reg[cmd] & 0x13));
        CHECK(!(model.reg[core] & 5) && !(model.reg[axi] & 5) && !(model.reg[hw] & 1));
        CHECK(!(model.reg[pll] & (latch | ack | 1)) && !model.reg[op]);
        CHECK(!((model.reg[codec] | model.reg[venus]) & high));
        cycle(trial);
        model.off();
    }
    std::printf("%u MHz %s: injected %u invalid reads and %u dropped writes, one per cycle\n",
                fast ? 560u : 240u, retune ? "standby retune" : "cold", reads, writes);
}
}

int main() {
    videoAhbReadback();
    standbyRateChange();
    for (bool fast : {false, true}) {
        coldAndResume(fast);
        linuxRunningState(fast);
        rejectUnsafeHandoff(fast);
        timeoutAndRetry(fast);
        singleFaults(fast, false);
        singleFaults(fast, true);
    }
    std::puts("Q8B video power: cold boot, resume, handoff, rollback and fault injection passed");
}
