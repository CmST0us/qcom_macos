// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "NativeAdrenoRing.h"

// Caller holds GPU_SET throughout start() and supplies the first five
// NativeAdrenoGpuContextBuffers views in SQE, RB0, memptrs, pwrup, scratch order.
// Supply the full hash-checked a660_sqe.fw. loadZap authenticates the
// board-selected image through PAS 13. The ring sends the mode change.
// Keep this object and the WC views alive while the CP can access the ring.
struct RadxaQ8BAdrenoCp {
    NativeAdrenoRing ring;
    NativeAdrenoRingClock clock{};
    volatile uint32_t *gpu = nullptr;
    volatile uint32_t *gmu = nullptr;
    void *cpu[5]{};
    const uint8_t *sqe = nullptr;
    size_t sqeBytes = 0;
    bool (*loadZap)() = nullptr;
    void (*point)(unsigned) = nullptr;
    uint32_t stage = 0, fence = 0, seen = 0, scratch = 0;
    uint32_t rptr = 0, wptr = 0, status = 0, fault = 0;
    uint32_t irq = 0, cpIrq = 0, protect = 0, status3 = 0, ahb = 0;
    IOReturn error = kIOReturnSuccess;

    // One cold start per instance. On error the owner keeps the buffers
    // reserved until it independently establishes hardware quiescence.
    bool start();
};
