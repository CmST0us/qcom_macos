// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B serial0, QUP2 SE1. Inherit the firmware's clocks, pins and UART format.
#include "RadxaQ8BUart.h"

#ifndef RADXA_Q8B_UART_TEST
#include <libkern/libkern.h>
extern "C" uintptr_t ml_io_map(uintptr_t, size_t);
#endif

namespace {
// GENI SE and UART offsets from Linux geni-se.h, qcom_geni_serial.c and
// U-Boot serial_msm_geni.c. Only the two sequencers and their FIFOs are used.
enum Register : unsigned {
    Status = 0x040, MClock = 0x048, SClock = 0x04c, IfDisable = 0x064, Firmware = 0x068,
    DmaMode = 0x258, TxPack0 = 0x260, TxPack1 = 0x264, TxLength = 0x270,
    RxPack0 = 0x284, RxPack1 = 0x288, RxStale = 0x294,
    MCommand = 0x600, MControl = 0x604, MIrq = 0x610, MClear = 0x618,
    SCommand = 0x630, SIrq = 0x640, SClear = 0x648,
    TxFifo = 0x700, RxFifo = 0x780, TxStatus = 0x800, RxStatus = 0x804,
    MLength = 0x910, TxParam = 0xe24, RxParam = 0xe28,
};
constexpr uint32_t MActive = 1u, SActive = 1u << 12;
constexpr uint32_t Start = 1u << 27, Abort = 1u << 1;
constexpr uint32_t Done = 1u, CommandErrors = 0x3e; // overrun, illegal, fail, cancel, abort
constexpr uint32_t TxErrors = CommandErrors | (3u << 28);
constexpr uint32_t RxErrors = CommandErrors | (3u << 24) | (0xfu << 9);
constexpr uint32_t TxWords = 0x0fffffff, RxWords = 0x01ffffff, RxLast = 1u << 31;
constexpr unsigned RxBudgetUs = 500, TxBudgetUs = 4000, StallUs = 1000;

enum Error : unsigned {
    MapFailed = 1, InvalidMode, InvalidPacking, RxStartFailed, RxFault,
    InvalidFifo, TxBusy, TxFault, TxTimeout,
};

struct Snapshot {
    unsigned ready, error, errors, timeouts, starts, tx, rx, pending;
    uint32_t status, mCmd, sCmd, mIrq, sIrq, txFifo, rxFifo, progress;
    uint32_t firmware, mClock, sClock, disabled, dma, txParam, rxParam;
    uint32_t txPack0, txPack1, rxPack0, rxPack1, stale;
    uint32_t faultM, faultS;
};

static Snapshot state, published;
enum { FullDuplex = 1, TransmitOnly = 2 };
static bool copying;
static uintptr_t base;
static uint64_t frequency;
static unsigned txWidth, rxWidth, txDepth, rxDepth;
static uint32_t remainder;

#ifdef RADXA_Q8B_UART_TEST
static uint32_t readReg(Register reg);
static void writeReg(Register reg, uint32_t value);
static uint64_t ticks();
static uint64_t counterFrequency();
#else
static uint32_t readReg(Register reg) {
    uint32_t value;
    __asm__ volatile("ldr %w0, [%1]\n\tdsb ld" : "=r"(value) : "r"(base + reg) : "memory");
    return value;
}

static void writeReg(Register reg, uint32_t value) {
    __asm__ volatile("dsb st\n\tstr %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(base + reg) : "memory");
}

static uint64_t ticks() {
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}

static uint64_t counterFrequency() {
    uint64_t value;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}
#endif

static bool expired(uint64_t start, unsigned us) {
    return ticks() - start >= frequency * us / 1000000;
}

// Both sides try once. Neither MMIO nor formatting runs inside this copy.
static bool copySnapshot(Snapshot &dst, const Snapshot &src) {
    if (__atomic_test_and_set(&copying, __ATOMIC_ACQUIRE)) return false;
    dst = src;
    __atomic_clear(&copying, __ATOMIC_RELEASE);
    return true;
}

static void publish() {
    if (base) {
        state.status = readReg(Status);
        state.mCmd = readReg(MCommand);
        state.sCmd = readReg(SCommand);
        state.mIrq = readReg(MIrq);
        state.sIrq = readReg(SIrq);
        state.txFifo = readReg(TxStatus);
        state.rxFifo = readReg(RxStatus);
        state.progress = readReg(MLength);
    }
    copySnapshot(published, state);
}

static void fault(Error error) {
    state.error = error;
    ++state.errors;
    if (base) {
        state.faultM = readReg(MIrq);
        state.faultS = readReg(SIrq);
    }
}

// Two 10-bit vectors per register. Accept contiguous little-endian octets
// starting at bits 0, 8, 16, 24 and stop at the firmware's first STOP bit.
static unsigned packing(uint32_t low, uint32_t high) {
    for (unsigned i = 0; i != 4; ++i) {
        uint32_t vector = ((i < 2 ? low : high) >> (10 * (i % 2))) & 0x3ff;
        if ((vector & ~1u) != ((i << 8) | 0x0e)) return 0;
        if (vector & 1) return i + 1;
    }
    return 0;
}

static bool ensureRx(uint64_t start) {
    // Preserve the running UEFI START_READ and any unread terminal word.
    if ((readReg(Status) & SActive) || (readReg(RxStatus) & RxWords)) return true;
    if (!expired(start, RxBudgetUs)) {
        writeReg(SCommand, Start);
        ++state.starts;
        for (unsigned i = 0; i < 4096 && !expired(start, RxBudgetUs); ++i) {
            if (readReg(Status) & SActive) return true;
            if (readReg(SIrq) & CommandErrors) {
                fault(RxStartFailed);
                return false;
            }
        }
    }
    ++state.timeouts;
    fault(RxStartFailed);
    return false;
}

static void acknowledgeRx() {
    const uint32_t irq = readReg(SIrq);
    if (irq & RxErrors) fault(RxFault);
    const uint32_t handled = irq & (Done | RxErrors | (3u << 26));
    if (handled) writeReg(SClear, handled);
}

static bool attach(bool receive) {
    if (!base) base = ml_io_map(0x00884000, 0x4000);
    if (!base) {
        fault(MapFailed);
        return false;
    }
    frequency = counterFrequency();
    const uint64_t start = ticks();
    state.firmware = readReg(Firmware);
    state.mClock = readReg(MClock);
    state.sClock = readReg(SClock);
    state.disabled = readReg(IfDisable);
    state.dma = readReg(DmaMode);
    state.txParam = readReg(TxParam);
    state.rxParam = readReg(RxParam);
    state.txPack0 = readReg(TxPack0);
    state.txPack1 = readReg(TxPack1);
    state.rxPack0 = readReg(RxPack0);
    state.rxPack1 = readReg(RxPack1);
    state.stale = readReg(RxStale);
    if (!frequency || ((state.firmware >> 8) & 0xff) != 2 || !(state.mClock & 1) ||
        ((state.disabled | state.dma) & 1)) {
        fault(InvalidMode);
        return false;
    }
    txDepth = (state.txParam >> 16) & 0x3f;
    rxDepth = (state.rxParam >> 16) & 0x3f;
    txWidth = packing(state.txPack0, state.txPack1);
    rxWidth = packing(state.rxPack0, state.rxPack1);
    if (!txWidth || !txDepth || ((state.txParam >> 24) & 0x3f) != 32 ||
        (receive && (!rxWidth || !rxDepth || ((state.rxParam >> 24) & 0x3f) != 32))) {
        fault(InvalidPacking);
        return false;
    }
    if (!receive) return true;
    acknowledgeRx();
    return ensureRx(start);
}

static unsigned transmit(const uint8_t *bytes, unsigned count) {
    const uint64_t start = ticks();
    if ((readReg(Status) & MActive) || (readReg(TxStatus) & TxWords)) {
        fault(TxBusy);
        return 0;
    }
    // UEFI leaves DONE latched. Never acknowledge RX or the secondary summary here.
    writeReg(MClear, Done | TxErrors | (1u << 30));
    if (readReg(MIrq) & (Done | TxErrors)) {
        fault(TxFault);
        return 0;
    }
    writeReg(TxLength, count);
    writeReg(MCommand, Start);

    // This entire command fits in the empty FIFO. The byte length excludes padding.
    unsigned queued = 0, sent = 0;
    unsigned fifoWords = 0;
    uint64_t lastProgress = start;
    Error error = TxTimeout;
    for (unsigned poll = 0; poll < 32768; ++poll) {
        const uint32_t irq = readReg(MIrq);
        if (irq & TxErrors) {
            error = TxFault;
            break;
        }
        if ((irq & Done) && !(readReg(Status) & MActive)) {
            if (queued == count && !(readReg(TxStatus) & TxWords)) return count;
            error = TxFault;
            break;
        }
        if (expired(start, TxBudgetUs)) break;
        if (queued < count && (readReg(Status) & MActive)) {
            uint32_t word = 0;
            for (unsigned i = 0; i < txWidth && queued < count; ++i)
                word |= uint32_t(bytes[queued++]) << (8 * i);
            writeReg(TxFifo, word);
            ++fifoWords;
        }
        // A FIFO drain is also progress, but only GP_LENGTH counts UART octets.
        const unsigned occupied = readReg(TxStatus) & TxWords;
        const uint32_t progress = readReg(MLength);
        const bool advanced = progress > sent && progress <= queued;
        if (advanced) sent = progress;
        if (advanced || occupied < fifoWords) lastProgress = ticks();
        fifoWords = occupied;
        if (expired(lastProgress, StallUs)) break;
    }
    // Only abort our own command. A later write must see both idle and empty.
    if (error == TxTimeout) ++state.timeouts;
    fault(error);
    // An IRQ or deadline can race the last progress sample. An abort may reset it.
    const uint32_t beforeAbort = readReg(MLength);
    if (beforeAbort > sent && beforeAbort <= queued) sent = beforeAbort;
    if (readReg(Status) & MActive) writeReg(MControl, Abort);
    const uint32_t finalCount = readReg(MLength);
    return finalCount > sent && finalCount <= queued ? finalCount : sent;
}
} // namespace

extern "C" bool radxa_q8b_uart_init(void) {
    if (!state.ready && attach(true)) state.ready = FullDuplex;
    publish();
    return state.ready == FullDuplex;
}

extern "C" bool radxa_q8b_uart_init_tx(void) {
    if (!state.ready && attach(false)) state.ready = TransmitOnly;
    publish();
    return state.ready == TransmitOnly;
}

extern "C" unsigned radxa_q8b_uart_read(uint8_t *bytes, unsigned capacity) {
    if (state.ready != FullDuplex || !bytes || !capacity) return 0;
    const uint64_t start = ticks();
    acknowledgeRx();
    unsigned copied = 0;
    while (copied < capacity && copied < 64 && !expired(start, RxBudgetUs)) {
        if (!state.pending) {
            const uint32_t fifo = readReg(RxStatus);
            const unsigned words = fifo & RxWords;
            if (!words) break;
            const unsigned tail = (words == 1 && (fifo & RxLast)) ? (fifo >> 28) & 7 : 0;
            if (words > rxDepth || tail > rxWidth) {
                fault(InvalidFifo);
                break;
            }
            state.pending = tail ? tail : rxWidth;
            remainder = readReg(RxFifo);
        }
        bytes[copied++] = uint8_t(remainder);
        remainder >>= 8;
        --state.pending;
    }
    state.rx += copied;
    ensureRx(start);
    publish();
    return copied;
}

extern "C" unsigned radxa_q8b_uart_write(const uint8_t *bytes, unsigned length) {
    if (!state.ready || !bytes || !length) return 0;
    if (length > 32) length = 32;
    if (length > txDepth * txWidth) length = txDepth * txWidth;
    const unsigned sent = transmit(bytes, length);
    state.tx += sent;
    publish();
    return sent;
}

extern "C" unsigned radxa_q8b_uart_status(char *row, unsigned capacity) {
    if (!row || !capacity) return 0;
    row[0] = 0;
    Snapshot s;
    if (!copySnapshot(s, published) || (!s.ready && !s.error)) return 0;
    const int size = snprintf(row, capacity,
        "[q8b-uart] ready=%u tx=%u rx=%u pending=%u starts=%u err=%u errors=%u timeouts=%u "
        "status=%x cmd=%x/%x irq=%x/%x fifo=%x/%x gp=%u fault=%x/%x "
        "fw=%x clk=%x/%x ifdis=%x dma=%x hw=%x/%x txpack=%x/%x rxpack=%x/%x stale=%x",
        s.ready, s.tx, s.rx, s.pending, s.starts, s.error, s.errors, s.timeouts,
        s.status, s.mCmd, s.sCmd, s.mIrq, s.sIrq, s.txFifo, s.rxFifo, s.progress,
        s.faultM, s.faultS, s.firmware, s.mClock, s.sClock, s.disabled, s.dma,
        s.txParam, s.rxParam, s.txPack0, s.txPack1, s.rxPack0, s.rxPack1, s.stale);
    if (size <= 0) return 0;
    return unsigned(size) < capacity ? unsigned(size) : capacity - 1;
}
