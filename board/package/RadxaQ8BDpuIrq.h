// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linux v6.12 and v6.18 msm/disp/dpu1: catalog/dpu_8_0_sc8280xp.h
// (intf_6), dpu_hwio.h and dpu_hw_interrupts.c (MDP_SSPP_TOP0_INTR).
// msm_mdss.c and sc8280xp.dtsi: MDSS0 summary bit 0 dispatches the MDP.
// Radxa linux-7.3.6 sc8280xp-radxa-dragon-q8b.dts: DP2 feeds CH7218A.
#pragma once
#include "RadxaQ8BDpuPipe.h"

// Serialize all calls, including the ISR, against other INTR_EN writers.
// Use ordered 32-bit MDSS0 IO. Validate the pipe and mask the parent before
// enable. On fault keep the parent masked and check disable before teardown.
struct RadxaQ8BDpuIrq {
    static constexpr uint32_t vsync = 1u << 17, underrun = 1u << 16;
    static constexpr uint32_t mask = vsync | underrun;
    static constexpr uint32_t summary = 0x10, mdp = 1u;
    static constexpr uint32_t intrEn = 0x1010, intrStatus = 0x1014, intrClear = 0x1018;

    // Last probe or IRQ snapshot, including the values leading to a fault.
    uint32_t top = 0, en = 0, status = 0;
    bool active = false, fault = false;

    RadxaQ8BDpuIrq() = default;
    RadxaQ8BDpuIrq(const RadxaQ8BDpuIrq &) = delete;
    RadxaQ8BDpuIrq &operator=(const RadxaQ8BDpuIrq &) = delete;

    // Read-only. Refuse a busy parent, a firmware owner of either source,
    // or an enabled interrupt already pending in the shared register.
    template<class IO>
    bool probe(IO &io) {
        if (owned || io.read(0) != 0x80000000 || io.read(0x1000) != 0x80000000)
            return false;
        const uint32_t link = io.read(RadxaQ8BDpuPipe::intf + 0x26c);
        if (link == UINT32_MAX || !(link & 1u) || io.read(RadxaQ8BDpuPipe::intf) != 1 ||
            io.read(RadxaQ8BDpuPipe::ctl + 0xf4) != (1u << 6) ||
            (io.read(RadxaQ8BDpuPipe::intf + 0x25c) & 15u) != 2) return false;
        snapshot(io);
        return available();
    }

    template<class IO>
    bool enable(IO &io) {
        if (!probe(io)) return false;
        // Drop stale raw events before unmasking. Never replay STATUS as W1C.
        io.write(intrClear, mask);
        snapshot(io);
        if (!available() || (status & mask)) {
            fault = true;
            return false;
        }
        owned = mask;
        const uint32_t requested = en | mask;
        io.write(intrEn, requested);
        en = io.read(intrEn);
        if (en != requested) {
            fail(io);
            return false;
        }
        active = true;
        fault = false;
        return true;
    }

    // Returns confirmed raw source bits. Even a real VSYNC only wakes the
    // worker. RadxaQ8BDpuPipe::confirm still checks the frame, address and flush.
    template<class IO>
    uint32_t ack(IO &io) {
        if (!active) return 0;
        snapshot(io);
        if (top == UINT32_MAX || status == UINT32_MAX || en == UINT32_MAX ||
            (en & mask) != mask) return fail(io);
        if (!top) return 0;
        const uint32_t pending = status & en & mask;
        if (!(top & mdp) || !pending) return fail(io);
        io.write(intrClear, pending);
        if (io.read(intrStatus) & pending) return fail(io);
        // An unhandled level source can keep the parent asserted. Preserve
        // its evidence and mask only our pair. Report any simultaneous edge.
        if (top != mdp || (status & en & ~mask) || (pending & underrun)) fail(io);
        return pending;
    }

    // Mask first, then drain just the sources released by this call. A raw
    // VSYNC can latch again while masked. EN readback establishes quiescence.
    template<class IO>
    bool disable(IO &io) {
        if (!owned) return true;
        const uint32_t released = maskOwned(io);
        if (released) io.write(intrClear, released);
        if (owned) fault = true;
        return !owned;
    }

private:
    // A failed EN readback may leave live bits. Retain the claim for retry
    // while preventing further dispatch or re-arm.
    uint32_t owned = 0;

    bool available() const {
        return !top && !(en & mask) && (en | mask) != UINT32_MAX &&
               status != UINT32_MAX && !(status & en);
    }

    template<class IO>
    void snapshot(IO &io) {
        top = io.read(summary);
        status = io.read(intrStatus);
        en = io.read(intrEn);
    }

    template<class IO>
    uint32_t maskOwned(IO &io) {
        active = false;
        const uint32_t live = io.read(intrEn);
        if (live == UINT32_MAX) return 0;
        owned &= live;
        if (!owned) return 0;
        const uint32_t previous = owned;
        io.write(intrEn, live & ~owned);
        owned &= io.read(intrEn);
        return previous & ~owned;
    }

    template<class IO>
    uint32_t fail(IO &io) {
        fault = true;
        maskOwned(io);
        return 0;
    }
};
