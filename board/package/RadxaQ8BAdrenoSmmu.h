// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Cold admission for the SC8280XP's dedicated 4 KiB SMMU. The GMU is held
// in reset and no GPU master is running until both banks are programmed.
// Adapted from gaokun3/macos GaokunCold.cpp (BSD-2-Clause-Patent).
struct RadxaQ8BAdrenoSmmu {
    uint32_t id, id1, id2, control, fault, kept, index, match, route;
    unsigned slot[3], asid[2], phase;
    static constexpr uint32_t faultRoute = 2u << 16;
    static constexpr unsigned capacity = 10;
    static constexpr unsigned gpuStreams[] = {0, 1, 5};

    template<class IO>
    bool claim(IO &io) {
        phase = 1;
        id = io.read(0x20);
        id1 = io.read(0x24);
        id2 = io.read(0x28);
        control = io.read(0);
        fault = io.read(0x48);
        const bool extended = id & (1u << 8);
        const unsigned sidBits = (id >> 9) & 15;
        // Q8B firmware exposes nine stream entries and seven context
        // banks. The counts are independent even with the same SoC.
        const unsigned groups = id & 255;
        const unsigned banks = id1 & 255;
        const bool geometry = (groups == 9 && banks == 7) || (groups == 10 && banks == 10);
        if (!geometry || !(id & (1u << 27)) || !(id & (1u << 30)) ||
            (!extended && sidBits < 12) || bool(control & 8) != extended ||
            (id1 & 0xf0ff0000u) != 0x30000000 || !(id2 & (1u << 12)) ||
            ((id2 >> 4) & 15) != 1 || (id2 & 15) > 5 || ((id2 >> 8) & 15) > 5 ||
            control == UINT32_MAX || fault) return false;

        phase = 2;
        uint32_t used = 1;
        for (index = 0; index < banks; ++index) {
            const unsigned cb = 0x10000 + index * 0x1000;
            if ((io.read(cb) & 1u) || (io.read(cb + 0x58) & 0xc00001feu)) return false;
            const uint64_t ttbr = io.read64(cb + 0x20);
            if (ttbr == UINT64_MAX) return false;
            const unsigned assigned = unsigned(ttbr >> 48) & 255;
            if (assigned < 16) used |= 1u << assigned;
        }
        // Process VMs start at 16. Keep the two boot ASIDs below them.
        unsigned allocated = 0;
        for (unsigned a = 1; a < 16 && allocated < 2; ++a)
            if (!(used & (1u << a))) asid[allocated++] = a;
        if (allocated != 2) return false;

        phase = 3;
        const unsigned sidMask = extended ? 0xffffu : (1u << sidBits) - 1;
        unsigned found = 0;
        uint32_t matches[capacity], routes[capacity];
        for (index = 0; index < groups; ++index) {
            match = matches[index] = io.read(0x800 + index * 4);
            route = routes[index] = io.read(0xc00 + index * 4);
            if (match == UINT32_MAX || route == UINT32_MAX) return false;
            const bool valid = extended ? bool(route & (1u << 10)) : (match >> 31);
            const unsigned type = (route >> 16) & 3;
            if (!valid) {
                if (found < 3 && !match && (route == 0 || route == 1u << 16 || type == 2))
                    slot[found++] = index;
                continue;
            }
            const unsigned bank = route & 255;
            if (type == 3 || (!type && (bank < 2 || bank >= banks))) return false;
            const unsigned ignore = ((match >> 16) & (extended ? 0xffffu : 0x7fffu)) | 0xc00u;
            for (unsigned sid : gpuStreams)
                if (!((match ^ sid) & sidMask & ~ignore)) return false;
            kept |= 1u << index;
        }
        if (found != 3) return false;

        phase = 4;
        const uint32_t desired = (control & ~1u) | 0x406u;
        if (kept && control != desired) return false;
        for (unsigned s : slot) {
            index = s;
            if (io.read(0x800 + s * 4) || io.read(0xc00 + s * 4) != routes[s]) return false;
            if (routes[s] != faultRoute && !io.set(0xc00 + s * 4, faultRoute)) return false;
        }
        if (io.read(0) != control || (control != desired && !io.set(0, desired))) return false;
        control = desired;
        // Revalidate the full snapshot after writes, including slots which
        // were empty during the initial scan. Never evict a late owner.
        for (unsigned s : slot) routes[s] = faultRoute;
        for (index = 0; index < banks; ++index) {
            const unsigned cb = 0x10000 + index * 0x1000;
            if ((io.read(cb) & 1u) || (io.read(cb + 0x58) & 0xc00001feu)) return false;
        }
        for (index = 0; index < groups; ++index) {
            if (io.read(0x800 + index * 4) != matches[index] ||
                io.read(0xc00 + index * 4) != routes[index]) return false;
        }
        fault = io.read(0x48);
        phase = 5;
        return !fault && io.read(0) == control;
    }
};
