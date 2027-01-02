// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP USB MP and the two USB3/DP wrappers. Register layout: Linux sc8280xp.dtsi,
// gcc-sc8280xp.c, DWC3 globals and xHCI 1.1 (Q8B firmware configuration).
#pragma once
#include "RadxaQ8BUsbPorts.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

struct RadxaQ8BUsbHardware : RadxaQ8BXhciLayout {
    static constexpr unsigned powered = 1u << 31;
    static constexpr unsigned run = 1, reset = 2, interrupt = 4;
    static constexpr unsigned halted = 1, notReady = 1u << 11;
    IOMemoryMap *registers = nullptr;
    volatile uint32_t *words = nullptr;
    uint32_t domain = 0, master = 0, cfg = 0, axi = 0;
    uint32_t id = 0, capability = 0, params = 0, global = 0;

    static IOMemoryMap *map(uint64_t address, unsigned bytes) {
        IODeviceMemory *range = IODeviceMemory::withRange(address, bytes);
        if (!range) return nullptr;
        IOMemoryMap *mapping = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        return mapping;
    }

    static void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }

    static volatile uint32_t *address(void *base, unsigned offset) {
        return reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base) + offset);
    }

    uint32_t read(unsigned offset) const { return words[offset / 4]; }

    void write(unsigned offset, uint32_t value) {
        words[offset / 4] = value;
        barrier();
    }

    bool waitFor(unsigned offset, unsigned mask, unsigned value, unsigned ms) const {
        for (unsigned i = 0; i < ms; ++i) {
            if ((read(offset) & mask) == value) return true;
            IOSleep(1);
        }
        return (read(offset) & mask) == value;
    }

    bool halt() {
        if (!words || !waitFor(status, notReady, 0, 1000)) return false;
        write(command, read(command) & ~(run | interrupt));
        return waitFor(status, halted, halted, 100);
    }

    // UEFI has already enabled the PHYs, reference clocks and both USB-A
    // supplies. The Type-C worker powers its wrapper separately. A gated
    // AXI branch may have CLK_OFF set while its hardware vote is active.
    bool clocksReady(const RadxaQ8BUsbPort &port) {
        IOMemoryMap *gcc = map(port.clockBase, 0x1000);
        if (!gcc) return false;
        auto *regs = reinterpret_cast<volatile uint32_t *>(gcc->getVirtualAddress());
        const unsigned bcr = regs[0];
        domain = regs[0x04 / 4];
        master = regs[0x10 / 4];
        const unsigned aggr = port.typeC() ? 0x80 : 0x84;
        axi = regs[aggr / 4];
        cfg = regs[(aggr + 4) / 4];
        gcc->release();
        IOLog("[Q8B] %s bcr=%x gdsc=%x master=%x axi=%x cfg=%x\n", port.name, bcr, domain, master, axi, cfg);
        return !(bcr & 1) && (domain & powered) && (master & 0x80000001u) == 1 &&
               (axi & 1) && (cfg & 1);
    }

    bool haltPeripheral() {
        constexpr uint32_t runStop = 1u << 31;
        uint32_t dctl = read(0xc704);
        if (dctl & runStop) write(0xc704, dctl & ~runStop);
        return waitFor(0xc70c, 1u << 22, 1u << 22, 500);
    }

    // Synopsys recommends P0 during PHY training. A suspended PIPE may
    // never lock after the cable is reversed. Called only with DMA stopped.
    void wakePhys() {
        write(0xc200, read(0xc200) & ~(1u << 6));
        write(0xc2c0, read(0xc2c0) & ~(1u << 17));
    }

    int deviceMode() {
        const unsigned hwMode = read(0xc140) & 3;
        if (hwMode != 0 && hwMode != 2) return -3;
        const uint32_t config = read(0xc110);
        write(0xc110, (config & ~0x3000u) | 0x2000);
        IOSleep(2);
        global = read(0xc110);
        return (global & 0x3000) == 0x2000 ? 0 : -3;
    }

    // Drain the previous owner before touching either PHY, including a
    // firmware UDC left by the downloader. The PPM owns VBUS in both roles.
    int takeOver(const RadxaQ8BUsbPort &port) {
        if (!clocksReady(port)) return -1;
        if (!registers) registers = map(port.core, 0xd950);
        if (!registers || !registers->getVirtualAddress()) return -2;
        words = reinterpret_cast<volatile uint32_t *>(registers->getVirtualAddress());
        id = read(0xc120);
        global = read(0xc110);
        if ((id >> 16) != 0x3331 && (id >> 16) != 0x3332 && (id >> 16) != 0x5533) return -3;
        constexpr unsigned roleMask = 3u << 12, device = 2u << 12, host = 1u << 12;
        const unsigned mode = global & roleMask;
        if (mode != host && !port.typeC()) return -3;
        if (mode == device || (mode == roleMask && (read(0xcc10) & 1))) {
            return haltPeripheral() ? 0 : -4;
        }
        if (mode == host || mode == roleMask) {
            if (!layout() || !halt()) return -4;
        }
        return 0;
    }

    bool layout() {
        capability = read(0);
        params = read(4);
        return decode(capability, params, read(0x18)) && (read(0x10) & 1) && (read(status + 4) & 1);
    }

    int hostMode() {
        const unsigned hwMode = read(0xc140) & 3;
        if (hwMode != 1 && hwMode != 2) return -3;
        constexpr unsigned host = 1u << 12;
        uint32_t config = read(0xc110);
        if ((config & 0x3000) != host) {
            write(0xc110, (config & ~0x3000u) | host);
            IOSleep(2);
        }
        global = read(0xc110);
        if ((global & 0x3000) != host || !layout()) return -3;
        if (!halt()) return -4;
        // Drop all firmware rings while still using the firmware DMA domain.
        write(command, reset);
        IODelay(10);
        if (!waitFor(command, reset, 0, 1000) || !waitFor(status, notReady | halted, halted, 1000))
            return -5;
        // DWC3 3.1 host settings from UniXNU/QcomDwc3. Prevent clock gating,
        // disable HS/SS parking, use the 1.80a packet gap and split control.
        write(0xc110, read(0xc110) | 1);
        uint32_t control = read(0xc11c) | (1u << 8) | (3u << 16);
        const uint32_t version = read(0xc1a0);
        if ((id >> 16) == 0x3331 && version >= 0x3137302a) control = (control & ~(7u << 21)) | (1u << 21);
        write(0xc11c, control);
        write(0xc12c, read(0xc12c) | (1u << 17));
        // DWC_usb31 STAR 9001346572 (Linux dwc3_core_init): a USB2
        // endpoint continuously returning NAK can pin its cache index
        // and starve another endpoint. Only 1.70a and 1.80a need this.
        if ((id >> 16) == 0x3331 && (version == 0x3137302a || version == 0x3138302a)) {
            constexpr uint32_t guctl3 = 0xc60c, disableRetry = 1u << 16;
            const uint32_t before = read(guctl3);
            if (!(before & disableRetry)) write(guctl3, before | disableRetry);
            const uint32_t after = read(guctl3);
            IOLog("[Q8B] USB version=%x guctl3=%x/%x\n", version, before, after);
            if (!(after & disableRetry)) return -12;
        } else {
            IOLog("[Q8B] USB version=%x\n", version);
        }
        return 0;
    }
};
