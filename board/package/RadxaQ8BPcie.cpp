// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B E-key slot, SC8280XP PCIe4 (Linux domain 0006), single Gen2 lane.
// Board addresses come from the captured sc8280xp-radxa-dragon-q8b.dts.
// Sequencing follows gcc-sc8280xp, phy-qcom-qmp-pcie, pcie-qcom (1.21.0)
// and the DesignWare host controller. All register offsets are in bytes.
#include "RadxaQ8BPcie.h"
#include "RadxaQ8BPciePhy.h"
#ifndef RADXA_Q8B_PCIE_TEST
#include "RadxaQ8BPcieWindow.h"
#endif

#include "RadxaQ8BPcieOutbound.h"

namespace {
#ifndef RADXA_Q8B_PCIE_TEST
using Window = RadxaQ8BPcieWindow;
#endif

constexpr uint32_t dbiPA = 0x30000000, atuOffset = 0x1000;
constexpr uint64_t ecamPA = 0x400000000ull, cfgPA = ecamPA + 0x100000;
constexpr uint64_t barPA = 0x410000000ull;
constexpr uint32_t barBus = 0x40000000, mtBar0Size = 0x200000, mtBar2Size = 0x8000;
constexpr uint32_t axBar0Size = 0x4000;
constexpr uint32_t rootID = 0x010e17cb, mtWifiID = 0x792514c3, axWifiID = 0x27258086;
constexpr uint32_t high = 1u << 31, ltssmEnable = 1u << 8;
constexpr uint16_t memory = 2, master = 4, intxDisable = 0x400;
constexpr unsigned perst = (141 - 132) * 0x1000;
constexpr unsigned clkreq = (140 - 132) * 0x1000;
constexpr unsigned wake = (139 - 132) * 0x1000;
constexpr unsigned wlan = (134 - 132) * 0x1000;

Window gcc, pins, parf, phy, dbi, ep, bar;
unsigned busy;
bool ready;
uint32_t detectedID, detectedSubsys;
unsigned epExpressCap;

bool isAx210() { return detectedID == axWifiID; }
uint32_t activeBar0Size() { return isAx210() ? axBar0Size : mtBar0Size; }
uint32_t activeBridgeWindow() { return isAx210() ? 0x40004000u : 0x40204000u; }
uint16_t activeEpCommand(bool enableMaster) {
    uint16_t cmd = memory | (enableMaster ? master : 0);
    if (isAx210()) cmd |= intxDisable;
    return cmd;
}

bool fail(const char *stage) {
    IOLog("[q8b-pcie] failed %s\n", stage);
    return false;
}

bool matches(const Window &io, unsigned offset, uint32_t mask, uint32_t expected) {
    const uint32_t value = io.read(offset);
    return value != UINT32_MAX && (value & mask) == expected;
}

bool update(Window &io, unsigned offset, uint32_t mask, uint32_t bits) {
    const uint32_t old = io.read(offset);
    if (old == UINT32_MAX) return false;
    if ((old & mask) == bits) return true;
    io.write(offset, (old & ~mask) | bits);
    return matches(io, offset, mask, bits);
}

bool waitBits(const Window &io, unsigned offset, uint32_t mask, uint32_t expected,
              unsigned attempts = 200) {
    for (unsigned i = 0; i < attempts; ++i) {
        const uint32_t value = io.read(offset);
        if (value == UINT32_MAX) break;
        if ((value & mask) == expected) return true;
        IODelay(10);
    }
    IOLog("[q8b-pcie] timeout +%x=%x mask=%x want=%x\n", offset, io.read(offset), mask, expected);
    return false;
}

// Clock-off can describe a HW-gated idle fabric. Accept a live NoC FSM or
// an enabled gated branch. AGGRE_NOC_PCIE_4, SOUTH_SF and DDRSS_SF_TBU are
// shared by several controllers, even though the first name contains "4".
bool running(unsigned offset, unsigned voteReg = 0, unsigned bit = 0) {
    const uint32_t value = gcc.read(offset);
    if (value == UINT32_MAX) return false;
    if (!(value & high) || ((value >> 28) & 7) == 2) return true;
    // HWCG may suppress CLK_ON while the AP's branch vote remains set.
    if (!voteReg || !(value & 2)) return false;
    return (value & 1) || matches(gcc, voteReg, 1u << bit, 1u << bit);
}

bool fabricReady() {
    return running(0x6b1b8, 0x52000, 12) && running(0xbf13c, 0x52018, 13) &&
           running(0xa602c, 0x52000, 19);
}

bool coreReady() {
    return matches(gcc, 0x6b004, high, high) && running(0x6b028) &&
           running(0x6b024, 0x52008, 2) && running(0x6b01c, 0x52008, 1) &&
           running(0x6b014, 0x52008, 0) && running(0x6b010) && running(0x6b084, 0x52020, 10);
}

bool powerCore() {
    const uint32_t power = gcc.read(0x6b004);
    IOLog("[q8b-pcie] gcc gdsc=%x bcr=%x vote=%x cfg=%x aux=%x axi=%x/%x fabric=%x/%x/%x\n",
          power, gcc.read(0x6b000), gcc.read(0x52008), gcc.read(0x6b024), gcc.read(0x6b028),
          gcc.read(0x6b014), gcc.read(0x6b01c), gcc.read(0x6b1b8), gcc.read(0xbf13c), gcc.read(0xa602c));
    if (power == UINT32_MAX || !fabricReady()) return fail("shared clocks");
    if (coreReady()) return true;

    // GDSC is votable. Only PCIe4's collapse and branch bits in the AP
    // vote words belong to this port. The caller serializes board GCC setup.
    if (!update(gcc, 0x52128, 1u << 6, 0) || !waitBits(gcc, 0x6b004, high, high))
        return fail("power vote");
    IODelay(1);
    if (!update(gcc, 0x6b004, 1u << 11, 1u << 11) ||
        !update(gcc, 0x52008, 0x2f, 0x2f) || !update(gcc, 0x52020, 1u << 10, 1u << 10))
        return fail("controller votes");
    for (unsigned i = 0; i < 200; ++i) {
        if (coreReady()) return true;
        IODelay(10);
    }
    return fail("controller clocks");
}

// Force the dedicated RCG on only for its update. Preserve the other CMD
// bits and let the branch votes take over again on both success and timeout.
bool setRate(unsigned cmd, uint32_t config) {
    constexpr uint32_t mask = (1u << 20) | 0x371f;
    if (!waitBits(gcc, cmd, 1, 0)) return false;
    if (matches(gcc, cmd + 4, mask, config)) return true;
    const uint32_t force = gcc.read(cmd) & 2;
    if (!update(gcc, cmd, 2, 2)) return false;
    bool ok = waitBits(gcc, cmd, high, 0) && update(gcc, cmd + 4, mask, config);
    if (ok) {
        gcc.write(cmd, gcc.read(cmd) | 1);
        ok = waitBits(gcc, cmd, 1, 0) && matches(gcc, cmd + 4, mask, config);
    }
    return update(gcc, cmd, 2, force) && ok;
}

bool pin(unsigned offset, unsigned config, bool outputHigh = false) {
    const uint32_t old = pins.read(offset);
    // Refuse to take a pin assigned to another peripheral or an external
    // GPIO owner. Preload the output latch before enabling the driver.
    if (old == UINT32_MAX || ((old & 0x3c) && (old & 0x3c) != (config & 0x3c)) ||
        (old & 0x1800) == 0x800) return false;
    if ((config & 0x200) && !update(pins, offset + 4, 2, outputHigh ? 2 : 0)) return false;
    return update(pins, offset, 0x3ff, config);
}

bool parfReady() {
    // Never override a firmware outbound blocker or attempt a bus access
    // through it. Its enable lives in PARF_SYS_CTRL bit 26.
    return matches(parf, 0, 1u << 26, 0) && matches(parf, 0x1000, 0xf, 4) &&
           matches(parf, 0x40, 1, 0) &&
           parf.read(0x350) == dbiPA && !parf.read(0x354) &&
           parf.read(0x634) == dbiPA + atuOffset && !parf.read(0x638);
}

void controllerAddresses() {
    // qcom_pcie_configure_dbi_atu_base uses CPU physical addresses.
    // UEFI configures the separate ECAM aperture. Linux uses the low DBI window.
    parf.write(0x350, dbiPA);
    parf.write(0x354, 0);
    parf.write(0x634, dbiPA + atuOffset);
    parf.write(0x638, 0);
    parf.write(0x358, 0);
    parf.write(0x35c, high);
}

bool resetCore() {
    if (!update(gcc, 0x6b000, 1, 1) || !update(gcc, 0x6b300, 1, 1)) return false;
    IOSleep(1);
    if (!update(gcc, 0x6b300, 1, 0) || !update(gcc, 0x6b000, 1, 0)) return false;
    IOSleep(1);
    if (!coreReady() || !matches(parf, 0x1b0, ltssmEnable | 0x800, 0)) return false;
    parf.write(0x1000, 4);
    if (!update(parf, 0x40, 1, 0)) return false;
    controllerAddresses();
    return update(parf, 0, 1u << 29, 0) && update(parf, 0x174, 0x10, 0x10) &&
           update(parf, 0x20, 0x20, 0) && update(parf, 0x1a8, high, high) && parfReady();
}

bool phyRunning() {
    return matches(phy, 0x244, 3, 3) && matches(phy, 0x240, 3, 3) &&
           matches(phy, 0x200, 1, 0);
}

bool phyReady() {
    return matches(gcc, 0x6b308, 1, 0) && matches(gcc, 0x6b30c, 1, 0) &&
           matches(gcc, 0x6b05c, 3, 0) && phyRunning() && matches(phy, 0x214, 0x40, 0);
}

bool startPhy() {
    // A configured QMP can re-synchronize using only NOCSR. A full PHY
    // reset loses the bootloader's calibration and requires all 72 writes.
    const bool reuse = matches(gcc, 0x6b308, 1, 0) && phyRunning() && matches(phy, 0x214, 0x40, 0);
    IOLog("[q8b-pcie] QMP reuse=%u reset=%x nocsr=%x\n", reuse, gcc.read(0x6b308), gcc.read(0x6b30c));
    if (!update(gcc, 0x6b05c, 3, 2) || (!reuse && !update(gcc, 0x6b308, 1, 1)) ||
        !update(gcc, 0x6b30c, 1, 1)) return false;
    IODelay(250);
    if (!update(gcc, 0x6b308, 1, 0) || !update(gcc, 0x8c030, 1, 1) ||
        !update(gcc, 0x52000, 1u << 22, 1u << 22) ||
        !waitBits(gcc, 0x8c030, high, 0) || !waitBits(gcc, 0x6b040, high, 0)) return false;
    if (!reuse) {
        if (!update(phy, 0x240, 3, 3)) return false;
        for (const auto &reg : radxa_q8b_pcie::gen3Common) phy.write(reg.offset, reg.value);
        for (const auto &reg : radxa_q8b_pcie::gen3x1) phy.write(reg.offset, reg.value);
    }
    if (!update(gcc, 0x6b05c, 3, 0) || !update(gcc, 0x52008, 0x10, 0x10) ||
        !update(gcc, 0x52018, 1u << 16, 1u << 16) || !update(gcc, 0x6b30c, 1, 0)) return false;
    if (!reuse && (!update(phy, 0x200, 1, 0) || !update(phy, 0x244, 3, 3))) return false;
    IOSleep(1);
    const bool ok = waitBits(phy, 0x214, 0x40, 0, 1000) && phyReady();
    IOLog("[q8b-pcie] QMP status=%x pipe=%x div2=%x\n",
          phy.read(0x214), gcc.read(0x6b030), gcc.read(0x6b038));
    return ok;
}

// PCI_STATUS, Link Status and Link Status 2 have write-one-to-clear bits.
// Never replay the upper halfword when updating control registers.
bool setCommand(Window &device, uint16_t mask, uint16_t value) {
    const uint16_t old = uint16_t(device.read(4));
    if (old == UINT16_MAX) return false;
    const uint16_t next = (old & ~mask) | value;
    if (next != old) device.write16(4, next);
    return uint16_t(device.read(4)) == next;
}

bool rootReady() {
    return dbi.read(0) == rootID && matches(dbi, 0x0c, 0x7f0000, 0x10000) &&
           matches(dbi, 0x70, 0xf000ff, 0x400010);
}

bool linkUp() {
    if (!matches(parf, 0x1b0, 0x800 | ltssmEnable, ltssmEnable)) return false;
    const uint32_t status = dbi.read(0x80) >> 16;
    const unsigned speed = status & 15;
    // DLL active, training complete, x1. Gen1 fallback is usable.
    return (status & 0x2bf0) == 0x2010 && (speed == 1 || speed == 2);
}

bool waitLink() {
    for (unsigned i = 0; i < 1000; ++i) {
        if (linkUp()) {
            IOLog("[q8b-pcie] up ltssm=%x link=%x\n", parf.read(0x1b0), dbi.read(0x80));
            return true;
        }
        IOSleep(1);
    }
    IOLog("[q8b-pcie] down ltssm=%x link=%x debug=%x/%x\n",
          parf.read(0x1b0), dbi.read(0x80), dbi.read(0x728), dbi.read(0x72c));
    return false;
}

bool configureLink() {
    if (!rootReady() || !setCommand(dbi, memory | master, 0)) return false;
    const uint16_t target = uint16_t(dbi.read(0xa0));
    if (target == UINT16_MAX || !matches(dbi, 0x8bc, 1, 0)) return false;
    // Temporarily permit the DWC host to advertise the board's actual
    // width and maximum rate, with the SC8280XP no-L0s quirk.
    bool configured = update(dbi, 0x8bc, 1, 1);
    if (configured) {
        dbi.write16(0xa0, (target & ~15u) | 2);
        configured = matches(dbi, 0xa0, 15, 2) && update(dbi, 0x7c, 0x7ff, 0x12) &&
                     update(dbi, 0x710, 0x3f00a0, 0x10020) && update(dbi, 0x80c, 0x1f00, 0x100);
    }
    if (!update(dbi, 0x8bc, 1, 0) || !configured) return false;
    dbi.write(0x80c, dbi.read(0x80c) | (1u << 17));
    return true;
}

bool train() {
    // PMR735A GPIO1 supplies the whole E-key card. Boot firmware must
    // maintain it, S10B and L6D/L4D. Only W_DISABLE1# is Wi-Fi's to drive.
    if (!pins.open(0x0f184000, 0xc000)) return fail("TLMM mapping");
    IOLog("[q8b-pcie] TLMM perst=%x/%x clk=%x wake=%x wlan=%x/%x\n",
          pins.read(perst), pins.read(perst + 4), pins.read(clkreq), pins.read(wake),
          pins.read(wlan), pins.read(wlan + 4));
    if (!pin(perst, 0x200) || !pin(clkreq, 7) ||
        !pin(wake, 3) || !pin(wlan, 0x200, true)) return fail("TLMM");
    if (!setRate(0x6b064, 1) || !setRate(0x6b044, 0x605)) return fail("AUX/RCHNG");
    if (!resetCore()) {
        IOLog("[q8b-pcie] after reset sys=%x ltssm=%x dbi=%x/%x atu=%x/%x\n",
              parf.read(0), parf.read(0x1b0), parf.read(0x354), parf.read(0x350),
              parf.read(0x638), parf.read(0x634));
        return fail("PARF");
    }
    if (!startPhy()) return fail("PHY");
    IOLog("[q8b-pcie] train root=%x hdr=%x cap=%x target=%x width=%x speed=%x\n",
          dbi.read(0), dbi.read(0xc), dbi.read(0x70), dbi.read(0xa0), dbi.read(0x710), dbi.read(0x80c));
    if (!configureLink()) return fail("DBI setup");
    IOSleep(100);
    if (!update(pins, perst + 4, 2, 2)) return fail("PERST");
    IOSleep(1);
    if (update(parf, 0x1b0, ltssmEnable, ltssmEnable) && waitLink()) {
        // PCIe conventional reset recovery time before the first CFG0.
        IOSleep(100);
        if (linkUp()) return true;
    }
    if (update(parf, 0x1b0, ltssmEnable, 0)) update(pins, perst + 4, 2, 0);
    return fail("training");
}

bool acquireLink() {
    if (!powerCore()) return false;
    const uint32_t reset = gcc.read(0x6b000), down = gcc.read(0x6b300);
    if (reset == UINT32_MAX || down == UINT32_MAX) return fail("BCR");
    if (!((reset | down) & 1)) {
        const uint32_t state = parf.read(0x1b0);
        IOLog("[q8b-pcie] handoff ltssm=%x dbi=%x atu=%x\n", state, parf.read(0x350), parf.read(0x634));
        if (state & 0x800) return fail("PARF flush");
        if (state & ltssmEnable) {
            // Reuse a compatible link, or initialize this root port from
            // the Q8B UEFI ECAM layout using the SC8280XP reset sequence.
            IOLog("[q8b-pcie] inherited sys=%x type=%x phy=%x base=%x/%x aperture=%x/%x rst=%x/%x pipe=%x\n",
                  parf.read(0), parf.read(0x1000), parf.read(0x40), parf.read(0x354), parf.read(0x638),
                  parf.read(0x358), parf.read(0x35c), gcc.read(0x6b308), gcc.read(0x6b30c), gcc.read(0x6b05c));
            if (!matches(gcc, 0x6b308, 1, 0) || !matches(gcc, 0x6b30c, 1, 0))
                return fail("firmware reset");
            IOLog("[q8b-pcie] PCS=%x reset=%x power=%x start=%x\n",
                  phy.read(0x214), phy.read(0x200), phy.read(0x240), phy.read(0x244));
            if (!phyReady()) return fail("firmware PHY");
            if ((state == 0x111 || state == 0x114) && parf.read(0) == 0x6400361c && parf.read(0x1000) == 4 &&
                !parf.read(0x350) && parf.read(0x354) == 4 && parf.read(0x634) == atuOffset &&
                parf.read(0x638) == 4 && !parf.read(0x358) && parf.read(0x35c) == 0x200) {
                IOLog("[q8b-pcie] initialize PCIe4 from UEFI ECAM\n");
                return train();
            }
            if ((state & 0x3f) == 0x11 && !parf.read(0x350) && parf.read(0x634) == atuOffset &&
                !parf.read(0x354) && !parf.read(0x638) && matches(parf, 0x1000, 0xf, 4) &&
                matches(parf, 0, 1u << 26, 0) && matches(parf, 0x40, 1, 0)) {
                controllerAddresses();
            }
            if (!parfReady()) return fail("firmware PARF");
            IOLog("[q8b-pcie] root=%x header=%x cap=%x buses=%x link=%x\n",
                  dbi.read(0), dbi.read(0xc), dbi.read(0x70), dbi.read(0x18), dbi.read(0x80));
            if (!rootReady()) return fail("firmware DBI");
            return waitLink();
        }
        if (state & 0x3f) return fail("ambiguous LTSSM");
    }
    IOLog("[q8b-pcie] cold Gen2 x1\n");
    return train();
}

using Outbound = RadxaQ8BPcieOutbound<Window>;

// The captured Q8B uses a 256 MiB ECAM and non-identity 32-bit memory
// range. Bridge limit granularity is 1 MiB. The root's own BAR starts at
// 0x40300000 immediately beyond the bus-1 window.
constexpr Outbound config{cfgPA, 0x100000, 0, 4, 1u << 28};
constexpr Outbound mmio{barPA, 0x300000, barBus, 0, 0};
unsigned configSlot, memSlot;

bool endpointPresent() {
    const uint32_t buses = dbi.read(0x18);
    return (buses & 0xffff) == 0x100 && (buses & 0xff0000) && linkUp() &&
           config.valid(dbi, configSlot) && detectedID && ep.read(0) == detectedID;
}

bool routeConfig() {
    if (!setCommand(dbi, master, 0)) return false;
    const uint32_t buses = dbi.read(0x18);
    if (buses == UINT32_MAX || ((buses & 0xffff) && (buses & 0xffff) != 0x100)) return false;
    if ((!(buses & 0xff0000) || !(buses & 0xff00)) &&
        !update(dbi, 0x18, 0xffffff, 0xff0100)) return false;
    if (!config.install(dbi, configSlot)) return false;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        if (!linkUp()) return false;
        const uint32_t id = ep.read(0);
        if (id != 0xffff0001) {
            IOLog("[q8b-pcie] CFG0 +%x root=%x ep=%x\n", configSlot, dbi.read(0), id);
            if ((id != mtWifiID && id != axWifiID) || !matches(ep, 0x0c, 0x7f0000, 0)) return false;
            detectedID = id;
            detectedSubsys = ep.read(0x2c);
            return true;
        }
        IOSleep(1);
    }
    return false;
}

bool disableAspm() {
    // Polling mode on AX210 avoids L0s/L1 link transitions that can stall
    // CSR/PRPH register accesses after firmware handoff.
    if (!isAx210() || !epExpressCap) return true;
    const uint16_t epLctl = uint16_t(ep.read(epExpressCap + 0x10));
    const uint16_t rpLctl = uint16_t(dbi.read(0x80));
    if (epLctl == UINT16_MAX || rpLctl == UINT16_MAX) return false;
    if (epLctl & 3) {
        ep.write16(epExpressCap + 0x10, epLctl & ~3u);
        if ((uint16_t(ep.read(epExpressCap + 0x10)) & 3) != 0) return false;
    }
    if (rpLctl & 3) {
        dbi.write16(0x80, rpLctl & ~3u);
        if ((uint16_t(dbi.read(0x80)) & 3) != 0) return false;
    }
    return true;
}

bool quiesceEndpoint() {
    if (!setCommand(ep, master, 0)) return false;
    unsigned pm = 0, express = 0, next = ep.read(0x34) & 0xff;
    for (unsigned count = 0; next && count < 48; ++count) {
        if (next < 0x40 || (next & 3) || !linkUp()) return false;
        const uint32_t cap = ep.read(next);
        if ((cap & 0xff) == 1) pm = next;
        if ((cap & 0xff) == 0x10) express = next;
        next = (cap >> 8) & 0xff;
    }
    if (next || !express || express > 0xf4 || pm > 0xf8) return false;
    epExpressCap = express;
    if (pm) {
        const uint16_t state = uint16_t(ep.read(pm + 4));
        if (state == UINT16_MAX) return false;
        if (state & 3) {
            // D3hot -> D0 may reset the BARs. Leave PME_Status (W1C) alone.
            ep.write16(pm + 4, state & ~0x8003u);
            IOSleep(10);
            if (!endpointPresent() || !matches(ep, pm + 4, 3, 0)) return false;
        }
    }
    if (!disableAspm()) return false;
    // Wait for outstanding non-posted transactions to drain before sizing.
    for (unsigned i = 0; i < 100 && linkUp(); ++i) {
        if (matches(ep, express + 8, 1u << 21, 0))
            return setCommand(ep, master | memory, 0);
        IOSleep(1);
    }
    return false;
}

bool sizeBar(unsigned offset, uint32_t size) {
    if (!endpointPresent() || !matches(ep, 4, memory | master, 0)) return false;
    const uint32_t low = ep.read(offset), upper = ep.read(offset + 4);
    if ((low & 15) != 4 || upper == UINT32_MAX) return false;
    ep.write(offset, UINT32_MAX);
    ep.write(offset + 4, UINT32_MAX);
    const uint32_t mask = ep.read(offset), maskHi = ep.read(offset + 4);
    if (!endpointPresent()) return false;
    ep.write(offset + 4, upper);
    ep.write(offset, low);
    IOLog("[q8b-pcie] BAR +%x=%x/%x mask=%x/%x\n", offset, low, upper, mask, maskHi);
    return ep.read(offset) == low && ep.read(offset + 4) == upper &&
           mask == ((0u - size) | 4) && maskHi == UINT32_MAX;
}

bool barsValid() {
    if (ep.read(0x10) != (barBus | 4) || ep.read(0x14) != 0) return false;
    if (isAx210()) return !ep.read(0x18) && !ep.read(0x1c);
    return ep.read(0x18) == (barBus + mtBar0Size + 4) && ep.read(0x1c) == 0;
}

bool configureMemory() {
    if (isAx210()) {
        if (!sizeBar(0x10, axBar0Size) || ep.read(0x18) || ep.read(0x1c) ||
            ep.read(0x20) || ep.read(0x24)) return fail("BAR layout");
    } else {
        if (!sizeBar(0x10, mtBar0Size) || !sizeBar(0x18, mtBar2Size) ||
            ep.read(0x20) || ep.read(0x24)) return fail("BAR layout");
    }
    if (!mmio.install(dbi, memSlot)) return fail("MEM iATU");
    if (!setCommand(dbi, memory | master, 0)) return fail("bridge disable");
    const uint32_t ownBar = dbi.read(0x10);
    if (ownBar == UINT32_MAX || (ownBar >= barBus && ownBar < barBus + mmio.length))
        return fail("root BAR");
    if (!update(dbi, 0x20, UINT32_MAX, activeBridgeWindow()) || !endpointPresent())
        return fail("bridge window");
    if (!barsValid()) {
        ep.write(0x14, 0);
        ep.write(0x10, barBus | 4);
        if (!isAx210()) {
            ep.write(0x1c, 0);
            ep.write(0x18, barBus + mtBar0Size + 4);
        }
    }
    const uint16_t epMask = isAx210() ? (memory | master | intxDisable) : (memory | master);
    if (!barsValid() || !setCommand(dbi, memory | master, memory) ||
        !endpointPresent() || !setCommand(ep, epMask, activeEpCommand(false)))
        return fail("memory enable");
    IOLog("[q8b-pcie] MEM +%x ep=%x subsys=%x bridge=%x command=%x/%x BAR0=410000000\n",
          memSlot, detectedID, detectedSubsys, dbi.read(0x20), dbi.read(4), ep.read(4));
    return true;
}

bool canAccessRoot() {
    return fabricReady() && coreReady() && matches(gcc, 0x6b000, 1, 0) &&
           matches(gcc, 0x6b300, 1, 0) && parfReady() && phyReady() && rootReady();
}

bool memoryReady() {
    return dbi.read(0x20) == activeBridgeWindow() && matches(dbi, 4, memory, memory) &&
           mmio.valid(dbi, memSlot) && endpointPresent() && matches(ep, 4, memory, memory) && barsValid();
}

bool verifyMemory() {
    if (!configureMemory()) return false;
    if (!memoryReady()) return fail("memory readback");
    if (isAx210()) {
        // AX210 CSR space lives in 16 KiB BAR0: HW_REV(+0x028), GP_CNTRL(+0x024), HW_RF_ID(+0x09c).
        const uint32_t rev = bar.read(0x028), gp = bar.read(0x024), rf = bar.read(0x09c);
        IOLog("[q8b-pcie] AX210 BAR0 rev=%x gp=%x rf=%x\n", rev, gp, rf);
        return (rev != 0 && rev != UINT32_MAX && linkUp()) || fail("BAR0 read");
    }
    // mt7925/pci.c maps CONN_HOST_CSR_TOP (0x7c060000) at BAR0+0xe0000.
    // Sample LPCTL without changing firmware ownership or the remap registers.
    const uint32_t lpctl = bar.read(0xe0010);
    IOLog("[q8b-pcie] BAR0 LPCTL=%x\n", lpctl);
    return (lpctl != UINT32_MAX && linkUp()) || fail("BAR0 read");
}

bool start() {
    if (ready) return canAccessRoot() && memoryReady();
    detectedID = detectedSubsys = 0;
    epExpressCap = 0;
    // Reserve all the fixed mappings before modifying the hardware. Retain
    // them for retries and for the lifetime of the BAR returned to the client.
    if (!gcc.open(0x00100000, 0xc0000) || !parf.open(0x01c00000, 0x3000) ||
        !phy.open(0x01c06000, 0x2000) || !dbi.open(dbiPA, 0x2000) ||
        !ep.open(cfgPA, 0x1000) || !bar.open(barPA, mtBar0Size)) return fail("mapping");
    if (!acquireLink()) return false;
    if (!routeConfig()) return fail("CFG0/identity");
    if (!quiesceEndpoint()) return fail("endpoint D0/drain");
    if (!verifyMemory()) {
        if (endpointPresent()) setCommand(ep, memory | master, 0);
        setCommand(dbi, memory | master, 0);
        return false;
    }
    ready = true;
    return true;
}

bool setMaster(bool enable) {
    if (!ready || !canAccessRoot()) return false;
    // Open forwarding before the endpoint and close it last. On any error
    // still close the bridge, even if the endpoint has disappeared.
    if (enable && memoryReady() && setCommand(dbi, master, master) &&
        endpointPresent() && setCommand(ep, master, master) && linkUp()) return true;
    const bool stopped = endpointPresent() && setCommand(ep, master, 0);
    const bool closed = setCommand(dbi, master, 0);
    return !enable && stopped && closed;
}
}

extern "C" uintptr_t radxa_q8b_pcie_wifi_start(void) {
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return 0;
    const uintptr_t result = start() ? bar.va : 0;
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return result;
}

extern "C" bool radxa_q8b_pcie_wifi_info(uint32_t *vendorDevice, uint32_t *subsys, uint32_t *bar0Bytes) {
    if (!ready || !detectedID) return false;
    if (vendorDevice) *vendorDevice = detectedID;
    if (subsys) *subsys = detectedSubsys;
    if (bar0Bytes) *bar0Bytes = activeBar0Size();
    return true;
}

extern "C" bool radxa_q8b_pcie_wifi_master(bool enable) {
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return false;
    const bool ok = setMaster(enable);
    IOLog("[q8b-pcie] master=%u ok=%u\n", enable, ok);
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return ok;
}
