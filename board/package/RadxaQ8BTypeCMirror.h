// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One SST scanout per port. Serialize both ports with the display lock
// or the sole connector worker on a fixed firmware framebuffer.
// Only the DPU owner supplies addresses, after verifying the producer and
// the display IOVA. The mirror never maps memory or acquires a GPU lease.
class RadxaQ8BTypeCMirror {
public:
    static constexpr unsigned count = 2;
    constexpr explicit RadxaQ8BTypeCMirror(unsigned index)
        : port(index), intfId(index ? 4 : 0), sspp(0x25000 + index * 0x2000),
          ctl(0x16000 + index * 0x1000), lm(0x45000 + index * 0x1000),
          intf(0x35000 + intfId * 0x1000), xin(1 + 4 * index),
          clock(0x12ac + 8 * index), dmaFlush(1u << (11 + index)),
          layer((1u << 24) | (2u << (18 + index * 3))) {}

    bool owned() const { return state != Off; }
    bool running() const { return state == Running; }
    bool enable(uint32_t iova);
    bool disable();

    // Preflight may stop a failed output. Arm only writes this port's
    // address and trigger and snapshots its independent frame counter.
    bool prepare(uint32_t current);
    void arm(uint32_t iova);
    bool retire(uint32_t iova);

    // MDSS0-relative offsets, ordered 32-bit accesses. The board owner
    // provides these and keeps the MMIO mappings for the driver lifetime.
    static constexpr unsigned ppWindow = 0x68000, vbifWindow = 0xb0000;
private:
    static bool open();
    static uint32_t read(unsigned offset);
    static void write(unsigned offset, uint32_t value);
    static void sleepMs();
    static void delay10us();

    const unsigned port, intfId, sspp, ctl, lm, intf, xin, clock;
    const uint32_t dmaFlush, layer;
    enum State { Off, Running, Stopping } state = Off;
    uint32_t target = 0, armed = 0, pendingMask = 0;
    static constexpr unsigned qosFields = 17;
    uint32_t savedQos[qosFields] = {};
    bool qosOwned = false, routed = false, forced = false, haltRequested = false;
    bool available() const;
    bool route() const;
    bool live() const;
    bool update(unsigned offset, uint32_t mask, uint32_t value) const;
    bool forceClock(bool enable);
    bool halt();
    bool isolated() const;
    bool qos(bool install);
    void setupPlane(uint32_t iova) const;
    bool setupTiming() const;
    bool latched();
    bool waitLatch();
    bool stopTiming() const;
    bool detach() const;
};
