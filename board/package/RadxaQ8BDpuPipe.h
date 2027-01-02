// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP DPU 8.0, Q8B UEFI handoff observed in m3b-09a0b3f2.
// Linux msm/disp/dpu1: catalog/dpu_8_0_sc8280xp.h, dpu_hw_{ctl,sspp,lm,intf}.c,
// dpu_encoder_phys_vid.c. Post-arm sampling follows gaokun3/macos GaokunDpuFlip.h.
#pragma once
#include <stdint.h>

// One serialized owner. IO supplies ordered 32-bit read(off) and write(off, value)
// at byte offsets from MDSS0 (0x0ae00000), including the MDP offset of 0x1000.
// The caller fences the producer, checks the linear BGRA layout, and holds both
// mappings until confirm succeeds, including across timeouts and GOP recovery.
struct RadxaQ8BDpuPipe {
    static constexpr uint32_t sspp = 0x9000, ctl = 0x18000, lm = 0x47000, intf = 0x3b000;
    static constexpr uint32_t width = 1920, height = 1080, size = (height << 16) | width;
    static constexpr uint32_t gop = 0xc6200000, stride = width * 4, bytes = stride * height;
    static constexpr uint32_t bgra = 0x237ff, unpack = 0x03020001, pixelExtension = 1u << 31;
    static constexpr uint32_t flushMask = 1u << 2; // VIG0..3 use bits 0, 1, 2, 18.
    enum Phase : unsigned {
        Cold, Version, Route, Layout, Link, Address, Busy, WaitingFrame, Ready, Submitted
    };
    unsigned phase = Cold;
    uint32_t current = 0, pending = 0, frame = 0, line = 0, flush = 0;
    uint32_t frameLines = 0;

    RadxaQ8BDpuPipe() = default;
    RadxaQ8BDpuPipe(const RadxaQ8BDpuPipe &) = delete;
    RadxaQ8BDpuPipe &operator=(const RadxaQ8BDpuPipe &) = delete;

    // Read-only. Validate again after at least one real INTF6 frame before takeover.
    template<class IO>
    bool probe(IO &io) {
        if (pending || (current && current != gop)) return false;
        current = 0;
        running = false;
        if (!matches(io, gop)) return false;
        current = gop;
        armed = frame;
        phase = WaitingFrame;
        return true;
    }

    template<class IO>
    bool validate(IO &io) {
        if (!current || pending || !matches(io, current)) return false;
        if (!running && !advanced(frame, armed)) {
            phase = WaitingFrame;
            return false;
        }
        running = true;
        phase = Ready;
        return true;
    }

    // A hot-plug can land between almost every pair of IRQs during motion.
    // Join the already fenced, mapped submission without consuming its edge.
    template<class IO>
    bool canMirror(IO &io, uint32_t address) const {
        if (!running || !current || address != (pending ? pending : current)) return false;
        RadxaQ8BDpuPipe sample;
        return sample.matches(io, address, pending != 0);
    }

    // Only pass a prepared full-frame display IOVA, never a GPU VA or a CPU PA.
    template<class IO>
    bool submit(IO &io, uint64_t iova) {
        if (pending || !current) return false;
        if (!iova || (iova & 4095u) || iova > (1ull << 32) - bytes ||
            overlaps(iova, gop) || overlaps(iova, current)) {
            phase = Address;
            return false;
        }
        if (!validate(io)) return false;
        program(io, uint32_t(iova));
        return true;
    }

    // A timeout can leave the new address programmed but unconfirmed. Only
    // re-arm GOP once the pipe is idle and still points at an address we own.
    // Already on GOP is a successful no-op. Poll confirm whenever pending != 0.
    template<class IO>
    bool restore(IO &io) {
        if (!current) return false;
        if (pending == gop) return true;
        if (pending) {
            const uint32_t source = io.read(sspp + 0x14);
            if (source != current && source != pending) {
                phase = Address;
                return false;
            }
            if (!matches(io, source)) return false;
        } else {
            if (!validate(io)) return false;
            if (current == gop) return true;
        }
        program(io, gop);
        return true;
    }

    // Keep the hardware evidence from the interrupt separate from the worker's
    // later MMIO sample. A flush that clears between them must wait for another
    // edge, even if the new shadow address is already readable.
    struct Edge {
        uint32_t frame, source, flush, end;
    };

    template<class IO>
    static Edge capture(IO &io) {
        return {io.read(intf + 0xac), io.read(sspp + 0x14),
                io.read(ctl + 0x18), io.read(intf + 0xac)};
    }

    // A shadow address readback, an earlier vblank, or a line change alone
    // cannot retire the previous mapping. Retry samples spanning an edge.
    template<class IO>
    bool confirm(IO &io, const Edge *irq = nullptr) {
        if (!pending) return false;
        const uint32_t before = io.read(intf + 0xac);
        phase = WaitingFrame;
        if (!advanced(before, armed)) return false;
        if (irq && (irq->frame != before || irq->end != before)) return false;
        if (irq && (irq->source != pending || (irq->flush & flushMask))) {
            armed = before;
            return false;
        }
        if (!matches(io, pending)) {
            // An edge observed with VIG2 still pending cannot retire this flip
            // if the bit subsequently clears partway through that same frame.
            if (phase == Busy) armed = before;
            return false;
        }
        if (frame != before) {
            phase = WaitingFrame;
            return false;
        }
        current = pending;
        pending = 0;
        phase = Ready;
        return true;
    }

private:
    uint32_t armed = 0;
    bool running = false;

    static bool overlaps(uint64_t next, uint64_t base) {
        return next < base + bytes && base < next + bytes;
    }

    static bool advanced(uint32_t after, uint32_t before) {
        return after != before && after - before < 0x80000000u;
    }

    template<class IO>
    static bool active(IO &io) {
        // DPU >= 5 reports actual link activity in INTF_STATUS[0].
        const uint32_t status = io.read(intf + 0x26c);
        return status != UINT32_MAX && (status & 1u) && io.read(intf) == 1;
    }

    template<class IO>
    bool matches(IO &io, uint32_t source, bool allowPosted = false) {
        phase = Version;
        if (io.read(0) != 0x80000000 || io.read(0x1000) != 0x80000000) return false;

        // CTL2 routes only VIG2 (FETCH bit 16+2) to LM2 (stage+1 = 5 at
        // bits 8:6 and BORDER_OUT at bit 24). LM2 feeds PP2, INTF6 and DP2.
        phase = Route;
        if (io.read(ctl + 0x14) != 0xf0000000 || io.read(ctl + 0xf4) != (1u << 6) ||
            io.read(ctl + 0xfc) != (1u << 18) || io.read(ctl + 8) != 0x01000140 ||
            io.read(ctl + 0x48) || io.read(ctl + 0x78) || io.read(ctl + 0xa8) ||
            (io.read(intf + 0x25c) & 15u) != 2) return false;
        for (unsigned i = 0; i < 6; ++i) {
            if (i == 2) continue;
            const unsigned other = 0x16000 + i * 0x1000;
            if ((io.read(other + 0xf4) & (1u << 6)) || (io.read(other + 0xfc) & (1u << 18)) ||
                io.read(ctl + (i == 5 ? 0x24 : 4 * i))) return false;
        }

        // One unscaled, non-secure, linear plane, B,G,R,A in memory.
        phase = Layout;
        if (io.read(lm + 4) != size || io.read(sspp) != size || io.read(sspp + 8) ||
            io.read(sspp + 0x0c) != size || io.read(sspp + 0x10) ||
            io.read(sspp + 0x24) != stride || io.read(sspp + 0x30) != bgra ||
            io.read(sspp + 0x34) != unpack || io.read(sspp + 0x38) != pixelExtension ||
            io.read(sspp + 0x70) || io.read(sspp + 0x170)) return false;

        // INTF6 inherits the monitor's blanking from the firmware. DP wide
        // bus carries two pixels per tick. An address flip only needs the
        // existing 1080p plane and a running timing engine.
        phase = Link;
        if (!active(io) || io.read(intf + 4) != 0x800000) return false;
        const uint32_t hsync = io.read(intf + 8);
        const uint32_t ticks = hsync >> 16, pulse = hsync & 0xffff;
        const uint32_t period = io.read(intf + 12);
        if (!pulse || ticks < width / 2 + pulse || period == UINT32_MAX || period % ticks)
            return false;
        frameLines = period / ticks;
        line = io.read(intf + 0xb0);
        if (frameLines <= height || line > frameLines) return false;
        phase = Address;
        if (io.read(sspp + 0x14) != source) return false;
        phase = Busy;
        flush = io.read(ctl + 0x18);
        if (flush == UINT32_MAX || (!allowPosted && (flush & flushMask))) return false;
        frame = io.read(intf + 0xac);
        phase = Link;
        return active(io);
    }

    template<class IO>
    void program(IO &io, uint32_t address) {
        pending = address;
        io.write(sspp + 0x14, address);
        // CTL_FLUSH is a trigger. Never replay the sticky DSPP summary (bit 29).
        io.write(ctl + 0x18, flushMask);
        armed = frame = io.read(intf + 0xac);
        phase = Submitted;
    }
};
