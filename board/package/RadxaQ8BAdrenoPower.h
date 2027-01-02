// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// SC8280XP clocks. Offsets are in bytes, relative to GCC and GPUCC.
// Linux gcc-sc8280xp.c and gpucc-sc8280xp.c. Use the boot PLLs at 200 MHz
// for both roots. GX belongs to the GMU. Keep votes until platform reset.
struct RadxaQ8BAdrenoPower {
    uint32_t initialCx, initialGx, cx, rootGmu, rootHub, branch, value;
    uint32_t state;

    template<class IO>
    bool start(IO &io) {
        state = 1;
        if (!enable(io, GCC, 0x71004)) return false;
        io.point(2);
        initialCx = io.read(CC, 0x1540);
        initialGx = io.read(CC, 0x100c);
        if (initialCx == UINT32_MAX || (initialGx & highBit)) return false;
        const uint32_t gdsc = io.read(CC, 0x106c);
        if (gdsc == UINT32_MAX) return false;
        // Never change the live clock parents of another GMU.
        if (initialCx & highBit) {
            for (uint32_t offset : activeBranches) {
                if (io.read(CC, offset) & highBit) return false;
            }
            if (!io.quiet()) return false;
        }
        state = 2;
        io.point(3);
        if (gdsc & 1u) io.write(CC, 0x106c, gdsc & ~1u);
        if (!poll(io, CC, 0x1540, highBit, highBit, 1000)) return false;
        cx = value;
        if (io.read(CC, 0x106c) & 1u) return false;

        state = 3;
        io.point(4);
        constexpr uint32_t plls = (1u << 15) | (1u << 16);
        const uint32_t before = io.read(GCC, 0x52000);
        if (before == UINT32_MAX) return false;
        if ((before & plls) != plls) {
            io.write(GCC, 0x52000, before | plls);
            io.delay();
        }
        if (!poll(io, GCC, 0x52000, plls, plls, 200)) return false;
        if (!root(io, 0x1120, 0x602, rootGmu) || !root(io, 0x117c, 0x505, rootHub)) return false;
        state = 4;
        io.point(5);
        if (!enable(io, GCC, 0x71010) || !enable(io, GCC, 0x71020) ||
            !enable(io, GCC, 0x7115c)) return false;
        state = 5;
        for (uint32_t offset : branches)
            if (!enable(io, CC, offset)) return false;
        state = 6;
        io.point(6);
        if (!io.quiet()) return false;
        state = 7;
        return true;
    }

private:
    static constexpr unsigned GCC = 0, CC = 1;
    static constexpr uint32_t highBit = 1u << 31;
    static constexpr uint32_t activeBranches[] = {0x1078, 0x1098, 0x109c};
    static constexpr uint32_t branches[] = {0x1170, 0x109c, 0x1078, 0x1098, 0x1178, 0x1204, 0x5000};

    template<class IO>
    bool poll(IO &io, unsigned block, unsigned offset, uint32_t mask, uint32_t want, unsigned attempts) {
        branch = offset;
        for (unsigned i = 0; i < attempts; ++i) {
            value = io.read(block, offset);
            if (value == UINT32_MAX) return false;
            if ((value & mask) == want) return true;
            io.delay();
        }
        return false;
    }

    template<class IO>
    bool enable(IO &io, unsigned block, unsigned offset) {
        const uint32_t old = io.read(block, offset);
        if (old == UINT32_MAX) return false;
        if (!(old & 1)) io.write(block, offset, old | 1u);
        branch = offset;
        // SC8280XP GPU_CC_AHB_CLK uses BRANCH_HALT_DELAY. On Q8B the
        // enable request reads back as zero even with CLK_OFF deasserted.
        const bool ahb = block == CC && offset == 0x1078;
        if (ahb) io.delay();
        for (unsigned i = 0; i < 200; ++i) {
            value = io.read(block, offset);
            if (value == UINT32_MAX) return false;
            // clk_branch2 accepts NoC FSM ON. On HW-gated DDR branches,
            // an idle fabric can report CLK_OFF despite an active vote.
            const bool idle = block == GCC && (offset == 0x71010 || offset == 0x7115c) && (value & 2);
            const bool running = !(value & highBit) || ((value >> 28) & 7) == 2;
            if (running || (idle && (value & 1))) return true;
            io.delay();
        }
        return false;
    }

    template<class IO>
    bool root(IO &io, unsigned offset, uint32_t config, uint32_t &actual) {
        if (io.read(CC, offset) & 1u) return false;
        io.write(CC, offset, 2);
        io.write(CC, offset + 4, config);
        io.write(CC, offset, 0x13);
        if (!poll(io, CC, offset, 0x11, 0, 200)) return false;
        io.write(CC, offset, 0);
        actual = io.read(CC, offset + 4);
        return actual == config;
    }
};
