// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// One TC9563 port, serialized by the controller's poller. The caller owns
// the BAR mapping, clocks, PCS, PHY, TAMAP and PCI bus-master enable.
class RadxaQ8BLanMac {
public:
    static constexpr unsigned kDmaBytes = 512 * 1024;
    static constexpr unsigned kMaxFrame = 1514;

    enum Error : unsigned {
        NoError, BadArguments, BadMapping, WrongCore, Inaccessible,
        ResetTimeout, ReadbackFailed, DmaFault, StopTimeout, TxTimeout
    };

    struct Stats {
        uint64_t txPackets, txBytes;  // Accepted by transmit(), before padding and FCS.
        uint64_t txCompleted, txAborted, txBusy, txErrors;
        unsigned txStalled;          // Outstanding descriptors when the transmit watchdog fired.
        uint64_t rxPackets, rxBytes, rxDropped, rxErrors; // rxErrors is a subset of rxDropped.
        // Polls observing DMA_CH0_Status.RBU (bit 7). The W1C latch can
        // coalesce events and assert with RX descriptors still cached.
        // This measures refill pressure. Packet loss and stall duration
        // require separate evidence.
        uint64_t rxUnavailable;
        uint32_t dmaStatus;          // Last nonzero poll status, or status at stop timeout.
    };

    RadxaQ8BLanMac() = default;
    RadxaQ8BLanMac(const RadxaQ8BLanMac &) = delete;
    RadxaQ8BLanMac &operator=(const RadxaQ8BLanMac &) = delete;

    // Supply the port's MAC window and an exclusive, coherent, contiguous
    // 16 KiB-aligned allocation. Pass the CPU PA. Keep RX clock running
    // during reset. Enable bus mastering only after start() succeeds.
    bool start(uintptr_t macBase, uintptr_t dmaVA, uint64_t dmaPA, const uint8_t address[6]);
    // 0 gates both channels. The first nonzero speed starts DMA.
    bool setLink(unsigned mbps);
    bool transmit(const uint8_t *frame, unsigned length);
    unsigned receive(uint8_t *out, unsigned capacity);
    // Call before removing clocks or disabling bus mastering. On failure
    // retain the mappings and allocation, and retry stop() before reuse.
    bool stop();

    // Hardware failures latch until the next start(). Empty RX, a full
    // TX ring and bad packet arguments are recoverable.
    bool failed() const { return error_ != NoError; }
    Error error() const { return error_; }
    // MAC register offset, or allocation offset for BadMapping.
    unsigned errorOffset() const { return errorOffset_; }
    unsigned speed() const { return mbps_; }
    const Stats &stats() const { return stats_; }

private:
    friend struct RadxaQ8BLanPoll;
    // CPU-only staging in the spare space at the end of the allocation.
    // The worker delivers the entire batch before starting another one.
    struct RxBatch {
        static constexpr unsigned kLimit = 16;
        unsigned scanned, count;
        struct Frame {
            unsigned length;
            uint8_t data[kMaxFrame];
        } frames[kLimit];
    };
    struct Dma;
    bool fail(Error error, unsigned offset = 0);
    bool check(unsigned offset, uint32_t value, uint32_t mask = UINT32_MAX);
    bool put(unsigned offset, uint32_t value, uint32_t mask = UINT32_MAX);
    bool waitFor(unsigned offset, uint32_t mask, uint32_t expected, unsigned attempts, Error timeout);
    bool reset();
    bool configure();
    bool setupRings(bool program);
    bool gate(unsigned offset, uint32_t stopped = 0);
    bool disable();
    bool service();
    void reap();
    void armRx(unsigned index);
    bool consumeRx(uint8_t *out, unsigned capacity, unsigned &length);
    void notifyRx();
    const RxBatch *receiveBatch();

    uintptr_t mac_ = 0;
    Dma *dma_ = nullptr;
    uint64_t bus_ = 0;
    uint32_t addressHigh_ = 0, addressLow_ = 0;
    unsigned txHead_ = 0, txTail_ = 0, rxHead_ = 0;
    uint64_t txDeadline_ = 0;
    unsigned mbps_ = 0;
    uint32_t pendingStop_ = 0;
    bool needsReset_ = false;
    Error error_ = NoError;
    unsigned errorOffset_ = 0;
    Stats stats_ = {};
};
