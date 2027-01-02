// SPDX-License-Identifier: BSD-2-Clause-Patent
// DesignWare unrolled outbound mappings shared by the two Q8B root ports.
#pragma once
#include <stdint.h>

template <typename Window>
struct RadxaQ8BPcieOutbound {
    static constexpr uint32_t high = 1u << 31;
    static constexpr unsigned atuOffset = 0x1000;
    uint64_t base;
    uint32_t length, target, type, flags;

    bool valid(const Window &dbi, unsigned offset) const {
        const uint32_t ctrl = dbi.read(offset + 4);
        // A fixed-BDF firmware CFG0 window at the same address is also
        // usable. In shift mode ECAM bits 27:12 already encode 01:00.0.
        const bool fixed = type == 4 && ctrl == high;
        const uint32_t destination = fixed ? 1u << 24 : target;
        const uint32_t limit = dbi.read(offset + 0x10);
        const uint32_t last = uint32_t(base + length - 1);
        return (fixed || ctrl == (high | flags)) && dbi.read(offset) == type &&
               dbi.read(offset + 8) == uint32_t(base) && dbi.read(offset + 0xc) == base >> 32 &&
               limit >= last && limit <= (type == 4 ? last : (last | 0x0fffffffu)) &&
               dbi.read(offset + 0x20) == base >> 32 && dbi.read(offset + 0x14) == destination &&
               dbi.read(offset + 0x18) == 0;
    }

    bool install(Window &dbi, unsigned &slot) const {
        unsigned available = 0;
        slot = 0;
        // Eight outbound banks in the 4 KiB iATU page. Preserve unrelated
        // firmware windows and reject overlapping translations. Inbound
        // banks (+0x100), MSI routing and DMA policy belong to the platform.
        for (unsigned off = atuOffset; off < atuOffset + 0x1000; off += 0x200) {
            const uint32_t ctrl = dbi.read(off + 4);
            if (ctrl == UINT32_MAX) return false;
            if (!(ctrl & high)) {
                if (!available) available = off;
                continue;
            }
            const uint64_t start = (uint64_t(dbi.read(off + 0xc)) << 32) | dbi.read(off + 8);
            const uint64_t end = (uint64_t(dbi.read(off + 0x20)) << 32) | dbi.read(off + 0x10);
            IOLog("[q8b-pcie] window +%x type=%x ctrl=%x base=%llx end=%llx target=%x/%x\n",
                  off, dbi.read(off), ctrl, start, end, dbi.read(off + 0x18), dbi.read(off + 0x14));
            if (end < start) return false;
            if (start >= base + length || end < base) continue;
            if (slot || !valid(dbi, off)) return false;
            slot = off;
        }
        if (slot) return true;
        if (!available || (dbi.read(available + 4) & high)) return false;
        slot = available;
        dbi.write(slot + 8, uint32_t(base));
        dbi.write(slot + 0xc, base >> 32);
        dbi.write(slot + 0x10, uint32_t(base + length - 1));
        dbi.write(slot + 0x20, base >> 32);
        dbi.write(slot + 0x14, target);
        dbi.write(slot + 0x18, 0);
        dbi.write(slot, type);
        dbi.write(slot + 4, high | flags);
        for (unsigned i = 0; i < 200; ++i) {
            if (dbi.read(slot + 4) & high) {
                if (valid(dbi, slot)) return true;
                break;
            }
            IODelay(10);
        }
        dbi.write(slot + 4, 0);
        return false;
    }
};
