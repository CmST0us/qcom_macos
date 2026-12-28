// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux v6.12 msm/disp/dpu1: dpu_hw_intf_setup_misr, dpu_hw_setup_misr,
// dpu_hw_collect_misr and dpu_crtc_get_crc.
#pragma once
#include "Q8BDpuPipe.h"

// One diagnostic capture under the display lock. Hold the confirmed surface
// and its contents fixed from begin through sample (or end on cancellation).
// All IO uses the same ordered MDSS0 window as Q8BDpuPipe.
struct Q8BDpuMisr {
    uint32_t armed = 0, frame = 0, address = 0, status = 0;
    uint32_t control = 0, signature = 0, original = 0, restored = 0;

    Q8BDpuMisr() = default;
    Q8BDpuMisr(const Q8BDpuMisr &) = delete;
    Q8BDpuMisr &operator=(const Q8BDpuMisr &) = delete;

    template<class IO>
    bool begin(IO &io, Q8BDpuPipe &pipe) {
        if (owner) return false;
        armed = frame = address = status = 0;
        control = signature = original = restored = 0;
        if (pipe.current == Q8BDpuPipe::gop || !pipe.validate(io) || pipe.frame == UINT32_MAX)
            return false;
        control = io.read(ctrl);
        // Q8B firmware leaves INTF input 1 selected, with the capture engine
        // disabled. Accept only this idle state or the power-on default.
        if (control && control != input) return false;
        original = control;

        owner = &pipe;
        address = pipe.current;
        io.write(ctrl, original | clear);
        io.write(ctrl, config);
        control = io.read(ctrl);
        armed = io.read(counter);
        // Require a fresh ENABLE without stale STATUS. Only compare config
        // fields that the device actually echoes on readback.
        if (!(control & enable) || (control & ~config) || armed == UINT32_MAX) {
            end(io);
            return false;
        }
        return true;
    }

    // The caller waits outside this module. Every sample consumes the arm,
    // including a timeout or a read that straddles a physical frame edge.
    template<class IO>
    bool sample(IO &io) {
        if (!owner) return false;
        uint32_t value = 0;
        const bool valid = collect(io, value);
        if (!end(io) || !valid) return false;
        signature = value;
        return true;
    }

    template<class IO>
    bool end(IO &io) {
        if (!owner) return restored == original;
        // STATUS can be sticky. Restore the original input selection too.
        io.write(ctrl, original | clear);
        io.write(ctrl, original);
        restored = io.read(ctrl);
        owner = nullptr;
        return restored == original;
    }

private:
    static constexpr uint32_t counter = Q8BDpuPipe::intf + 0xac;
    static constexpr uint32_t ctrl = Q8BDpuPipe::intf + 0x180;
    static constexpr uint32_t sig = Q8BDpuPipe::intf + 0x184;
    static constexpr uint32_t enable = 1u << 8, ready = 1u << 9, clear = 1u << 10;
    // Free run, INTF input_sel=1, enabled, one frame per signature.
    static constexpr uint32_t input = 1u << 24;
    static constexpr uint32_t config = (1u << 31) | input | enable | 1u;
    Q8BDpuPipe *owner = nullptr;

    template<class IO>
    bool collect(IO &io, uint32_t &value) {
        frame = io.read(counter);
        const uint32_t elapsed = frame - armed;
        // Discard the partial frame at enable. A wrapped counter may still
        // advance, but a stalled, reversed or ambiguous count is no evidence.
        if (frame == UINT32_MAX || elapsed < 2 || elapsed >= 0x80000000u) return false;
        // validate checks live INTF6, VIG2 SRC0_ADDR and CTL2 FLUSH as
        // well as the route and plane layout on both sides of the signature.
        if (owner->current != address || !owner->validate(io) || owner->frame != frame)
            return false;
        status = io.read(Q8BDpuPipe::intf + 0x26c);
        if (status == UINT32_MAX || !(status & 1u)) return false;
        const uint32_t expected = control | ready;
        control = io.read(ctrl);
        if (control != expected) return false;
        value = io.read(sig);
        return io.read(ctrl) == control && owner->validate(io) &&
               owner->frame == frame && io.read(counter) == frame;
    }
};
