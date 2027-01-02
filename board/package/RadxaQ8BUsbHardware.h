// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP fixed-host USB MP. Register layout: Linux sc8280xp.dtsi,
// gcc-sc8280xp.c, DWC3 globals and xHCI 1.1 (Q8B firmware configuration).
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>

struct RadxaQ8BUsbHardware {
    static constexpr uint64_t core = 0x0a400000;
    static constexpr unsigned irq = 165;
    static constexpr unsigned hostSize = 0x8000;
    static constexpr unsigned command = 0x20, status = 0x24;
    static constexpr unsigned runtime = 0x1000;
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
    // supplies. Check just the MP branches before touching the core. A gated
    // AXI branch may have CLK_OFF set while its hardware vote is active.
    bool clocksReady() {
        IOMemoryMap *gcc = map(0x001ab000, 0x1000);
        if (!gcc) return false;
        auto *regs = reinterpret_cast<volatile uint32_t *>(gcc->getVirtualAddress());
        const unsigned bcr = regs[0];
        domain = regs[0x04 / 4];
        master = regs[0x10 / 4];
        axi = regs[0x84 / 4];
        cfg = regs[0x88 / 4];
        gcc->release();
        IOLog("[Q8B] USB MP bcr=%x gdsc=%x master=%x axi=%x cfg=%x\n", bcr, domain, master, axi, cfg);
        return !(bcr & 1) && (domain & powered) && (master & 0x80000001u) == 1 &&
               (axi & 1) && (cfg & 1);
    }

    int acquire() {
        if (!clocksReady()) return -1;
        registers = map(core, 0xd950);
        if (!registers) return -2;
        words = reinterpret_cast<volatile uint32_t *>(registers->getVirtualAddress());
        id = read(0xc120);
        global = read(0xc110);
        capability = read(0);
        params = read(4);
        IOLog("[Q8B] USB MP id=%x gctl=%x cap=%x params=%x rt=%x\n",
              id, global, capability, params, read(0x18));
        // Reject another controller or a different operational register layout.
        if ((id >> 16) != 0x3331 || (global & 0x3000) != 0x1000 ||
            (capability & 255) != command || (params >> 24) != 6 ||
            ((params >> 8) & 0x7ff) != 3 || (read(0x18) & ~31u) != runtime ||
            !(read(0x10) & 1) || !(read(0x28) & 1)) return -3;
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
        if (version >= 0x3137302a) control = (control & ~(7u << 21)) | (1u << 21);
        write(0xc11c, control);
        write(0xc12c, read(0xc12c) | (1u << 17));
        // DWC_usb31 STAR 9001346572 (Linux dwc3_core_init): a USB2
        // endpoint continuously returning NAK can pin its cache index
        // and starve another endpoint. Only 1.70a and 1.80a need this.
        if (version == 0x3137302a || version == 0x3138302a) {
            constexpr uint32_t guctl3 = 0xc60c, disableRetry = 1u << 16;
            const uint32_t before = read(guctl3);
            if (!(before & disableRetry)) write(guctl3, before | disableRetry);
            const uint32_t after = read(guctl3);
            IOLog("[Q8B] USB MP version=%x guctl3=%x/%x\n", version, before, after);
            if (!(after & disableRetry)) return -12;
        } else {
            IOLog("[Q8B] USB MP version=%x\n", version);
        }
        return 0;
    }
};
