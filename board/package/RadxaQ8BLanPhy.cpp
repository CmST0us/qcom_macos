// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B TC9563 and QCA8081. Register and timing references: Radxa kernel
// https://github.com/radxa/kernel/tree/linux-7.0.11
// d054b30afa13c93b0488f3eed1b8a8927c7f4fc1, tc956x_pci.c, tc956x-dwmac.h,
// gpio-tc956x.c, dwmac-tc956x.c, pcs-xpcs{,-regmap}.c, stmmac_mdio.c,
// qca808x.c, qcom-phy-lib.c, qcom.h, phy_device.c, phy-c45.c, mdio.h and
// sc8280xp-radxa-dragon-q8b.dts.
#include "RadxaQ8BLanPhy.h"
#ifndef RADXA_Q8B_LAN_PHY_TEST
#include <IOKit/IOLib.h>
#include <mach/mach_time.h>
#endif

namespace {
#ifndef RADXA_Q8B_LAN_PHY_TEST
uint32_t read32(uintptr_t addr) {
    const uint32_t value = *reinterpret_cast<volatile uint32_t *>(addr);
    asm volatile("dsb sy" ::: "memory");
    return value;
}

void write32(uintptr_t addr, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(addr) = value;
    asm volatile("dsb sy" ::: "memory");
}
#endif

bool update(uintptr_t addr, uint32_t mask, uint32_t bits) {
    const uint32_t old = read32(addr);
    if (old == UINT32_MAX) {
        IOLog("[q8b-lan-phy] inaccessible register=%x\n", unsigned(addr & 0x3fff));
        return false;
    }
    if ((old & mask) == bits) return true;
    write32(addr, (old & ~mask) | bits);
    const uint32_t current = read32(addr);
    if (current != UINT32_MAX && (current & mask) == bits) return true;
    IOLog("[q8b-lan-phy] register=%x old=%x mask=%x want=%x got=%x\n",
          unsigned(addr & 0x3fff), old, mask, bits, current);
    return false;
}

constexpr uint32_t macReset = 1u << 7, pmaReset = 1u << 30, pcsReset = 1u << 31;
constexpr uint32_t resets = macReset | pmaReset | pcsReset;
constexpr uint32_t allClock = 1u << 31, rmiiClock = 1u << 15;
constexpr uint32_t txClock = 1u << 7, rxClock = 1u << 14;
constexpr uint32_t unusedClocks = (1u << 29) | (1u << 30);
constexpr uint32_t msi = 1u << 18, initDone = 1u << 21;
constexpr unsigned gpioDirection = 0x1208, gpioOutput = 0x1210;

// Clock/reset and GPIO live on PF0 even when PF1 is the first port opened.
// EMAC_CTL, the PCS aperture and the MDIO controller use the target PF.
struct Port {
    uintptr_t shared, sfr;
    unsigned id;

    uintptr_t clock() const { return shared + 0x1004 + id * 8; }
    uintptr_t reset() const { return clock() + 4; }
    uintptr_t ctl() const { return sfr + 0x1070 + id * 4; }
    uintptr_t mac() const { return sfr + 0x40000 + id * 0x8000; }
    uint32_t clocks() const { return allClock | txClock | rxClock | (id ? rmiiClock : 0); }

    bool peerIdle() const {
        const uintptr_t peer = shared + 0x1004 + (1 - id) * 8;
        const uint32_t clockState = read32(peer), resetState = read32(peer + 4);
        return clockState != UINT32_MAX && resetState != UINT32_MAX &&
               (!(clockState & allClock) || (resetState & macReset));
    }

    bool initChip() const {
        IOLog("[q8b-lan-phy] port %u clock=%x/%x reset=%x/%x control=%x\n", id,
              read32(shared + 0x1004), read32(shared + 0x100c),
              read32(shared + 0x1008), read32(shared + 0x1010), read32(ctl()));
        if (peerIdle()) {
            // Park unused MCU cores, INTC and UART. Only MSIGEN is clocked
            // among the shared blocks. Never pulse it under a live peer.
            constexpr uint32_t parked = 3 | (1u << 4) | (1u << 16);
            constexpr uint32_t gated = 1 | (1u << 4) | (1u << 13) | (1u << 16) | (7u << 24);
            if (!update(shared + 0x1008, parked | msi, parked | msi) ||
                !update(shared + 0x1004, gated | msi, 0)) return false;
        }
        // The firmware can leave MAC0's gate open with MSIGEN still
        // stopped. Both ports share the latter clock. Enable it without
        // pulsing reset under a running peer before accessing MSI_OUT_EN.
        if (!update(shared + 0x1004, msi, msi) || !update(shared + 0x1008, msi, 0)) return false;
        const uintptr_t output = sfr + 0xf000 + id * 0x100;
        write32(output, 0);
        const uint32_t interrupts = read32(output);
        if (interrupts) IOLog("[q8b-lan-phy] port %u interrupt mask=%x\n", id, interrupts);
        return interrupts == 0;
    }

    bool resetPhy() const {
        // Preload low before driving the output. GPIO_EN0 may legitimately
        // be all ones (all inputs). Preserve the downstream PCIe reset lines.
        const uint32_t pin = 1u << id;
        if (!update(shared + gpioOutput, pin, 0)) return false;
        write32(shared + gpioDirection, read32(shared + gpioDirection) & ~pin);
        if (read32(shared + gpioDirection) & pin) return false;
        IOSleep(11);
        if (!update(shared + gpioOutput, pin, pin)) return false;
        IOSleep(70);
        return true;
    }

    bool selectSpeed(int speed) const {
        // LPI hardware clock, non-inverted signal detect, PCS clock from PHY.
        unsigned select;
        switch (speed) {
            case 2500: select = 4; break;
            case 1000: select = 5; break;
            case 100:  select = 6; break;
            case 10:   select = 7; break;
            default: return false;
        }
        return update(ctl(), 0x17f, 0x110 | select);
    }

    bool tunePma() const {
        if (!update(reset(), pmaReset, pmaReset)) return false;
        const uintptr_t pma = mac() + 0x4000;
        write32(pma + 0x1b8, 0); // CML normal power
        for (unsigned i = 0; i < 5; ++i) {
            write32(pma + 0x1080 + i * 0x14, 0);
            write32(pma + 0x1090 + i * 0x14, 0);
            // Select CLK_REF_I with the PMA's internal write mask and enable.
            write32(pma + 0x1888 + i * 8, (0xf7u << 9) | 0x104);
        }
        if (!update(reset(), pmaReset, 0)) return false;
        for (unsigned i = 0; i <= 1000; ++i) {
            const uint32_t state = read32(ctl());
            if (state == UINT32_MAX) return false;
            if (state & initDone) return true;
            if (i < 1000) IOSleep(1);
        }
        return false;
    }

    bool enable() const {
        // Start with the maximum line rate for the MAC clock tree. The
        // copper PHY will determine the real speed after negotiation.
        return update(reset(), resets, resets) &&
               update(clock(), clocks() | unusedClocks, 0) &&
               update(clock(), txClock | rxClock, txClock | rxClock) &&
               update(clock(), clocks(), clocks()) && selectSpeed(2500) &&
               update(reset(), macReset, 0) && tunePma() &&
               update(reset(), pcsReset, 0);
    }

    void disable() const {
        bool ok = update(shared + gpioOutput, 1u << id, 0);
        ok &= update(reset(), resets, resets);
        ok &= update(clock(), clocks(), 0);
        if (peerIdle()) {
            ok &= update(shared + 0x1008, msi, msi);
            ok &= update(shared + 0x1004, msi, 0);
        }
        if (!ok) IOLog("[q8b-lan-phy] port %u shutdown incomplete\n", id);
    }
};

constexpr uint16_t resetBit = 0x8000, anEnable = 0x1000, anRestart = 0x0200, fullDuplex = 0x0100;
constexpr uint16_t speed1000 = 0x0040, speed100 = 0x2000;

// Indirect XPCS CSR: select MMD and high register byte through slot 255.
// The 16-bit data registers occupy 32-bit slots, including on arm64e.
struct Xpcs {
    uintptr_t base;

    uintptr_t select(unsigned dev, unsigned reg) const {
        write32(base + 0x3fc, (dev << 8) | (reg >> 8));
        return base + 4 * (reg & 0xff);
    }

    bool modify(unsigned reg, uint16_t mask, uint16_t bits) const {
        const uintptr_t addr = select(31, reg);
        const uint16_t old = read32(addr) & 0xffff;
        if (old == UINT16_MAX) return false;
        write32(addr, (old & ~mask) | bits);
        const uint16_t current = read32(addr) & 0xffff;
        return current != UINT16_MAX && (current & mask) == bits;
    }

    bool reset() const {
        write32(select(31, 0), resetBit);
        for (unsigned i = 0; i < 12; ++i) {
            IOSleep(50);
            const uint16_t control = read32(select(31, 0)) & 0xffff;
            if (control == UINT16_MAX) return false;
            if (!(control & resetBit)) return true;
        }
        return false;
    }

    bool configure(int speed) const {
        // Exit the 10GBASE-R power-on mode on multi-mode XPCS revisions.
        const uint32_t status = read32(select(3, 8));
        if (status == UINT32_MAX) return false;
        if ((status & 0xffff) != 0xffff && (status & 1)) write32(select(3, 7), 4);
        if (!modify(0, anEnable, 0)) return false;
        const bool baseX = speed == 2500;
        // MDIO supplies the resolved speed. Keep MAC_AUTO_SW off, use
        // MAC-side C37 SGMII below 2.5G and fixed 2500BASE-X at 2.5G.
        if (!baseX && !modify(0x8001, 0x0e, 4)) return false;
        if (!modify(0x8000, 0x204, baseX ? 4 : 0)) return false;
        if (!speed) return true;
        uint16_t control = fullDuplex;
        if (!baseX) control |= anEnable;
        if (speed >= 1000) control |= speed1000;
        if (speed == 100) control |= speed100;
        return modify(0, anEnable | fullDuplex | speed1000 | speed100, control);
    }
};

constexpr unsigned phy = 28;
constexpr uint32_t busy = 1u << 22, single = 1u << 18;
constexpr uint32_t mdioRead = 3u << 16, mdioWrite = 1u << 16;

struct Qca8081 {
    uintptr_t mac;

    int waitIdle() const {
        for (unsigned i = 0; i <= 200; ++i) {
            const uint32_t value = read32(mac + 0x204);
            if (value == UINT32_MAX) return -1;
            if (!(value & busy)) return value & 0xffff;
            if (i < 200) IODelay(50);
        }
        return -1;
    }

    int transfer(uint32_t address, uint32_t command) const {
        // XGMAC CSR clock 125 MHz, divider 62 (CR=0). Recheck C22P
        // because the MAC owner can perform a DMA software reset.
        if (waitIdle() < 0) return -1;
        const uint32_t c22 = 1u << phy;
        const uint32_t mode = read32(mac + 0x220);
        if ((mode & (c22 | (c22 << 1))) != c22) {
            write32(mac + 0x220, (mode | c22) & ~(c22 << 1));
            if ((read32(mac + 0x220) & (c22 | (c22 << 1))) != c22) return -1;
        }
        write32(mac + 0x200, address);
        write32(mac + 0x204, busy | command);
        return waitIdle();
    }

    int read(unsigned reg) const {
        const int value = transfer((phy << 16) | reg, mdioRead);
        return value == 0xffff ? -1 : value;
    }

    bool write(unsigned reg, uint16_t value) const {
        return transfer((phy << 16) | reg, single | mdioWrite | value) >= 0;
    }

    bool modify(unsigned reg, uint16_t mask, uint16_t bits) const {
        const int old = read(reg);
        if (old < 0) return false;
        return (old & mask) == bits || write(reg, static_cast<uint16_t>((old & ~mask) | bits));
    }

    // The copper device uses Clause 22 indirect MMD access, no increment.
    bool selectMmd(uint16_t dev, uint16_t reg) const {
        return write(13, dev) && write(14, reg) && write(13, 0x4000 | dev);
    }

    bool fifo(bool enabled) const {
        // The separate SerDes at PHY+1 needs native Clause 45, MMD 1.
        constexpr uint32_t address = (1u << 21) | ((phy + 1) << 16) | 0x9072;
        constexpr uint16_t release = 1u << 11;
        int value = transfer(address, mdioRead);
        if (value == 0xffff) value = transfer(address, mdioRead);
        if (value < 0 || value == 0xffff) return false;
        const auto next = static_cast<uint16_t>(enabled ? value | release : value & ~release);
        if (value == next) return true;
        if (transfer(address, mdioWrite | next) < 0) return false;
        const int current = transfer(address, mdioRead);
        return current >= 0 && current != 0xffff && !((current ^ next) & release);
    }

    bool reset() const {
        if (read(2) != 0x004d || read(3) != 0xd101 ||
            !write(0, resetBit | anEnable | anRestart)) return false;
        for (unsigned i = 0; i < 12; ++i) {
            // During reset the copper interface may temporarily read as
            // all ones. A controller timeout is still a hard failure.
            IOSleep(50);
            const int control = transfer(phy << 16, mdioRead);
            if (control < 0) return false;
            if (!(control & resetBit)) {
                IOSleep(1);
                return true;
            }
        }
        return false;
    }

    bool fastRetrain() const {
        // 2.5G THP bypass, fast retrain and QCA8081 receiver thresholds.
        if (!selectMmd(7, 64) || !modify(14, 8, 8) ||
            !selectMmd(1, 147) || !modify(14, 1, 1)) return false;
        constexpr struct { uint16_t dev, reg, value; } tuning[] = {
            {7, 0x901c, 0},      {1, 0x8014, 0x0529}, {1, 0x800e, 0x0341},
            {1, 0x801e, 0x0419}, {1, 0x8020, 0x0341}, {3, 0xa100, 0x9203},
            {3, 0xa105, 0x8001}, {3, 0xa106, 0x1111}, {3, 0xa103, 0x1698},
            {3, 0xa011, 0x5f85}, {3, 0xa101, 0x48ad},
        };
        for (const auto &setting : tuning)
            if (!selectMmd(setting.dev, setting.reg) || !write(14, setting.value)) return false;
        return true;
    }

    bool seed() const {
        // Avoid identical master/slave seeds with a QCA8081 peer. Let the
        // PHY choose on a resolution fault or when set to prefer master.
        const int control = read(9), status = read(10);
        if (control < 0 || status < 0 || !write(0x1d, 9)) return false;
        const bool master = (control & 0x1000) ? (control & 0x800) : (control & 0x400);
        if (master || (status & 0x8000)) return modify(0x1e, 2, 0);
        const uint64_t ticks = mach_absolute_time();
        const uint16_t seedValue = (ticks ^ (ticks >> 17)) % 50;
        return modify(0x1e, 0x1ffe, static_cast<uint16_t>((seedValue << 2) | 2));
    }

    bool advertise(bool &multiGig) const {
        // The 1G-only variant can also claim 2.5G in PMA extended ability.
        if (!selectMmd(7, 0x901d)) return false;
        const int kind = read(14);
        if (kind < 0 || !selectMmd(1, 21)) return false;
        const int ability = read(14);
        if (ability < 0) return false;
        multiGig = !(kind & 1) && (ability & 1);
        // ADC/VGA, AZ training and the 10BASE-T ADC threshold.
        if (!selectMmd(3, 0x8007) || !modify(14, 0x1f0, 0x90) ||
            !selectMmd(3, 0x8008) || !write(14, 0x1c32) ||
            !write(0x1d, 0x2c80) || !modify(0x1e, 0xff, 0xf0)) return false;
        if (!selectMmd(7, 32) || !modify(14, 0xa0, multiGig ? 0xa0 : 0)) return false;
        if (multiGig && (!fastRetrain() || !seed())) return false;
        // Full duplex only. Neither direction of MAC pause is enabled.
        return modify(4, 0xfff, 0x141) && modify(9, 0x300, 0x200) &&
               write(0, anEnable | anRestart);
    }

    int speed(bool wasUp) const {
        const int control = read(0);
        if (control < 0) return -1;
        if ((control & (resetBit | anRestart | anEnable)) != anEnable) return 0;
        // Preserve a latched loss while polling a live link. While down,
        // clear stale loss before checking for newly completed negotiation.
        int state = read(1);
        if (!wasUp && state >= 0 && !(state & 4)) state = read(1);
        if (state < 0) return -1;
        if ((state & 0x24) != 0x24) return 0;
        // QCA8081 uses SS[9:7] for speed and SS[13,11] for full/resolved.
        const int status = read(0x11);
        if (status < 0) return -1;
        if ((status & 0x2800) != 0x2800) return 0;
        switch ((status >> 7) & 7) {
            case 0: return 10;
            case 1: return 100;
            case 2: return 1000;
            case 4: return 2500;
            default: return 0;
        }
    }
};
} // namespace

bool RadxaQ8BLanPhy::start(uintptr_t sharedSfr, uintptr_t portSfr, unsigned port) {
    if (!sharedSfr || !portSfr || ((sharedSfr | portSfr) & 3) || port > 1) return false;
    if (shared_) return shared_ == sharedSfr && sfr_ == portSfr && port_ == port && speed_ >= 0;
    const Port hw{sharedSfr, portSfr, port};
    if (read32(sharedSfr) == UINT32_MAX || read32(hw.ctl()) == UINT32_MAX) {
        IOLog("[q8b-lan-phy] port %u SFR unavailable\n", port);
        return false;
    }
    shared_ = sharedSfr;
    sfr_ = portSfr;
    port_ = port;
    const Xpcs pcs{hw.mac() + 0x3a00};
    const Qca8081 copper{hw.mac()};
    const char *failure = nullptr;
    if (!hw.initChip()) failure = "shared clocks";
    else if (!hw.enable()) failure = "MAC/PMA";
    else if (!hw.resetPhy()) failure = "PHY GPIO";
    else if (!copper.reset()) failure = "QCA8081 probe/reset";
    else if (!pcs.reset() || !pcs.configure(0)) failure = "XPCS";
    else if (!copper.fifo(false)) failure = "SerDes FIFO";
    else if (!copper.advertise(multiGig_)) failure = "PHY negotiation";
    if (failure) {
        IOLog("[q8b-lan-phy] port %u failed %s\n", port, failure);
        stop();
        return false;
    }
    IOLog("[q8b-lan-phy] port %u negotiating\n", port);
    return true;
}

int RadxaQ8BLanPhy::link() {
    if (!shared_ || speed_ < 0) return -1;
    const Port hw{shared_, sfr_, port_};
    const Qca8081 copper{hw.mac()};
    const Xpcs pcs{hw.mac() + 0x3a00};
    // Leave MAC clocks available to the owner for DMA teardown on error.
    const auto fail = [this](const char *stage) {
        IOLog("[q8b-lan-phy] port %u link failed %s\n", port_, stage);
        speed_ = -1;
        return -1;
    };
    int next = copper.speed(speed_ > 0);
    if (next < 0) return fail("MDIO status");
    if (next == 2500 && !multiGig_) next = 0;
    if (next == 0 && multiGig_ && !copper.seed()) return fail("PHY seed");
    if (next == speed_) return next;
    if (speed_ && !copper.fifo(false)) return fail("FIFO hold");
    if (next > 0) {
        // Re-entering SGMII from 2500BASE-X requires a PCS soft reset,
        // even if the two speeds were separated by a cable disconnect.
        if (baseX_ && next != 2500 && !pcs.reset()) return fail("XPCS reset");
        if (!pcs.configure(next)) return fail("XPCS mode");
        if (!hw.selectSpeed(next) || !hw.tunePma()) return fail("PMA clock");
        if (!copper.fifo(true)) return fail("FIFO release");
        baseX_ = next == 2500;
    }
    speed_ = next;
    IOLog("[q8b-lan-phy] port %u link %d Mb/s\n", port_, next);
    return next;
}

void RadxaQ8BLanPhy::stop() {
    if (!shared_) return;
    Port{shared_, sfr_, port_}.disable();
    shared_ = sfr_ = 0;
    speed_ = 0;
    baseX_ = multiGig_ = false;
}
