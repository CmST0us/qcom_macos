// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP sc8280xp.dtsi and Dragon Q8B V1.30 sheets 3, 33 and 36.
// Bus zero keeps the built-in hub's location IDs. dt interrupts are SPI
// numbers; armcpu_spi_attach takes the GIC interrupt ID (SPI + 32).
#pragma once
#include <stdint.h>

struct RadxaQ8BUsbPort {
    const char *name;
    unsigned bus;
    uint32_t core, clockBase;
    unsigned irq, sid;
    unsigned orientation, sbuEnableN, sbuSelect;

    constexpr bool typeC() const { return bus != 0; }
    constexpr unsigned index() const { return bus - 1; }
};

constexpr RadxaQ8BUsbPort radxaUsbMp = {
    "q8b-usb-mp", 0, 0x0a400000, 0x001ab000, 133 + 32, 0x800, 0, 0, 0
};
constexpr RadxaQ8BUsbPort radxaUsbC[] = {
    {"radxa-q8b-usb-c0", 1, 0x0a600000, 0x0010f000, 803 + 32, 0x820, 166, 101, 164}, // J15
    {"radxa-q8b-usb-c1", 2, 0x0a800000, 0x00110000, 810 + 32, 0x860, 49, 48, 47},   // J8
};

// Decode the xHCI capability registers before looking at PORTSC or IMAN.
// The MP block has six root ports; the two DRD blocks advertise their own
// root-port and event-ring counts. Never index a register outside the BAR.
struct RadxaQ8BXhciLayout {
    static constexpr unsigned hostSize = 0x8000;
    unsigned command = 0, status = 0, runtime = 0, ports = 0, sources = 0;

    bool decode(uint32_t cap, uint32_t params, uint32_t rt) {
        command = cap & 255;
        status = command + 4;
        ports = params >> 24;
        sources = (params >> 8) & 0x7ff;
        runtime = rt & ~31u;
        if (command < 0x20 || (command & 3) || !ports || !sources || !(params & 255)) return false;
        if (0x20 * (sources + 1) > hostSize) return false;
        return runtime >= portOffset(ports) && runtime <= hostSize - 0x20 * (sources + 1);
    }

    unsigned portOffset(unsigned i) const { return command + 0x400 + 16 * i; }
    unsigned interrupter(unsigned i) const { return runtime + 0x20 * (i + 1); }
    unsigned sourceMask() const { return sources >= 32 ? UINT32_MAX : (1u << sources) - 1; }
};
