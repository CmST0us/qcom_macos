// SPDX-License-Identifier: BSD-2-Clause-Patent
// PI3USB102 SBU crossbar and CC_DIR wiring from sc8280xp-radxa-dragon-q8b.dts.
// CC_DIR is an input from the port controller. Neither this mux nor the
// QSCRATCH session signals control the external VBUS regulator.
#pragma once
#include "RadxaQ8BPcieWindow.h"
#include "RadxaQ8BUsbPorts.h"

class RadxaQ8BTypeCPins {
    struct Pin : RadxaQ8BPcieWindow {
        static constexpr uint32_t outputEnable = 1u << 9;
        bool select(unsigned pin) {
            if (!open(0x0f100000 + (pin << 12), 8)) return false;
            const uint32_t cfg = read(0);
            return cfg != UINT32_MAX && (cfg & 0x1800) != 0x800 && !(cfg & 0x3c);
        }
        bool drive(bool high) {
            const uint32_t out = read(4);
            if (out == UINT32_MAX) return false;
            write(4, (out & ~2u) | (high ? 2 : 0));
            // Latch the value before switching OE, 16 mA push-pull.
            const uint32_t mode = outputEnable | (7u << 6);
            write(0, (read(0) & ~0x3ffu) | mode);
            return (read(0) & 0x3ff) == mode && bool(read(4) & 2) == high;
        }
    };
    Pin direction{}, enableN{}, swap{};

public:
    bool orientation(const RadxaQ8BUsbPort &port, bool &flipped) {
        if (!direction.select(port.orientation)) return false;
        const uint32_t cfg = direction.read(0);
        if (cfg & Pin::outputEnable) direction.write(0, cfg & ~Pin::outputEnable);
        const uint32_t input = direction.read(4);
        if (input == UINT32_MAX) return false;
        flipped = input & 1;
        return true;
    }

    bool sbu(const RadxaQ8BUsbPort &port, bool active, bool flipped) {
        if (!enableN.select(port.sbuEnableN) || !enableN.drive(true)) return false;
        if (!active) return true;
        return swap.select(port.sbuSelect) && swap.drive(flipped) && enableN.drive(false);
    }
};
