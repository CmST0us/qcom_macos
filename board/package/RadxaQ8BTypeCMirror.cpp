// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP MDSS0. Register and topology references, Linux v6.18:
// arch/arm64/boot/dts/qcom/sc8280xp.dtsi, drivers/gpu/drm/msm/disp/dpu1/
// catalog/dpu_8_0_sc8280xp.h, dpu_hw_{catalog,ctl,sspp,lm,intf,vbif}.c,
// dpu_hw_{pingpong,merge3d,util}.c, dpu_{plane,crtc,encoder,encoder_phys_vid}.c.
// Per-client halt: dpu_vbif.c and Qualcomm kernel/msm 436c1406c404,
// drivers/gpu/drm/msm/sde/sde_vbif.c (sde_vbif_set_xin_halt).
// Offsets here include the 0x1000 displacement from MDSS to MDP.
#include "RadxaQ8BTypeCMirror.h"
#include "RadxaQ8BDpuPipe.h"
#include "RadxaQ8BDpuIrq.h"

namespace {
using Scanout = RadxaQ8BDpuPipe;
constexpr unsigned sourceAddress = 0x14, ctlTop = 0x14, ctlFlush = 0x18;
constexpr unsigned ctlReset = 0x30, intfActive = 0xf4, fetch = 0xfc, intfFlush = 0x110;
constexpr unsigned frameCount = 0xac, mux = 0x25c, status = 0x26c;
constexpr uint32_t videoMode = 0xf0000000, flushRoute = (1u << 31) | (1u << 17);
constexpr uint32_t merge0 = 0x4f000;
constexpr unsigned xinHalt = RadxaQ8BTypeCMirror::vbifWindow + 0x200;
constexpr unsigned xinStatus = RadxaQ8BTypeCMirror::vbifWindow + 0x204;
constexpr unsigned pollMs = 50; // three 60 Hz periods

// CTL_LAYER has a hole for TOP/FLUSH/START before the last mixer.
constexpr unsigned layerOffset(unsigned n) { return n == 5 ? 0x24 : 4 * n; }
constexpr unsigned qosOffset(unsigned n) {
    // XIN memory type followed by eight RP and eight LEVEL fields.
    return n == 0 ? 0x160 : 0x550 + (n - 1) * 8;
}
}

// Reserve an idle, disjoint path only. DMA0/1 use XIN1/5 and a stage-0
// layer on LM0/1. These mixers are wired to PP0/1 and share MERGE_3D_0
// in bypass. HDMI uses VIG2 / XIN8 / CTL2 / LM2 / PP2 / INTF6.
bool RadxaQ8BTypeCMirror::available() const {
    const uint32_t irqBits = 3u << (port ? 20 : 24);
    if (read(intf) || (read(intf + status) & 1) ||
        (read(RadxaQ8BDpuIrq::intrEn) & irqBits) ||
        read(sspp + 0x70) || read(ctl + ctlReset) || (read(xinHalt) & (1u << xin)) ||
        (read(ctl + ctlFlush) & ~(1u << 29)) || // sticky DSPP summary
        read(ctl + intfActive) || read(ctl + fetch) || read(ctl + 0x134) ||
        (read(merge0 + 4) & 1)) return false;
    // A CTL also controls merge, DSC, writeback, concurrent WB and CDM.
    if (read(ctl + 0xe4) || read(ctl + 0xe8) || read(ctl + 0xec) ||
        read(ctl + 0xf0) || read(ctl + 0xf8)) return false;
    uint32_t activeInterfaces = 0;
    for (unsigned i = 0; i < 6; ++i) {
        const unsigned other = 0x16000 + 0x1000 * i;
        activeInterfaces |= read(other + intfActive);
        if ((activeInterfaces & (1u << intfId)) ||
            (read(other + fetch) & (1u << port)) || (read(other + 0xe4) & 1)) return false;
        if (other == ctl) continue;
        if ((read(other + layerOffset(port)) & ~(1u << 24)) ||
            read(other + 0x40 + 4 * port) || read(other + 0x70 + 4 * port) ||
            read(other + 0xa0 + 4 * port)) return false;
    }
    // Only inspect interfaces assigned by a CTL. In particular, the other
    // Type-C pixel clock can already be gated after its worker detached.
    for (unsigned i = 0; i < 9; ++i) {
        if (!(activeInterfaces & (1u << i))) continue;
        const unsigned output = 0x35000 + 0x1000 * i;
        const uint32_t selection = read(output + mux);
        if (selection == UINT32_MAX || (selection & 15) == port) return false;
    }
    return true;
}

bool RadxaQ8BTypeCMirror::update(unsigned offset, uint32_t mask, uint32_t value) const {
    const uint32_t word = read(offset);
    if (word == UINT32_MAX) return false;
    write(offset, (word & ~mask) | value);
    const uint32_t after = read(offset);
    return after != UINT32_MAX && (after & mask) == value;
}

bool RadxaQ8BTypeCMirror::forceClock(bool enable) {
    constexpr uint32_t bit = 1u << 8;
    if (enable) {
        const uint32_t word = read(clock);
        if (word == UINT32_MAX) return false;
        if (word & bit) return true;
        forced = true;
        return update(clock, bit, bit);
    }
    if (forced && !update(clock, bit, 0)) return false;
    forced = false;
    return true;
}

// An unplugged PHY can strand TIMING_ENGINE_EN waiting for an edge.
// Keep just this DMA client halted until the route is fully removed.
bool RadxaQ8BTypeCMirror::isolated() const {
    if (!routed) return true;
    if (!haltRequested) return false;
    const uint32_t request = read(xinHalt), ack = read(xinStatus);
    return request != UINT32_MAX && ack != UINT32_MAX && (request & ack & (1u << xin));
}

bool RadxaQ8BTypeCMirror::halt() {
    if (!forceClock(true)) return false;
    haltRequested = true;
    if (!update(xinHalt, 1u << xin, 1u << xin)) return false;
    // sdm845_vbif.xin_halt_timeout is 0x4000 microseconds.
    for (unsigned i = 0; i < 17 && !isolated(); ++i) sleepMs();
    return isolated();
}

// Only change the three bits belonging to our XIN. In particular, a
// disconnect must not replay the other connector's older QoS settings.
bool RadxaQ8BTypeCMirror::qos(bool install) {
    constexpr uint32_t priority[] = {3, 3, 4, 4, 5, 5, 6, 6};
    const unsigned shift = 4 * xin;
    const uint32_t mask = 7u << shift;
    if (install) {
        for (unsigned i = 0; i < qosFields; ++i) {
            const uint32_t word = read(vbifWindow + qosOffset(i));
            if (word == UINT32_MAX) return false;
            savedQos[i] = word & mask;
        }
        qosOwned = true;
    }
    if (!forceClock(true)) return false;
    for (unsigned i = 0; i < qosFields; ++i) {
        const unsigned reg = vbifWindow + qosOffset(i);
        const uint32_t level = i ? priority[(i - 1) % 8] : 3;
        const uint32_t field = install ? level << shift : savedQos[i];
        if (!update(reg, mask, field)) return false;
    }
    if (!install) qosOwned = false;
    return !install || forceClock(false);
}

void RadxaQ8BTypeCMirror::setupPlane(uint32_t iova) const {
    write(sspp + 0x170, 0); // single rectangle
    write(sspp, Scanout::size);
    write(sspp + 8, 0);
    write(sspp + 0xc, Scanout::size);
    write(sspp + 0x10, 0);
    write(sspp + sourceAddress, iova);
    write(sspp + 0x18, 0);
    write(sspp + 0x1c, 0);
    write(sspp + 0x20, 0);
    write(sspp + 0x24, Scanout::stride);
    write(sspp + 0x28, 0);
    write(sspp + 0x30, Scanout::bgra);
    write(sspp + 0x34, Scanout::unpack);
    write(sspp + 0x38, Scanout::pixelExtension);
    // No taps outside the mapped frame, including its last 4 KiB leaf.
    for (unsigned ext = 0x100; ext <= 0x120; ext += 0x10) {
        write(sspp + ext, 0);
        write(sspp + ext + 4, 0);
        write(sspp + ext + 8, Scanout::size);
    }
    // Linear real-time QoS. Fill = 2*50 KiB / ((1920+32)*4) = 13
    // exceeds the last sc8180x_qos_linear entry (4), hence CREQ = 0.
    write(sspp + 0x60, 0xf);
    write(sspp + 0x64, 0xfe00);
    write(sspp + 0x74, 0);
    write(sspp + 0x78, 0);
    write(sspp + 0x6c, 1);
    write(sspp + 0x134, 9); // CDP, linear 64-byte preload

    write(lm + 4, Scanout::size);
    write(lm, 1u << 1); // single mixer, alpha out for stage 0
    write(lm + 0x24, 0xff0000);
    write(lm + 0x20, 1u << 8); // opaque foreground over border
    write(0x6a0e0 + port * 0x1000, 0); // PP dither off for RGB888
}

bool RadxaQ8BTypeCMirror::setupTiming() const {
    // CTA VIC 16, positive sync. Wide DP folds both front porches into
    // the back porches and carries two pixels per interface clock.
    constexpr unsigned line = (Scanout::width + 88 + 44 + 148) / 2;
    constexpr unsigned lines = Scanout::height + 4 + 5 + 36;
    constexpr unsigned startX = line - Scanout::width / 2;
    constexpr unsigned h = ((line - 1) << 16) | startX;
    constexpr unsigned start = (lines - Scanout::height) * line + startX;
    constexpr unsigned period = line * lines;
    static_assert(period * 60 == 74250000);
    struct Field { unsigned offset, value; };
    constexpr Field timing[] = {
        {0x08, (line << 16) | (44 / 2)}, {0x0c, period}, {0x14, 5 * line},
        {0x1c, start}, {0x24, period - 1}, // display window
        {0x2c, start}, {0x34, start + Scanout::height * line - 1}, // active window
        {0x3c, h}, {0x40, h}, {0x44, 0}, {0x48, 0xff}, {0x4c, 0}, {0x50, 0},
        {0x60, 0x11}, {0x64, h}, {0x68, 0}, // DATA_HCTL_EN and DATABUS_WIDEN
        {0x90, 0x213f} // RGB888
    };
    for (const auto &field : timing) write(intf + field.offset, field.value);
    // The inherited INTF6 also counts while COUNT_EN reads as zero.
    // Establish operation from the changing physical counter itself.
    write(intf + 0xa8, 3);
    // 45 blank lines exceed the catalog's 24-line prefetch requirement.
    // INTF4 reports fixed CONFIG bits even when ACTIVE_H/V were written.
    // The full frame occupies the display window. Bind the ping-pong block
    // independently and confirm the actual scan after the first FLUSH.
    write(intf + 4, (read(intf + 4) & ~(7u << 29)) | (3u << 29));
    const uint32_t selection = read(intf + mux);
    if (selection == UINT32_MAX) return false;
    write(intf + mux, (selection & ~15u) | port);
    return true;
}

bool RadxaQ8BTypeCMirror::route() const {
    return read(ctl + ctlTop) == videoMode && read(ctl + intfActive) == (1u << intfId) &&
           read(ctl + fetch) == (1u << port) && read(ctl + 4 * port) == layer &&
           !read(ctl + 0x40 + 4 * port) && !read(ctl + 0x70 + 4 * port) &&
           !read(ctl + 0xa0 + 4 * port) &&
           (read(intf + mux) & 15) == port && read(lm + 4) == Scanout::size &&
           read(sspp) == Scanout::size && read(sspp + 0xc) == Scanout::size &&
           !read(sspp + 8) && !read(sspp + 0x10) && !read(sspp + 0x70) &&
           read(sspp + 0x24) == Scanout::stride && read(sspp + 0x30) == Scanout::bgra &&
           read(sspp + 0x34) == Scanout::unpack && read(sspp + 0x38) == Scanout::pixelExtension &&
           !read(sspp + 0x170) && read(sspp + sourceAddress) == target &&
           read(intf + 8) == 0x044c0016 && read(intf + 0xc) == 0x12e1fc &&
           (read(intf + 0x60) & 0x11) == 0x11;
}

bool RadxaQ8BTypeCMirror::live() const {
    const uint32_t running = read(intf + status);
    return running != UINT32_MAX && (running & 1) && read(intf) == 1;
}

bool RadxaQ8BTypeCMirror::latched() {
    const uint32_t before = read(intf + frameCount);
    const uint32_t delta = before - armed;
    if (!delta || delta >= 0x80000000u || !live()) return false;
    if ((read(ctl + ctlFlush) & pendingMask) || read(sspp + sourceAddress) != target) {
        // A late clear during the same physical frame cannot retire a lease.
        armed = before;
        return false;
    }
    if (before != read(intf + frameCount) || !live()) return false;
    pendingMask = 0;
    return true;
}

bool RadxaQ8BTypeCMirror::waitLatch() {
    for (unsigned i = 0; i < pollMs; ++i) {
        if (latched()) return true;
        sleepMs();
    }
    return latched();
}

bool RadxaQ8BTypeCMirror::enable(uint32_t iova) {
    if (state == Running)
        return iova == target && live() && route() && (!pendingMask || waitLatch());
    if (owned() || !open() || !available()) return false;
    state = Stopping;
    if (!qos(true)) {
        disable();
        return false;
    }
    target = iova;
    routed = true;
    if (!setupTiming()) {
        disable();
        return false;
    }
    setupPlane(iova);
    for (unsigned i = 0; i < 6; ++i) {
        write(ctl + layerOffset(i), i == port ? layer : 0);
        write(ctl + 0x40 + 4 * i, 0);
        write(ctl + 0x70 + 4 * i, 0);
        write(ctl + 0xa0 + 4 * i, 0);
    }
    write(ctl + ctlTop, videoMode);
    write(ctl + fetch, 1u << port);
    write(ctl + intfActive, 1u << intfId);
    // Some CTL and INTF registers expose the latched bank until the
    // first FLUSH. Check the source before enabling, the route after.
    if (read(sspp + sourceAddress) == target) {
        pendingMask = flushRoute | (1u << (6 + port)) | dmaFlush;
        write(ctl + intfFlush, 1u << intfId);
        write(ctl + ctlFlush, pendingMask);
        write(intf, 1); // video mode starts on timing enable, after flush
        armed = read(intf + frameCount);
        if (waitLatch() && route()) {
            state = Running;
            return true;
        }
    }
    disable();
    return false;
}

bool RadxaQ8BTypeCMirror::prepare(uint32_t current) {
    if (!owned()) return true;
    if (state == Stopping && isolated()) return true;
    if (state == Running && target == current && !pendingMask && live() && route() &&
        !(read(ctl + ctlFlush) & dmaFlush)) return true;
    return disable() || isolated();
}

void RadxaQ8BTypeCMirror::arm(uint32_t iova) {
    if (state != Running) return;
    target = iova;
    pendingMask = dmaFlush;
    write(sspp + sourceAddress, target);
    write(ctl + ctlFlush, dmaFlush);
    armed = read(intf + frameCount);
}

bool RadxaQ8BTypeCMirror::retire(uint32_t iova) {
    if (!owned()) return true;
    if (state == Stopping && isolated()) return true;
    if (state == Running && target == iova && (!pendingMask || waitLatch()) &&
        live() && route()) return true;
    return disable() || isolated();
}

bool RadxaQ8BTypeCMirror::stopTiming() const {
    write(intf, 0);
    for (unsigned i = 0; i < pollMs; ++i) {
        if (!read(intf) && !(read(intf + status) & 1)) return true;
        sleepMs();
    }
    return !read(intf) && !(read(intf + status) & 1);
}

bool RadxaQ8BTypeCMirror::detach() const {
    // Reset only our CTL after timing has stopped, even on a lost flush.
    // Clear the route and commit the unbind with a software kickoff.
    if ((read(ctl + intfActive) & ~(1u << intfId)) ||
        (read(ctl + fetch) & ~(1u << port))) return false;
    write(ctl + ctlReset, 1);
    for (unsigned i = 0; i < 200 && (read(ctl + ctlReset) & 1); ++i) delay10us();
    if (read(ctl + ctlReset) & 1) return false;
    write(ctl + 4 * port, 0);
    write(ctl + fetch, 0);
    write(ctl + intfActive, 0);
    const uint32_t selection = read(intf + mux);
    if (selection == UINT32_MAX) return false;
    write(intf + mux, selection | 15u);
    write(sspp + sourceAddress, 0);
    write(ctl + intfFlush, 1u << intfId);
    const uint32_t mask = flushRoute | (1u << (6 + port));
    write(ctl + ctlFlush, mask);
    write(ctl + 0x1c, 1);
    for (unsigned i = 0; i < 200 && (read(ctl + ctlFlush) & mask); ++i) delay10us();
    return !(read(ctl + ctlFlush) & (mask | dmaFlush)) && !read(ctl + intfActive) &&
           !read(ctl + fetch) && !read(ctl + 4 * port) && !read(intf) &&
           !(read(intf + status) & 1) && (read(intf + mux) & 15) == 15;
}

bool RadxaQ8BTypeCMirror::disable() {
    if (!owned()) return true;
    state = Stopping;
    if (routed) {
        const bool stopped = stopTiming();
        if (!halt() || !stopped || !detach()) return false;
    }
    routed = false;
    if (qosOwned && !qos(false)) return false;
    if (haltRequested && !update(xinHalt, 1u << xin, 0)) return false;
    haltRequested = false;
    if (!forceClock(false)) return false;
    pendingMask = target = 0;
    state = Off;
    return true;
}
