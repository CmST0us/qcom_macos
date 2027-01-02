// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux v6.12 msm/disp/dpu1: dpu_hw_intf_setup_misr, dpu_hw_setup_misr,
// dpu_hw_collect_misr and dpu_crtc_get_crc.
#pragma once
#include "RadxaQ8BDpuPipe.h"

// For a single capture hold the confirmed surface and its contents fixed
// under the display lock from begin through sample (or end on cancellation).
// For continuous capture serialize begin, stream and end with the IRQ lock.
// All IO uses the same ordered MDSS0 window as RadxaQ8BDpuPipe.
struct RadxaQ8BDpuMisr {
    enum class Boundary { Reject, ReadNext };
    uint32_t armed = 0, frame = 0, address = 0, status = 0;
    uint32_t control = 0, signature = 0, original = 0, restored = 0;
    uint32_t discardedFrame = 0, finalFrame = 0, finalControl = 0;
    bool retried = false;

    RadxaQ8BDpuMisr() = default;
    RadxaQ8BDpuMisr(const RadxaQ8BDpuMisr &) = delete;
    RadxaQ8BDpuMisr &operator=(const RadxaQ8BDpuMisr &) = delete;

    // A failed begin, sample or end can still owe a restore. Keep this
    // instance and retry end under the same lock before handing off MISR.
    bool owned() const { return owner != nullptr; }

    template<class IO>
    bool begin(IO &io, RadxaQ8BDpuPipe &pipe) {
        if (owned()) return false;
        armed = frame = address = status = 0;
        control = signature = original = restored = 0;
        discardedFrame = finalFrame = finalControl = 0;
        retried = false;
        if (pipe.current == RadxaQ8BDpuPipe::gop || !pipe.validate(io) || pipe.frame == UINT32_MAX)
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
        capturing = true;
        return true;
    }

    // Keep the original arm and the same immutable producer for a still.
    // Never use the value read across an edge. Only a complete new read on
    // the immediately following frame can replace it.
    template<class IO>
    bool sample(IO &io, Boundary boundary = Boundary::Reject) {
        if (!capturing) return false;
        uint32_t value = 0;
        auto result = collect(io, value);
        if (result == Read::Crossed && boundary == Boundary::ReadNext) {
            discardedFrame = frame;
            retried = true;
            result = collect(io, value);
            if (frame != discardedFrame + 1) result = Read::Invalid;
        }
        if (!end(io) || result != Read::Stable) return false;
        signature = value;
        return true;
    }

    // Read the INTF6 output for one IRQ frame. A flip can be in flight, so
    // leave the worker's pipe state alone. The caller ends the stream.
    template<class IO>
    bool stream(IO &io, uint32_t hw, uint32_t &crc) const {
        // Skip the first two vblanks after enable, as in dpu_crtc_get_crc.
        const uint32_t elapsed = hw - armed;
        if (!capturing || hw == UINT32_MAX || elapsed <= 2 || elapsed >= 0x80000000u)
            return false;

        const auto active = [&io]() {
            const uint32_t link = io.read(RadxaQ8BDpuPipe::intf + 0x26c);
            return link != UINT32_MAX && (link & 1u) && io.read(RadxaQ8BDpuPipe::intf) == 1;
        };
        const uint32_t expected = control | ready;
        if (io.read(counter) != hw || !active() || io.read(ctrl) != expected) return false;
        const uint32_t value = io.read(sig);
        if (io.read(ctrl) != expected || !active() || io.read(counter) != hw) return false;
        crc = value;
        return true;
    }

    template<class IO>
    bool end(IO &io) {
        if (!owned()) return true;
        capturing = false;
        // STATUS can be sticky. Restore the original input selection too.
        io.write(ctrl, original | clear);
        io.write(ctrl, original);
        restored = io.read(ctrl);
        if (restored != original) return false;
        owner = nullptr;
        return true;
    }

private:
    static constexpr uint32_t counter = RadxaQ8BDpuPipe::intf + 0xac;
    static constexpr uint32_t ctrl = RadxaQ8BDpuPipe::intf + 0x180;
    static constexpr uint32_t sig = RadxaQ8BDpuPipe::intf + 0x184;
    static constexpr uint32_t enable = 1u << 8, ready = 1u << 9, clear = 1u << 10;
    // Free run, INTF input_sel=1, enabled, one frame per signature.
    static constexpr uint32_t input = 1u << 24;
    static constexpr uint32_t config = (1u << 31) | input | enable | 1u;
    RadxaQ8BDpuPipe *owner = nullptr;
    bool capturing = false;
    enum class Read { Invalid, Crossed, Stable };

    template<class IO>
    Read collect(IO &io, uint32_t &value) {
        finalFrame = finalControl = 0;
        frame = io.read(counter);
        const uint32_t elapsed = frame - armed;
        // Discard the partial frame at enable. A wrapped counter may still
        // advance, but a stalled, reversed or ambiguous count is no evidence.
        if (frame == UINT32_MAX || elapsed < 2 || elapsed >= 0x80000000u) return Read::Invalid;
        // validate checks live INTF6, VIG2 SRC0_ADDR and CTL2 FLUSH as
        // well as the route and plane layout on both sides of the signature.
        if (owner->current != address || !owner->validate(io)) return Read::Invalid;
        status = io.read(RadxaQ8BDpuPipe::intf + 0x26c);
        if (status == UINT32_MAX || !(status & 1u)) return Read::Invalid;
        const uint32_t expected = control | ready;
        control = io.read(ctrl);
        if (control != expected) return Read::Invalid;
        const uint32_t before = owner->frame;
        if (before != frame && (before == UINT32_MAX || before != frame + 1)) return Read::Invalid;
        if (before == frame) value = io.read(sig);
        finalControl = io.read(ctrl);
        if (finalControl != control || !owner->validate(io)) return Read::Invalid;
        finalFrame = io.read(counter);
        if (before == frame && owner->frame == frame && finalFrame == frame) return Read::Stable;
        if (finalFrame == UINT32_MAX || finalFrame != frame + 1 ||
            (owner->frame != before && owner->frame != finalFrame)) return Read::Invalid;
        return Read::Crossed;
    }
};
