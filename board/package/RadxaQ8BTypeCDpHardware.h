// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP register facts, Linux v7.0:
// arch/arm64/boot/dts/qcom/sc8280xp.dtsi (mdss0, usb_0/1_qmpphy)
// drivers/clk/qcom/{gcc-sc8280xp,dispcc-sc8280xp,clk-rcg2,clk-branch}.c
// drivers/phy/qualcomm/phy-qcom-qmp-combo.c (sc8280xp_usb43dpphy_cfg),
// QSERDES COM v4/v5, TX v5_5nm and DP PHY v4/v5 register definitions.
// Radxa kernel d054b30afa13: sc8280xp-radxa-dragon-q8b.dts,
// mdss0_dp[01]_out and usb_[01]_qmpphy.
#pragma once
#include <stdint.h>
#include <sys/errno.h>
#ifndef RADXA_Q8B_TYPEC_DP_TEST
#include "RadxaQ8BPcieWindow.h"
#include <IOKit/IOLocks.h>
#endif

namespace RadxaQ8BTypeCDp {

constexpr uint32_t bit(unsigned n) { return 1u << n; }

struct Window {
    mutable RadxaQ8BPcieWindow io; // A const window permits device stores.
    unsigned size;

    bool open(unsigned base, unsigned length) {
        // Use the board's uncached, biased 16 KiB mapping. DP1 shares a
        // page with DP2, so constrain all offsets to the requested device.
        if (!io.open(base, length)) return false;
        size = length;
        return true;
    }

    void close() {
        if (io.mapping) io.mapping->release();
        io = {};
        size = 0;
    }

    uint32_t read(unsigned offset) const {
        if (offset >= size || (offset & 3)) return UINT32_MAX;
        return io.read(offset);
    }

    void write(unsigned offset, uint32_t value) const {
        if (offset >= size || (offset & 3)) return;
        io.write(offset, value);
    }

    bool matches(unsigned offset, uint32_t mask, uint32_t expected) const {
        const uint32_t value = read(offset);
        return value != UINT32_MAX && (value & mask) == expected;
    }

    bool replace(unsigned offset, uint32_t mask, uint32_t value) const {
        const uint32_t old = read(offset);
        if (old == UINT32_MAX) return false;
        write(offset, (old & ~mask) | (value & mask));
        return matches(offset, mask, value & mask);
    }

    bool wait(unsigned offset, uint32_t mask, uint32_t expected, unsigned ms) const {
        for (unsigned i = 0; i < ms; ++i) {
            if (matches(offset, mask, expected)) return true;
            IOSleep(1);
        }
        return matches(offset, mask, expected);
    }

    bool clockOn(unsigned offset) const {
        const uint32_t v = read(offset);
        return (v & 1) && (!(v & bit(31)) || (v & 0x70000000) == 0x20000000);
    }
};

enum Gate { Aux, Link, Interface, Pixel, GateCount };

struct Resources {
    unsigned controller, combo;
    unsigned usbBase, ref, phyReset, comboReset;
    unsigned branch[GateCount], pixel1, router;
    unsigned auxRoot, linkRoot, pixelRoot, linkParent, pixelParent;
};

constexpr Resources wiring[] = {
    {0x0ae90000, 0x088eb000, 0xf000, 0x8c02c, 0x50000, 0x4a008,
     {0x206c, 0x205c, 0x2060, 0x2070}, 0x2074, 0x2064,
     0x2238, 0x21a4, 0x21d8, 1, 2},
    {0x0ae98000, 0x08903000, 0x10000, 0x8c010, 0x5000c, 0xb9020,
     {0x20a0, 0x2084, 0x2088, 0x2078}, 0x236c, 0x208c,
     0x22d0, 0x2268, 0x2250, 2, 4}
};

// For RGB888 at 148.5 MHz use the slowest sufficient symbol clock for
// each lane count. Exact TUs avoid fractional boundary modulation.
struct LinkMode {
    unsigned lanes, rateCode, hsclk, compare, vcoDiv, tu;
    constexpr unsigned symbolKHz() const { return rateCode * 27000; }
    constexpr unsigned pixelDenominator() const { return rateCode == 6 ? 120 : 200; }
};

constexpr LinkMode modes[] = {
    {4,  6, 5, 0x086f, 1, 32}, // RBR,  810 MHz VCO output
    {2, 10, 3, 0x0e0f, 1, 40}, // HBR, 1350 MHz
    {1, 20, 1, 0x1c1f, 2, 40}  // HBR2 for a single usable lane
};

struct Hardware {
    Window gcc, cc, dp, phy;
    const Resources *port;
    unsigned owned;
    bool flipped;
    unsigned allocation;
    uint8_t auxCalibration;

    bool open(unsigned index, bool reverse, unsigned lanes) {
        port = &wiring[index];
        flipped = reverse;
        allocation = lanes;
        auxCalibration = 0x13;
        return gcc.open(0x00100000, 0xc0000) && cc.open(0x0af00000, 0x4000) &&
               dp.open(port->controller, 0x1400) && phy.open(port->combo, 0x4000);
    }

    void close() {
        phy.close();
        dp.close();
        cc.close();
        gcc.close();
        port = nullptr;
    }

    // The USB owner sequences the common block. Check its clocks and
    // domain in GCC before reading any PHY register. Only DP offsets are
    // writable here. The MDSS summary IRQ belongs to the scanout driver.
    bool powered() const {
        const unsigned usb = port->usbBase;
        return gcc.clockOn(0x27004) && gcc.clockOn(0x27028) &&
               cc.matches(0x3000, bit(31), bit(31)) && cc.clockOn(0x20bc) &&
               cc.clockOn(0x200c) && gcc.matches(usb + 4, bit(31), bit(31)) &&
               gcc.clockOn(usb + 0x54) && gcc.clockOn(usb + 0x58) && gcc.clockOn(port->ref) &&
               gcc.matches(port->phyReset, 1, 0) && gcc.matches(port->comboReset, 1, 0);
    }

    bool routed() const {
        return phy.matches(0x08, 1, 1) && phy.matches(0x04, 1, 0) &&
               phy.matches(0x00, 7, allocation == 4 ? 2 : 3) &&
               phy.matches(0x10, 3, flipped ? 3 : 2) && phy.matches(0x1c, 3, 0);
    }

    bool available() const {
        // Reparenting a root also affects its other children.
        for (unsigned reg : port->branch)
            if (!cc.matches(reg, 1, 0)) return false;
        return cc.matches(port->pixel1, 1, 0) && cc.matches(port->router, 1, 0);
    }

    bool clockOn(Gate which) const {
        return (owned & bit(which)) && cc.clockOn(port->branch[which]);
    }

    bool enable(Gate which) {
        const unsigned reg = port->branch[which];
        if (!cc.matches(reg, 1, 0)) return false;
        owned |= bit(which);
        if (!cc.replace(reg, 1, 1)) return false;
        for (unsigned i = 0; i < 200; ++i) {
            if (clockOn(which)) return true;
            IODelay(1);
        }
        return false;
    }

    bool disable(Gate which) {
        if (!(owned & bit(which))) return true;
        const unsigned reg = port->branch[which];
        if (!cc.replace(reg, 1, 0)) return false;
        for (unsigned i = 0; i < 200; ++i) {
            if (cc.matches(reg, bit(31) | 1, bit(31))) {
                owned &= ~bit(which);
                return true;
            }
            IODelay(1);
        }
        return false;
    }

    // RCG2 HID /1, optional 16-bit dual-edge M/N. N stores ~(N-M),
    // D stores ~N here since all supported ratios are below one half.
    bool root(unsigned reg, unsigned parent, unsigned m = 0, unsigned n = 0) const {
        if (!cc.matches(reg, 1, 0)) return false;
        if (m && (!cc.replace(reg + 8, 0xffff, m) ||
                  !cc.replace(reg + 12, 0xffff, ~(n - m)) ||
                  !cc.replace(reg + 16, 0xffff, ~n))) return false;
        const uint32_t clockConfig = 1 | (parent << 8) | (m ? 0x2000 : 0);
        if (!cc.replace(reg + 4, 0x10371f, clockConfig)) return false;
        uint32_t command = cc.read(reg);
        if (command & 1) return false;
        cc.write(reg, command | 1);
        for (unsigned i = 0; i < 500; ++i) {
            if (cc.matches(reg, 1, 0)) return true;
            IODelay(1);
        }
        return false;
    }

    bool enableAux() { return root(port->auxRoot, 0) && enable(Aux); }

    bool enableLink() {
        if (!clockOn(Link)) {
            if (!root(port->linkRoot, port->linkParent) || !enable(Link)) return false;
        }
        return clockOn(Interface) || enable(Interface);
    }

    bool enablePixel(const LinkMode &mode) {
        // 810 * 11/120 or 1350 * 11/200 = 74.25 MHz (wide bus).
        return root(port->pixelRoot, port->pixelParent, 11, mode.pixelDenominator()) &&
               enable(Pixel);
    }

    static constexpr unsigned pll = 0x2000, dpPhy = 0x2200;
    static constexpr unsigned txA = 0x400, txB = 0xa00;
    static constexpr unsigned power = dpPhy + 0x18, config = dpPhy + 0x10;
    static constexpr unsigned auxTrim = dpPhy + 0x24;

    bool phyReady() const {
        return phy.matches(pll + 0x178, 1, 1) && phy.matches(pll + 0x140, 3, 3) &&
               phy.matches(dpPhy + 0xdc, 2, 2);
    }

    void initAux() const {
        // AUX and PLL bias only, with the lane pairs powered down.
        const uint8_t trims[] = {0, auxCalibration, 0xa4, 0, 10, 0x26, 10, 3, 0xb7, 3};
        phy.write(power, 0x67);
        phy.write(pll + 0x44, 0x17);
        for (unsigned i = 0; i < sizeof(trims); ++i) phy.write(dpPhy + 0x20 + 4 * i, trims[i]);
        phy.write(dpPhy + 0x54, 0x1f);
    }

    bool powerDown() const {
        phy.write(power, 2); // PSR_PWRDN
        return phy.matches(power, 0x7f, 2);
    }

    struct Setting { uint16_t offset; uint8_t value; };

    void programPll(const LinkMode &mode) const {
        // 19.2 MHz reference, v5 DP uses the v4 common analog offsets.
        constexpr Setting common[] = {
            {0x184, 5}, {0x094, 0x3b}, {0x04c, 2}, {0x048, 12}, {0x050, 6},
            {0x154, 0x30}, {0x058, 15}, // clock selectors, buffers, IVCO
            {0x084, 0x36}, {0x088, 0x36}, {0x07c, 0x16}, {0x080, 0x16},
            {0x074, 6}, {0x078, 6}, {0x17c, 2}, // loop filter and charge pump
            {0x0ec, 0x3f}, {0x0f0, 0}, {0x10c, 2}, {0x0cc, 0}, {0x00c, 10},
            {0x168, 10}, {0x108, 0}, {0x044, 0x17}, {0x174, 0x1f}
        };
        for (const auto &s : common) phy.write(pll + s.offset, s.value);
        const bool hbr2 = mode.rateCode == 20;
        phy.write(pll + 0x158, mode.hsclk);
        phy.write(pll + 0x0bc, hbr2 ? 0x8c : 0x69); // DEC_START
        phy.write(pll + 0x0d0, hbr2 ? 0 : 0x80);
        phy.write(pll + 0x0d4, hbr2 ? 10 : 7);
        phy.write(pll + 0x0ac, mode.compare & 0xff);
        phy.write(pll + 0x0b0, mode.compare >> 8);
        phy.write(pll + 0x0a4, mode.rateCode == 6 ? 4 : 8);
    }

    // Termination and lane-mode trims overlap USB3's fields. The DP
    // drive controls, in contrast, must be set on both TX banks.
    bool activePair(const LinkMode &mode, unsigned bank) const {
        return mode.lanes == 4 || (bank == txA) == flipped;
    }

    void driveBoth(unsigned offset, uint32_t value) const {
        phy.write(txA + offset, value);
        phy.write(txB + offset, value);
    }

    void levels(const LinkMode &mode, unsigned swing, unsigned pre) const {
        // Each packed word holds v5 TX_DRV_LVL and TX_EMP_POST1_LVL with
        // their cursor mux bits set. Only swing + pre <= 3 is legal.
        constexpr uint16_t low[4][4] = {
            {0x2820, 0x2f2d, 0x3634, 0x3f3a}, {0x3120, 0x3e2e, 0x3f35},
            {0x3620, 0x3f2e}, {0x3f24}
        };
        constexpr uint16_t high[4][4] = {
            {0x2220, 0x322c, 0x3635, 0x3a3b}, {0x2922, 0x392e, 0x3f36},
            {0x3022, 0x3f31}, {0x3f24}
        };
        uint16_t pair = mode.rateCode <= 10 ? low[swing][pre] : high[swing][pre];
        driveBoth(0x14, pair >> 8);
        driveBoth(0x0c, pair & 0xff);
    }

    bool startPhy(const LinkMode &mode) const {
        constexpr Setting termination[] = {
            {0x80, 0x51}, {0x48, 0x1a}, {0xb0, 0x40}, {0x20, 0}, {0xe4, 0xff},
            {0x08, 15}, {0x1c, 3}, {0xac, 15}, {0x54, 0}, {0x30, 0x11},
            {0x34, 0x11}, {0xd8, 1}, {0x14, 0x27}, {0x0c, 0x20}
        };
        programPll(mode);
        constexpr unsigned banks[] = {txA, txB};
        for (unsigned bank : banks) {
            if (!activePair(mode, bank)) continue;
            for (const auto &s : termination) phy.write(bank + s.offset, s.value);
        }
        levels(mode, 0, 0);
        phy.write(dpPhy + 0x14, 15);
        unsigned pairs = mode.lanes == 4 ? 0x18 : (flipped ? 8 : 0x10);
        phy.write(power, 0x65 | pairs);
        phy.write(dpPhy + 0x1c, flipped ? 0x4c : 0x5c);
        phy.write(auxTrim, auxCalibration);
        phy.write(dpPhy + 0x28, 0xa4);
        phy.write(dpPhy + 0x78, 5);
        phy.write(dpPhy + 0x9c, 5);
        phy.write(dpPhy + 0x70, mode.vcoDiv);
        constexpr unsigned sequence[] = {1, 5, 1, 9};
        for (unsigned step : sequence) phy.write(config, step);
        phy.write(pll + 0x09c, 0x20); // RESETSM_CNTRL
        if (!phy.wait(pll + 0x178, 1, 1, 10) || !phy.wait(pll + 0x140, 3, 3, 10))
            return false;
        phy.write(config, 0x19);
        if (!phy.wait(dpPhy + 0xdc, 3, 3, 10)) return false;
        for (unsigned bank : banks) {
            const bool active = activePair(mode, bank);
            const bool single = active && mode.lanes == 1;
            phy.write(bank + 0x4c, single ? 0x13 : 0x10);
            phy.write(bank + 0x48, active ? (single ? 0x3e : 0x3f) : 0x15);
        }
        phy.write(config, 0x18);
        IOSleep(2);
        phy.write(config, 0x19);
        if (!phy.wait(dpPhy + 0xdc, 2, 2, 10)) return false;
        driveBoth(0x50, 10); // TX_POL_INV
        driveBoth(0x14, 0x27);
        driveBoth(0x0c, 0x20);
        return true;
    }
};

} // namespace RadxaQ8BTypeCDp
