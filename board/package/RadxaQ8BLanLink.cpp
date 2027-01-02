// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B SC8280XP PCIe3a (domain 0004), Gen3 x2 to the TC9563 switch.
// Board wiring from sc8280xp-radxa-dragon-q8b.dts. Sequencing follows
// radxa/kernel d054b30afa13 gcc-sc8280xp, QMP v5, pcie-qcom 1.21.0
// and DesignWare 5.60a. Offsets are in bytes.
#include "RadxaQ8BLanLink.h"
#include "RadxaQ8BLanLinkPhy.h"
#ifndef RADXA_Q8B_PCIE_TEST
#include "RadxaQ8BPcieWindow.h"
#endif

namespace {
#ifndef RADXA_Q8B_PCIE_TEST
using Window = RadxaQ8BPcieWindow;
#endif

constexpr uint64_t dbiPA = 0x34000000, ecamPA = 0x480000000ull;
constexpr uint64_t slaveSize = 1ull << 63;
constexpr unsigned atuOffset = 0x1000;
constexpr uint32_t rootID = 0x010e17cb, high = 1u << 31;
constexpr uint32_t ltssmEnable = 1u << 8, flush = 1u << 11, l0 = 0x11, l1Idle = 0x14;
constexpr uint32_t blocker = 1u << 26;
// radxa/kernel d054b30afa13, pcie-qcom.c: cfg_sc8280xp_link_down and
// qcom_pcie_post_init_2_7_0 enable WR/RD in PARF_NO_SNOOP_OVERRIDE.
constexpr unsigned noSnoopOverride = 0x3d4;
constexpr uint32_t snoopMask = (1u << 1) | (1u << 3);
constexpr unsigned vote = 0x52010, coreBcr = 0xa0000, linkBcr = 0xa00f0;
// The DT pairs PHY_BCR with NOCSR_COM_PHY_BCR (reset IDs 25 and 24).
constexpr unsigned phyBcr = 0xa00e0, noCsrBcr = 0xa00fc;
constexpr unsigned pipeMux = 0xa005c, refClock = 0x8c038;

Window gcc, tcsr, parf, phy, dbi, resetBank, portBank, powerBank;
unsigned busy;
bool ready;
const char *failureStage;
bool retryTraining;

bool fail(const char *stage) {
    failureStage = stage;
    IOLog("[q8b-lan-link] failed %s\n", stage);
    return false;
}

bool matches(const Window &io, unsigned offset, uint32_t mask, uint32_t bits) {
    const uint32_t value = io.read(offset);
    return value != UINT32_MAX && (value & mask) == bits;
}

bool update(Window &io, unsigned offset, uint32_t mask, uint32_t bits) {
    const uint32_t old = io.read(offset);
    if (old == UINT32_MAX) return false;
    if ((old & mask) == bits) return true;
    io.write(offset, (old & ~mask) | bits);
    return matches(io, offset, mask, bits);
}

template <typename Check>
bool poll(Check check, unsigned attempts = 200, unsigned intervalUs = 10) {
    for (unsigned i = 0; i < attempts; ++i) {
        if (check()) return true;
        IODelay(intervalUs);
    }
    return false;
}

// A HW-gated NoC branch may signal CLK_OFF while idle. Only accept
// that state with a live FSM or an enabled hardware gate and branch vote.
bool running(unsigned offset, unsigned votes = 0, unsigned bit = 0) {
    const uint32_t value = gcc.read(offset);
    if (value == UINT32_MAX) return false;
    if (!(value & high) || ((value >> 28) & 7) == 2) return true;
    return votes && (value & 2) &&
           ((value & 1) || matches(gcc, votes, 1u << bit, 1u << bit));
}

bool fabricReady() {
    // Shared AGGRE_NOC_PCIE_4, SOUTH_SF and DDRSS_SF_TBU, read only.
    return running(0x6b1b8, 0x52000, 12) && running(0xbf13c, 0x52018, 13) &&
           running(0xa602c, 0x52000, 19);
}

bool coreReady() {
    return fabricReady() && matches(gcc, 0xa0004, high, high) &&
           running(0xa0028) && running(0xa0024, vote, 26) &&
           running(0xa001c, vote, 25) && running(0xa0014, vote, 24) && running(0xa0010);
}

bool canReadParf() {
    return coreReady() && matches(gcc, coreBcr, 1, 0) && matches(gcc, linkBcr, 1, 0);
}

bool enableSnooping() {
    return canReadParf() && update(parf, noSnoopOverride, snoopMask, snoopMask);
}

bool powerCore() {
    const uint32_t power = gcc.read(0xa0004);
    IOLog("[q8b-lan-link] gcc gdsc=%x bcr=%x/%x votes=%x aux=%x cfg=%x axi=%x/%x/%x\n",
          power, gcc.read(coreBcr), gcc.read(linkBcr), gcc.read(vote), gcc.read(0xa0028),
          gcc.read(0xa0024), gcc.read(0xa001c), gcc.read(0xa0014), gcc.read(0xa0010));
    if (power == UINT32_MAX || !fabricReady()) return fail("fabric");
    if (coreReady()) return true;
    if (!update(gcc, 0x52128, 1u << 4, 0) ||
        !poll([] { return matches(gcc, 0xa0004, high, high); })) return fail("GDSC");
    IODelay(1);
    // Retain FF, then vote for Q2A, slave, master, CFG and AUX.
    constexpr uint32_t branches = 0x1fu << 23;
    if (!update(gcc, 0xa0004, 1u << 11, 1u << 11) ||
        !update(gcc, vote, branches, branches) || !poll(coreReady)) return fail("core clocks");
    return true;
}

// Force the dedicated clock root on only for the RCG update. Restore
// the incoming force bit on timeout too. Shared PLLs stay firmware-owned.
bool setRate(unsigned cmd, uint32_t config) {
    constexpr uint32_t mask = 0x10371f;
    auto idle = [cmd] { return matches(gcc, cmd, 1, 0); };
    if (!poll(idle)) return false;
    if (matches(gcc, cmd + 4, mask, config)) return true;
    const uint32_t old = gcc.read(cmd);
    if (old == UINT32_MAX || !update(gcc, cmd, 2, 2)) return false;
    bool ok = poll([cmd] { return matches(gcc, cmd, high, 0); }) &&
              update(gcc, cmd + 4, mask, config);
    if (ok) {
        const uint32_t value = gcc.read(cmd);
        if (value != UINT32_MAX) gcc.write(cmd, value | 1);
        ok = value != UINT32_MAX && poll(idle) && matches(gcc, cmd + 4, mask, config);
    }
    return update(gcc, cmd, 2, old & 2) && ok;
}

struct Pin {
    Window &bank;
    unsigned offset;

    bool available(unsigned mux = 0) const {
        const uint32_t config = bank.read(offset);
        // Preserve other peripherals and GPIOs assigned to an external owner.
        return config != UINT32_MAX && (config & 0x1800) != 0x800 &&
               (!(config & 0x3c) || (config & 0x3c) == mux) && bank.read(offset + 4) != UINT32_MAX;
    }

    bool drivenHigh() const {
        return matches(bank, offset, 0x23c, 0x200) && matches(bank, offset + 4, 2, 2);
    }

    bool drive(bool level) const {
        // Latch first to avoid a reset or supply glitch when changing OE.
        return update(bank, offset + 4, 2, level ? 2 : 0) && update(bank, offset, 0x3ff, 0x200);
    }
};

constexpr Pin resx{resetBank, 0};  // GPIO108
constexpr Pin wake{portBank, 0}, clkreq{portBank, 0x2000}, perst{portBank, 0x3000}; // GPIO148,150,151
constexpr Pin vdd09{powerBank, 0}, vdd18{powerBank, 0x1000}; // GPIO160,161

bool preparePins() {
    if (!resetBank.open(0x0f16c000, 0x1000) || !portBank.open(0x0f194000, 0x4000) ||
        !powerBank.open(0x0f1a0000, 0x2000)) return fail("TLMM mapping");
    if (!resx.available() || !wake.available() || !clkreq.available(4) ||
        !perst.available() || !vdd09.available() || !vdd18.available()) return fail("TLMM owner");
    IOLog("[q8b-lan-link] TLMM perst=%x/%x resx=%x/%x rails=%x/%x\n",
          portBank.read(perst.offset), portBank.read(perst.offset + 4), resetBank.read(0),
          resetBank.read(4), powerBank.read(4), powerBank.read(0x1004));
    if (!perst.drive(false) || !update(portBank, clkreq.offset, 0x3ff, 7) ||
        !update(portBank, wake.offset, 0x3ff, 3)) return fail("PERST/CLKREQ/WAKE");
    IOSleep(1);
    return true;
}

bool powerSwitch() {
    // Keep UEFI's TC9563 state, including any I2C port programming, when
    // both fixed supplies and RESX are already high. PMC8280C GPIO4,
    // L6D and L4D remain firmware-managed. The cold path uses strap defaults.
    if (resx.drivenHigh() && vdd09.drivenHigh() && vdd18.drivenHigh()) return true;
    if (!resx.drive(false) || !vdd09.drive(true)) return false;
    IOSleep(1);
    if (!vdd18.drive(true)) return false;
    IOSleep(50);
    if (!resx.drive(true)) return false;
    IOSleep(10); // TC9563 oscillator stabilization
    return true;
}

uint64_t parfPair(unsigned offset) {
    const uint32_t lo = parf.read(offset), hi = parf.read(offset + 4);
    if (lo == UINT32_MAX || hi == UINT32_MAX) return UINT64_MAX;
    return (uint64_t(hi) << 32) | lo;
}

void writePair(unsigned offset, uint64_t value) {
    parf.write(offset, uint32_t(value));
    parf.write(offset + 4, uint32_t(value >> 32));
}

bool parfReady() {
    return matches(parf, 0, blocker, 0) && matches(parf, 0x1000, 0xf, 4) &&
           matches(parf, 0x40, 1, 0) && parfPair(0x350) == dbiPA &&
           parfPair(0x634) == dbiPA + atuOffset;
}

bool configureAddresses(uint64_t base, uint64_t size) {
    // The downstream ECAM at 0x480000000 is separate from the CPU DBI
    // and unrolled iATU apertures. Check both halves before the first load.
    writePair(0x350, base);
    writePair(0x634, base + atuOffset);
    writePair(0x358, size);
    return parfPair(0x350) == base && parfPair(0x634) == base + atuOffset &&
           parfPair(0x358) == size;
}

bool resetCore() {
    if (!update(gcc, coreBcr, 1, 1)) return false;
    IOSleep(1);
    if (!update(gcc, linkBcr, 1, 0) || !update(gcc, coreBcr, 1, 0)) return false;
    IOSleep(1);
    if (!canReadParf() || !matches(parf, 0x1b0, flush | ltssmEnable, 0) ||
        !matches(parf, 0, blocker, 0)) return false;
    return update(parf, 0x1000, 0xf, 4) && update(parf, 0x40, 1, 0) &&
           configureAddresses(dbiPA, slaveSize) && update(parf, 0, 1u << 29, 0) &&
           update(parf, 0x174, 0x10, 0x10) && update(parf, 0x20, 0x20, 0) &&
           update(parf, 0x1a8, high, high);
}

bool refReady() {
    return running(refClock) && running(0xa0040);
}

bool phyReady() {
    return matches(gcc, phyBcr, 1, 0) && matches(gcc, noCsrBcr, 1, 0) &&
           matches(gcc, pipeMux, 3, 0) && refReady() && running(0xa0030) && running(0xa0038) &&
           matches(phy, 0x244, 3, 3) && matches(phy, 0x240, 3, 3) &&
           matches(phy, 0x200, 1, 0) && matches(phy, 0x214, 0x40, 0);
}

bool canReadDbi() {
    return canReadParf() && matches(parf, 0x1b0, flush, 0) && parfReady() && phyReady();
}

void calibrate() {
    for (const auto &reg : radxa_q8b_pcie::gen3Common) phy.write(reg.offset, reg.value);
    for (unsigned lane = 0; lane < 2; ++lane) {
        const unsigned delta = lane * 0x800;
        phy.write(0x0ee4 + delta, lane ? 4 : 2);
        for (const auto &reg : radxa_q8b_pcie::gen3x2Lane) phy.write(reg.offset + delta, reg.value);
    }
    for (const auto &reg : radxa_q8b_pcie::gen3x2Pcs) phy.write(reg.offset, reg.value);
}

bool startPhy() {
    // CLKREF is shared with PCIe3b. Only enable it. Do not touch PHY B.
    if (!update(gcc, refClock, 1, 1) || !update(gcc, vote, 1u << 29, 1u << 29) ||
        !poll(refReady) || !canReadParf()) return fail("REF/RCHNG");
    const uint32_t reset = gcc.read(phyBcr);
    if (reset == UINT32_MAX) return fail("PHY reset");
    bool reuse = false;
    if (!(reset & 1)) {
        const uint32_t start = phy.read(0x244), power = phy.read(0x240);
        if (start == UINT32_MAX || power == UINT32_MAX) return fail("PCS");
        // START can remain set after a failed PLL lock. Retry that case
        // from a full PHY reset instead of preserving the stalled state.
        if ((start & power & 3) == 3) {
            const uint32_t swReset = phy.read(0x200), status = phy.read(0x214);
            if (swReset == UINT32_MAX || status == UINT32_MAX) return fail("PCS status");
            reuse = !(swReset & 1) && !(status & 0x40);
        }
    }
    IOLog("[q8b-lan-link] QMP reuse=%u reset=%x nocsr=%x\n", reuse, reset, gcc.read(noCsrBcr));
    if (!update(gcc, pipeMux, 3, 2) || (!reuse && !update(gcc, phyBcr, 1, 1)) ||
        !update(gcc, noCsrBcr, 1, 1)) return fail("QMP assert");
    IODelay(250);
    if (!update(gcc, phyBcr, 1, 0) || !canReadParf() || !refReady()) return fail("QMP release");
    if (!reuse) {
        if (!update(phy, 0x240, 3, 3)) return fail("QMP power");
        calibrate();
    }
    if (!update(gcc, pipeMux, 3, 0) || !update(gcc, vote, 1u << 28, 1u << 28) ||
        !update(gcc, 0x52018, 1u << 24, 1u << 24) ||
        !update(gcc, noCsrBcr, 1, 0)) return fail("PIPE votes");
    if (!reuse && (!update(phy, 0x200, 1, 0) || !update(phy, 0x244, 3, 3)))
        return fail("QMP start");
    IOSleep(1);
    if (poll([] { return canReadParf() && phyReady(); }, 50, 200)) return true;
    IOLog("[q8b-lan-link] QMP timeout pipe=%x div2=%x\n", gcc.read(0xa0030), gcc.read(0xa0038));
    return false;
}

bool rootReady() {
    return dbi.read(0) == rootID && matches(dbi, 0x0c, 0x7f0000, 0x10000) &&
           matches(dbi, 0x70, 0xff00ff, 0x420010);
}

bool configureLink() {
    if (!canReadDbi() || !rootReady()) return false;
    const uint32_t target = dbi.read(0xa0);
    if (uint16_t(target) == UINT16_MAX || !matches(dbi, 0x8bc, 1, 0)) return false;
    bool ok = update(dbi, 0x8bc, 1, 1);
    if (ok) {
        // Preserve Link Status 2 (W1C). Advertise x2 Gen3 without L0s.
        // Radxa's dw_pcie_link_set_max_link_width sets the port mode to
        // 0x3 for x2 and uses 1 in LINK_WIDTH_SPEED_CONTROL for all widths.
        dbi.write16(0xa0, uint16_t((target & ~15u) | 3));
        ok = matches(dbi, 0xa0, 15, 3) && update(dbi, 0x7c, 0x7ff, 0x23) &&
             update(dbi, 0x710, 0x3f00a0, 0x30020) && update(dbi, 0x80c, 0x1f00, 0x100);
    }
    if (!update(dbi, 0x8bc, 1, 0) || !ok) return false;
    const uint32_t speed = dbi.read(0x80c);
    if (speed == UINT32_MAX) return false;
    dbi.write(0x80c, speed | (1u << 17)); // directed speed change, self-clearing
    // qcom_pcie_common_set_equalization, Gen3 shadow bank.
    constexpr uint32_t feedback = 1u | (13u << 5) | (5u << 10) | (5u << 14);
    return update(dbi, 0x890, 0x03000001, 0) && update(dbi, 0x8ac, 0x3ffff, feedback) &&
           update(dbi, 0x8a8, 0x01ffff1f, 0);
}

bool linkUp(uint32_t *sample = nullptr) {
    if (!canReadParf() || !matches(parf, 0x1b0, flush | ltssmEnable | 0x3f, ltssmEnable | l0) ||
        !parfReady() || !phyReady() || dbi.read(0) != rootID) return false;
    const uint32_t link = dbi.read(0x80);
    if (sample) *sample = link;
    const uint32_t status = link >> 16;
    const unsigned speed = status & 15, width = (status >> 4) & 0x3f;
    // DLL active, training complete. A negotiated fallback is usable.
    return (status & 0x2800) == 0x2000 && speed >= 1 && speed <= 3 && (width == 1 || width == 2);
}

// Once handed off, probes may run with DMA active. Only verify the overrides.
bool dmaLinkUp() {
    return linkUp() && matches(parf, noSnoopOverride, snoopMask, snoopMask);
}

bool waitLink() {
    uint32_t link = 0;
    for (unsigned i = 0; i < 1000; ++i) {
        if (linkUp(&link)) {
            IOLog("[q8b-lan-link] up link=%x\n", link);
            return true;
        }
        IOSleep(1);
    }
    if (canReadParf())
        IOLog("[q8b-lan-link] timeout ltssm=%x last-link=%x\n", parf.read(0x1b0), link);
    return false;
}

bool train() {
    if (!preparePins()) return false;
    if (!setRate(0xa0064, 1) || !setRate(0xa0044, 0x605)) return fail("19.2/100 MHz");
    if (!resetCore()) return fail("core reset/PARF");
    if (!startPhy()) return false;
    if (!powerSwitch()) return fail("TC9563 rails/RESX");
    if (!enableSnooping() || !configureLink()) return fail("DBI setup");
    IOSleep(100);
    if (!canReadDbi()) return fail("pre-PERST clocks");
    if (!perst.drive(true)) return fail("PERST release");
    IOSleep(1);
    if (canReadDbi() && update(parf, 0x1b0, ltssmEnable, ltssmEnable) && waitLink()) {
        IOSleep(100); // conventional reset recovery before the first downstream access
        if (dmaLinkUp()) return true;
    }
    if (canReadParf()) update(parf, 0x1b0, ltssmEnable, 0);
    perst.drive(false);
    // If clocks disappeared, LTSSM may still show the previous L0 while
    // PERST is asserted. Only a fresh training cycle can hand off this port.
    retryTraining = true;
    return fail("training");
}

bool acquireLink() {
    if (!gcc.open(0x00100000, 0xc0000) || !tcsr.open(0x01fca000, 0x1000) ||
        !parf.open(0x01c10000, 0x3000) || !phy.open(0x01c14000, 0x2000) ||
        !dbi.open(dbiPA, 0x2000)) return fail("mapping");
    // Q8B requires PCIe3a/3b bifurcation. Changing the shared TCSR
    // selector requires firmware coordination and would affect PCIe3b.
    if (!matches(tcsr, 0x44, 2, 0)) return fail("TCSR x2 split");
    if (!powerCore()) return false;
    const uint32_t reset = gcc.read(coreBcr), down = gcc.read(linkBcr);
    if (reset == UINT32_MAX || down == UINT32_MAX) return fail("BCR");
    if (retryTraining || ((reset | down) & 1)) return train();
    if (!canReadParf()) return fail("PARF clocks");
    const uint32_t state = parf.read(0x1b0), sys = parf.read(0);
    const uint64_t base = parfPair(0x350), atu = parfPair(0x634), size = parfPair(0x358);
    IOLog("[q8b-lan-link] handoff ltssm=%x sys=%x dbi=%llx atu=%llx size=%llx\n",
          state, sys, base, atu, size);
    if ((state & flush) || sys == UINT32_MAX || base == UINT64_MAX ||
        atu == UINT64_MAX || size == UINT64_MAX) return fail("PARF state");
    if (!(state & ltssmEnable)) {
        if ((state & 0x3f) || (sys & blocker)) return fail("ambiguous LTSSM");
        return train();
    }
    if (!matches(parf, 0x1000, 0xf, 4) || !matches(parf, 0x40, 1, 0) || !phyReady()) {
        IOLog("[q8b-lan-link] firmware rst=%x/%x ref=%x rchng=%x mux=%x pipe=%x/%x\n",
              gcc.read(phyBcr), gcc.read(noCsrBcr), gcc.read(refClock), gcc.read(0xa0040),
              gcc.read(pipeMux), gcc.read(0xa0030), gcc.read(0xa0038));
        return fail("firmware RC/PHY");
    }
    // A firmware ECAM decoder with the outbound blocker armed needs a
    // controller reset. Leave an unknown blocker or address pair alone.
    if (sys & blocker) {
        // Q8B trial 168 handed off LTSSM 0x114 (L1_IDLE) and SYS_CTRL
        // 0xe400361c. Ignore bit 31 only for this decoder signature. The
        // caller still needs a newly trained L0 and active DLL to use DBI.
        const bool knownState = state == (ltssmEnable | l0) || state == (ltssmEnable | l1Idle);
        if ((sys & ~high) == 0x6400361c && knownState && base == ecamPA &&
            atu == ecamPA + atuOffset && size == (0x200ull << 32)) return train();
        return fail("firmware blocker");
    }
    const bool rebase = (state & 0x3f) == l0 && (base == 0 || base == ecamPA) &&
                        atu == base + atuOffset;
    if ((!rebase || configureAddresses(dbiPA, slaveSize)) && canReadDbi() &&
        rootReady() && waitLink() && enableSnooping()) return true;
    // A failed live handoff must not strand firmware at a half-written
    // address pair. Roll back only while the port is still accessible.
    if (rebase && canReadParf() && matches(parf, 0, blocker, 0) &&
        matches(parf, 0x1b0, flush, 0) && !configureAddresses(base, size)) {
        return fail("decoder restore");
    }
    return fail("firmware DBI/link");
}
}

uintptr_t radxa_q8b_lan_link_start() {
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return 0;
    failureStage = nullptr;
    const bool started = __atomic_load_n(&ready, __ATOMIC_ACQUIRE);
    const bool ok = started ? dmaLinkUp() : acquireLink();
    if (ok && !started) {
        retryTraining = false;
        __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
    }
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return ok ? dbi.va : 0;
}

bool radxa_q8b_lan_link_up() {
    return __atomic_load_n(&ready, __ATOMIC_ACQUIRE) && dmaLinkUp();
}

const char *radxa_q8b_lan_link_failure() {
    return failureStage;
}
