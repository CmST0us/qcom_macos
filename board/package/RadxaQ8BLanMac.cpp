// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B TC9563, one polling queue per XGMAC. Register and descriptor layout
// from Radxa Linux d054b30afa13c93b0488f3eed1b8a8927c7f4fc1, stmmac/
// dwxgmac2.h, dwxgmac2_{core,dma,descs}.c and hwif.{c,h}. TC9563 AXI
// window, FIFO and burst parameters follow dwmac-tc956x.c. See Altera
// Agilex 5 HPS TRM 814346, sections 5.1.6.3 and 5.1.7.8 for XGMAC
// writeback flags and channel stop sequencing, and Linux amd/xgbe/
// xgbe-common.h for the RPS status bit.
#include "RadxaQ8BLanMac.h"
#include <stddef.h>
#ifndef RADXA_Q8B_LAN_MAC_TEST
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#endif

namespace {
#ifndef RADXA_Q8B_LAN_MAC_TEST
uint32_t lanRead(uintptr_t reg) {
    uint32_t value = *reinterpret_cast<volatile uint32_t *>(reg);
    asm volatile("dsb sy" ::: "memory");
    return value;
}

void lanWrite(uintptr_t reg, uint32_t value) {
    *reinterpret_cast<volatile uint32_t *>(reg) = value;
    asm volatile("dsb sy" ::: "memory");
}

// PCIe3a is dma-coherent in sc8280xp.dtsi. Order payload, descriptor,
// ownership and doorbell across the outer-shareable domain.
void lanFence() {
    asm volatile("dmb osh" ::: "memory");
}

uint64_t lanUptimeNs() {
    uint64_t ns;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}
#endif

constexpr uint64_t kAxiWindow = 0x1000000000ull;
constexpr uint64_t kTxTimeoutNs = 5000000000ULL; // stmmac TX_TIMEO
constexpr unsigned kPage = 16384, kCount = 128;
constexpr unsigned kTxBytes = 1536, kRxBytes = 2048;
constexpr unsigned kMinFrame = 14, kFcs = 4;
constexpr uint32_t kOwn = 1u << 31, kContext = 1u << 30;
constexpr uint32_t kFirst = 1u << 29, kLast = 1u << 28;
constexpr uint32_t kTxError = 1u << 27, kRxError = 1u << 15;
constexpr uint32_t kRxLengthMask = 0x3fff;

constexpr unsigned kMacTx = 0x0000, kMacRx = 0x0004, kVersion = 0x0110;
constexpr unsigned kDmaMode = 0x3000, kSysBus = 0x3004, kDmaTx = 0x3104, kDmaRx = 0x3108;
constexpr unsigned kTxHigh = 0x3110, kTxLow = 0x3114, kRxHigh = 0x3118, kRxLow = 0x311c;
constexpr unsigned kTxDoorbell = 0x3124, kRxDoorbell = 0x312c;
constexpr unsigned kTxRingLen = 0x3130, kRxRingLen = 0x3134, kStatus = 0x3160;
constexpr uint32_t kEnhancedAddress = 1u << 11;
constexpr uint32_t kRxRingMode = (3u << 24) | (kCount - 1);
constexpr uint32_t kEnable = 1, kReset = 1, kJabberDisable = 1u << 16;
constexpr uint32_t kSpeedMask = 7u << 29;
constexpr uint32_t kTxControl = 32u << 16;
constexpr uint32_t kRxControl = (32u << 16) | (kRxBytes << 1);
// Leave ACS and CST clear. RDES3.PL includes the four-byte FCS.
constexpr uint32_t kRxConfig = ((RadxaQ8BLanMac::kMaxFrame + kFcs) << 16) | (1u << 6);
constexpr uint32_t kBusError = 1u << 12, kRxStopped = 1u << 8, kTxStopped = 1u << 1;
// XGMAC_RBU, distinct from RI (bit 6) and RPS (bit 8). TRM 814346
// 5.1.6.2.4: fetch reached the published tail (even with cached work)
// or saw OWN clear twice on the same descriptor. Refill and advance
// the tail to resume. Clearing the status latch alone cannot do that.
constexpr uint32_t kRxUnavailable = 1u << 7;

struct Setting {
    unsigned offset;
    uint32_t value;
    uint32_t mask = UINT32_MAX;
};

struct Descriptor {
    volatile uint32_t low, high, buffer, control;

    void publish(uint64_t address, unsigned bytes, uint32_t flags) {
        low = uint32_t(address);
        high = uint32_t(address >> 32);
        buffer = bytes;
        lanFence();
        control = kOwn | flags;
    }
};
static_assert(sizeof(Descriptor) == 16);
static_assert(kTxBytes >= RadxaQ8BLanMac::kMaxFrame && kRxBytes >= RadxaQ8BLanMac::kMaxFrame + kFcs);
} // namespace

// Both rings and their exclusive tails fit in the first aligned page.
// Their high address bits stay constant even if the data crosses 4 GiB.
struct RadxaQ8BLanMac::Dma {
    Descriptor tx[kCount], rx[kCount];
    alignas(kPage) uint8_t txData[kCount][kTxBytes];
    uint8_t rxData[kCount][kRxBytes];
    RxBatch batch;
};

bool RadxaQ8BLanMac::fail(Error error, unsigned offset) {
    error_ = error;
    errorOffset_ = offset;
    return false;
}

bool RadxaQ8BLanMac::check(unsigned offset, uint32_t value, uint32_t mask) {
    const uint32_t got = lanRead(mac_ + offset);
    if (got == UINT32_MAX) return fail(Inaccessible, offset);
    if ((got ^ value) & mask) return fail(ReadbackFailed, offset);
    return true;
}

bool RadxaQ8BLanMac::put(unsigned offset, uint32_t value, uint32_t mask) {
    lanWrite(mac_ + offset, value);
    return check(offset, value, mask);
}

bool RadxaQ8BLanMac::waitFor(unsigned offset, uint32_t mask, uint32_t expected,
                        unsigned attempts, Error timeout) {
    uint32_t value = 0;
    for (unsigned i = 0; i < attempts; ++i) {
        value = lanRead(mac_ + offset);
        if (value == UINT32_MAX) return fail(Inaccessible, offset);
        if ((value & mask) == expected) return true;
        IODelay(10);
    }
    if (offset == kStatus) stats_.dmaStatus = value;
    return fail(timeout, offset);
}

bool RadxaQ8BLanMac::reset() {
    const uint32_t version = lanRead(mac_ + kVersion);
    if (version == UINT32_MAX) return fail(Inaccessible, kVersion);
    if ((version & 0xff00) != 0x7600 || (version & 0xff) < 0x21)
        return fail(WrongCore, kVersion);

    // SWR covers MAC, MTL and DMA. Its completion requires a live RX clock.
    // A stop retry may find the previous reset still in progress.
    const uint32_t mode = lanRead(mac_ + kDmaMode);
    if (mode == UINT32_MAX) return fail(Inaccessible, kDmaMode);
    if (!(mode & kReset)) lanWrite(mac_ + kDmaMode, mode | kReset);
    if (!waitFor(kDmaMode, kReset, 0, 10000, ResetTimeout)) return false;

    // A lost SWR write can also read as zero. Check the previously
    // nonzero translated ring bases before handing memory back.
    if (lanRead(mac_ + kVersion) != version) return fail(Inaccessible, kVersion);
    constexpr unsigned regs[] = {kTxHigh, kRxHigh, kDmaTx, kDmaRx, kMacTx, kMacRx};
    for (unsigned reg : regs) {
        const uint32_t mask = reg == kTxHigh || reg == kRxHigh ? UINT32_MAX : kEnable;
        if (!check(reg, 0, mask)) return false;
    }
    reap();
    stats_.txAborted += (txTail_ + kCount - txHead_) % kCount;
    txHead_ = txTail_ = rxHead_ = 0;
    txDeadline_ = 0;
    needsReset_ = false;
    return true;
}

void RadxaQ8BLanMac::armRx(unsigned index) {
    // Writeback replaces both address words. Always reconstruct them from
    // the trusted slot number, including when recycling a bad descriptor.
    dma_->rx[index].publish(bus_ + offsetof(Dma, rxData) + index * kRxBytes, 0, 0);
}

bool RadxaQ8BLanMac::configure() {
    // One 8 KiB store-and-forward FIFO per direction. The 4 KiB RX
    // headroom and 512-byte hysteresis use (free bytes / 512) - 2.
    constexpr uint32_t fifo = (8192 / 256 - 1) << 16;
    constexpr uint32_t axi = (31u << 24) | (31u << 16) | (1u << 15) | kEnhancedAddress | 0xff;
    static constexpr Setting settings[] = {
        {0x00b4, 0, 0xffff},                    // MAC interrupts
        {0x1170, 0, 0x10003},                   // MTL queue 0 interrupts
        {0x3138, 0, 0xffff},                    // DMA channel 0 interrupts
        {kSysBus, axi, kEnhancedAddress},       // Enhanced addressing, all burst lengths
        {0x3100, 1u << 16, 0x01010000},         // PBL x8, no header split
        {kDmaTx, kTxControl, 0x103f1001},       // Normal descriptors, no TSO
        {kDmaRx, kRxControl, 0x003f7fff},
        {kMacRx, kRxConfig, 0x3fff0047},
        {0x0008, 0x410, 0x80000411},            // Perfect unicast and all multicast
        {0x00a0, 2, 0xffff},                    // DCB queue 0 only
        {0x00a4, 1u << 15, 0x8f0f},             // Broadcast, multicast and untagged to 0
        {0x1030, 0, 0xff},                      // RX queue 0 to DMA 0
        {0x1118, 12, 0xff},                     // TC0 quantum
        {0x1100, fifo | 0xa, 0x03ff070e},       // TX queue 0, TC0, DCB, TSF
        {0x1150, (7u << 17) | (6u << 1), 0xfffefffe},
        {0x1140, fifo | 0xa0, 0x03ff00a0},      // RX queue 0, EHFC, RSF
    };
    for (const auto &setting : settings) {
        if (!put(setting.offset, setting.value, setting.mask)) return false;
    }
    // eDMA prefetch fields vary with channel count. Leave descriptor
    // posted writes off and limit RX outstanding writes (3.01a errata).
    lanWrite(mac_ + 0x3040, 0x3fffffff);
    lanWrite(mac_ + 0x3044, 0x3fffffff);
    if (!put(0x300, addressHigh_, 0xffff) || !put(0x304, addressLow_)) return false;

    for (unsigned i = 0; i < kCount; ++i) {
        dma_->tx[i] = {};
        armRx(i);
    }
    lanFence();
    return setupRings(true);
}

bool RadxaQ8BLanMac::setupRings(bool program) {
    if (!check(kSysBus, kEnhancedAddress, kEnhancedAddress)) return false;
    const uint64_t tx = bus_ + offsetof(Dma, tx), rx = bus_ + offsetof(Dma, rx);
    const Setting rings[] = {
        {kTxRingLen, kCount - 1, 0xffff}, {kRxRingLen, kRxRingMode, 0x0300ffff},
        {kTxHigh, uint32_t(tx >> 32)}, {kTxLow, uint32_t(tx)},
        {kRxHigh, uint32_t(rx >> 32)}, {kRxLow, uint32_t(rx)},
        {kTxDoorbell, uint32_t(tx)}, {kRxDoorbell, uint32_t(rx + sizeof(dma_->rx))},
    };
    for (const auto &reg : rings) {
        if (program) lanWrite(mac_ + reg.offset, reg.value);
        if (!check(reg.offset, reg.value, reg.mask)) return false;
    }
    return true;
}

bool RadxaQ8BLanMac::start(uintptr_t macBase, uintptr_t dmaVA, uint64_t dmaPA,
                      const uint8_t address[6]) {
    static_assert(sizeof(Dma) <= kDmaBytes);
    static_assert(offsetof(Dma, rx) + sizeof(Dma::rx) < kPage);
    static_assert(RxBatch::kLimit < kCount);
    if (mac_) return false;
    error_ = NoError;
    errorOffset_ = 0;
    stats_ = {};
    if (!macBase || (macBase & 3) || macBase > UINTPTR_MAX - (kStatus + 3) ||
        PAGE_SIZE != kPage || !dmaVA || !dmaPA || ((dmaVA | dmaPA) & (kPage - 1)) ||
        dmaVA > UINTPTR_MAX - (kDmaBytes - 1) || dmaPA > (1ull << 36) - kDmaBytes ||
        !address || (address[0] & 1))
        return fail(BadArguments);
    addressHigh_ = (uint32_t(address[5]) << 8) | address[4];
    addressLow_ = (uint32_t(address[3]) << 24) | (uint32_t(address[2]) << 16) |
                  (uint32_t(address[1]) << 8) | address[0];
    if (!(addressHigh_ | addressLow_)) return fail(BadArguments);
    addressHigh_ |= 1u << 31;
    for (unsigned offset = 0; offset < kDmaBytes; offset += kPage) {
        if (ml_vtophys(dmaVA + offset) != dmaPA + offset) return fail(BadMapping, offset);
    }
    mac_ = macBase;
    dma_ = reinterpret_cast<Dma *>(dmaVA);
    bus_ = kAxiWindow + dmaPA;
    if (reset() && configure()) return true;
    // No start bit was issued and PCI bus mastering is still disabled.
    mac_ = 0;
    dma_ = nullptr;
    return false;
}

bool RadxaQ8BLanMac::gate(unsigned offset, uint32_t stopped) {
    const uint32_t value = lanRead(mac_ + offset);
    if (value == UINT32_MAX) return fail(Inaccessible, offset);
    if (!(value & kEnable)) return true;
    pendingStop_ |= stopped;
    return put(offset, value & ~kEnable, kEnable);
}

bool RadxaQ8BLanMac::disable() {
    mbps_ = 0;
    // Stop ingress first. Keep the transmitter running while DMA finishes
    // its current packet. A cleared ST/SR alone does not prove DMA idle.
    bool ok = gate(kMacRx);
    ok &= gate(kDmaTx, kTxStopped);
    ok &= gate(kDmaRx, kRxStopped);
    if (!ok) return false;
    if (pendingStop_) {
        // Retain missing acknowledgements across retries, even though
        // the channel start bits may already read zero on the next call.
        if (!waitFor(kStatus, pendingStop_, pendingStop_, 1000, StopTimeout)) return false;
        lanWrite(mac_ + kStatus, pendingStop_);
        pendingStop_ = 0;
    }
    if (!gate(kMacTx)) return false;
    needsReset_ = true;
    return true;
}

bool RadxaQ8BLanMac::setLink(unsigned mbps) {
    if (!mac_ || failed()) return false;
    if (mbps == mbps_) return !mbps || service();
    // SGMII/2500BASE-X select the GMII encoding of SS, including 2.5G.
    unsigned select;
    switch (mbps) {
        case 0: return disable();
        case 10: select = 7; break;
        case 100: select = 4; break;
        case 1000: select = 3; break;
        case 2500: select = 2; break;
        default: return false;
    }
    // Defer reset until the new link supplies a clock. Flush old packets
    // and cached descriptors before rebuilding either ring.
    if (mbps_ && !disable()) return false;
    if (needsReset_) {
        if (!reset() || !configure()) return false;
    } else {
        // First link can follow peer setup and a long negotiation. Refuse
        // to arm a port whose DMA mapping was lost since start().
        if (!setupRings(false)) return false;
    }
    const uint32_t tx = (select << 29) | kJabberDisable;
    if (!put(kMacTx, tx, kSpeedMask | kEnable)) return false;
    if (!put(kDmaRx, kRxControl | kEnable, kEnable) ||
        !put(kDmaTx, kTxControl | kEnable, kEnable) ||
        !put(kMacTx, tx | kEnable, kSpeedMask | kEnable) ||
        !put(kMacRx, kRxConfig | kEnable, kEnable)) {
        disable();
        return false;
    }
    mbps_ = mbps;
    return service();
}

void RadxaQ8BLanMac::reap() {
    const unsigned pending = (txTail_ + kCount - txHead_) % kCount;
    for (unsigned i = 0; i < pending; ++i) {
        const uint32_t flags = dma_->tx[txHead_].control;
        if (flags & kOwn) break;
        lanFence();
        if ((flags & (kFirst | kLast | kContext | kTxError)) == (kFirst | kLast)) ++stats_.txCompleted;
        else ++stats_.txErrors;
        txHead_ = (txHead_ + 1) % kCount;
    }
}

bool RadxaQ8BLanMac::service() {
    const uint32_t status = lanRead(mac_ + kStatus);
    if (status == UINT32_MAX) {
        mbps_ = 0;
        return fail(Inaccessible, kStatus);
    }
    if (status) {
        stats_.dmaStatus = status;
        if (status & kRxUnavailable) ++stats_.rxUnavailable;
        if (status & (kBusError | kTxStopped | kRxStopped)) {
            if (!disable()) return false;
            return fail(DmaFault, kStatus);
        }
        // W1C only observed summary, buffer-unavailable and completion bits.
        lanWrite(mac_ + kStatus, status & 0xc0c5);
    }
    // A silent DMA stall can leave OWN set indefinitely without a bus
    // error. Only actual descriptor retirement renews a busy queue.
    const unsigned previous = txHead_;
    reap();
    if (txHead_ == txTail_) return true;
    const uint64_t now = lanUptimeNs();
    if (previous != txHead_) txDeadline_ = now + kTxTimeoutNs;
    if (now < txDeadline_) return true;
    stats_.txStalled = (txTail_ + kCount - txHead_) % kCount;
    stats_.dmaStatus = status;
    return fail(TxTimeout, kTxDoorbell);
}

bool RadxaQ8BLanMac::transmit(const uint8_t *frame, unsigned length) {
    if (!mbps_ || failed()) return false;
    if (!frame || length < kMinFrame || length > kMaxFrame) {
        ++stats_.txErrors;
        return false;
    }
    if (!service()) return false;
    const unsigned next = (txTail_ + 1) % kCount;
    // The tail points to the first unavailable descriptor. Keep a gap so
    // a wrapped full ring can never look empty to the DMA engine.
    Descriptor &desc = dma_->tx[txTail_];
    if (next == txHead_ || (desc.control & kOwn)) {
        ++stats_.txBusy;
        return false;
    }
    memcpy(dma_->txData[txTail_], frame, length);
    if (txHead_ == txTail_) txDeadline_ = lanUptimeNs() + kTxTimeoutNs;
    // CPC=0 requests hardware padding and CRC insertion.
    desc.publish(bus_ + offsetof(Dma, txData) + txTail_ * kTxBytes,
                 length, kFirst | kLast | length);
    lanFence();
    txTail_ = next;
    lanWrite(mac_ + kTxDoorbell, uint32_t(bus_ + offsetof(Dma, tx) + next * sizeof(Descriptor)));
    ++stats_.txPackets;
    stats_.txBytes += length;
    return true;
}

// True consumes one descriptor, including malformed or oversized frames.
bool RadxaQ8BLanMac::consumeRx(uint8_t *out, unsigned capacity, unsigned &length) {
    const uint32_t flags = dma_->rx[rxHead_].control;
    if (flags & kOwn) return false;
    lanFence();
    const unsigned bytes = flags & kRxLengthMask;
    length = 0;
    if ((flags & (kContext | kFirst | kLast | kRxError)) != (kFirst | kLast) ||
        bytes < kMinFrame + kFcs || bytes > kMaxFrame + kFcs) {
        ++stats_.rxErrors;
        ++stats_.rxDropped;
    } else if (bytes - kFcs > capacity) {
        ++stats_.rxDropped;
    } else {
        length = bytes - kFcs;
        memcpy(out, dma_->rxData[rxHead_], length);
        ++stats_.rxPackets;
        stats_.rxBytes += length;
    }
    armRx(rxHead_);
    rxHead_ = (rxHead_ + 1) % kCount;
    return true;
}

void RadxaQ8BLanMac::notifyRx() {
    lanFence();
    lanWrite(mac_ + kRxDoorbell, uint32_t(bus_ + offsetof(Dma, rx) + rxHead_ * sizeof(Descriptor)));
}

unsigned RadxaQ8BLanMac::receive(uint8_t *out, unsigned capacity) {
    if (!mbps_ || failed() || !out || !capacity || !service()) return 0;
    for (unsigned scanned = 0; scanned < kCount; ++scanned) {
        unsigned length;
        if (!consumeRx(out, capacity, length)) break;
        notifyRx();
        if (length) return length;
    }
    return 0;
}

const RadxaQ8BLanMac::RxBatch *RadxaQ8BLanMac::receiveBatch() {
    // Sample and acknowledge the real W1C status before each batch, even
    // on empty polls, so TX retirement and the watchdog keep running.
    if (!mbps_ || failed() || !service()) return nullptr;
    auto &batch = dma_->batch;
    batch.count = batch.scanned = 0;
    while (batch.scanned < RxBatch::kLimit) {
        auto &frame = batch.frames[batch.count];
        if (!consumeRx(frame.data, sizeof frame.data, frame.length)) break;
        ++batch.scanned;
        if (frame.length) ++batch.count;
    }
    // Publish even a short or all-error batch. No callback can hold up a
    // reclaimed slot, and no later DMA write can change a staged payload.
    if (batch.scanned) notifyRx();
    return &batch;
}

bool RadxaQ8BLanMac::stop() {
    if (!mac_) return true;
    if (!needsReset_ && !disable()) return false;
    if (!reset()) return false;
    mac_ = 0;
    dma_ = nullptr;
    bus_ = 0;
    addressHigh_ = addressLow_ = 0;
    return true;
}
