// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only GENI register model. Exercise the same byte and command paths as XNU.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

static unsigned maps, accesses, writes, aborts, starts;
static bool mapped, stuckRx, stuckDone, stalledClock;
static uintptr_t ml_io_map(uintptr_t address, size_t length) {
    assert(address == 0x00884000 && length == 0x4000);
    ++maps;
    return mapped ? 1 : 0;
}

#define RADXA_Q8B_UART_TEST
#include "../package/RadxaQ8BUart.cpp"

namespace {
static uint32_t regs[0x4000 / 4], incoming[16], outgoing[16];
static unsigned available, tail, consumed, queuedWords, txLimit, byteUs, failAt;
static uint64_t now;

static uint32_t &reg(Register offset) {
    assert((offset & 3) == 0 && offset < 0x4000);
    return regs[offset / 4];
}

static uint64_t counterFrequency() { return 1000000; }
static uint64_t ticks() {
    if (!stalledClock) ++now;
    return now;
}

static uint32_t readReg(Register offset) {
    ++accesses;
    if (offset == MIrq && queuedWords && (reg(Status) & MActive)) {
        if (byteUs) {
            unsigned count = unsigned(now / byteUs);
            if (count > reg(TxLength)) count = reg(TxLength);
            reg(MLength) = count;
            if (count == reg(TxLength)) {
                reg(Status) &= ~MActive;
                reg(MIrq) |= Done;
            }
        }
        if (failAt) {
            reg(MLength) = failAt;
            reg(MIrq) |= 1u << 3;
        }
    }
    if (offset == RxStatus) return available ? RxLast | (tail << 28) | available : 0;
    if (offset == RxFifo) {
        assert(available && consumed < 16);
        --available;
        return incoming[consumed++];
    }
    return reg(offset);
}

static void writeReg(Register offset, uint32_t value) {
    ++accesses;
    ++writes;
    switch (offset) {
    case MClear:
        assert(!(value & 0x80000000));
        if (!stuckDone) reg(MIrq) &= ~value;
        break;
    case SClear:
        reg(SIrq) &= ~value;
        break;
    case SCommand:
        assert(value == 0x08000000 && !(reg(Status) & SActive) && !available);
        ++starts;
        reg(SCommand) = value;
        if (!stuckRx) reg(Status) |= SActive;
        break;
    case TxLength:
        assert(value && value <= 32 && !(reg(MIrq) & Done));
        reg(TxLength) = value;
        break;
    case MCommand:
        assert(value == 0x08000000 && !(reg(Status) & MActive) && reg(TxLength));
        reg(Status) |= MActive;
        reg(MLength) = queuedWords = 0;
        break;
    case TxFifo: {
        assert((reg(Status) & MActive) && queuedWords < txDepth);
        outgoing[queuedWords++] = value;
        unsigned n = queuedWords * txWidth;
        if (n > reg(TxLength)) n = reg(TxLength);
        if (!byteUs && !failAt) reg(MLength) = n < txLimit ? n : txLimit;
        if (reg(MLength) == reg(TxLength)) {
            reg(Status) &= ~MActive;
            reg(MIrq) |= Done;
        }
        break;
    }
    case MControl:
        assert(value == Abort && (reg(Status) & MActive));
        ++aborts;
        reg(Status) &= ~MActive;
        reg(MLength) = 0;
        reg(MIrq) |= 1u << 5;
        break;
    default:
        assert(false && "unexpected register write");
    }
}

static void resetModel() {
    base = 0;
    state = published = {};
    std::memset(regs, 0, sizeof regs);
    maps = accesses = writes = aborts = starts = 0;
    available = consumed = tail = queuedWords = 0;
    byteUs = failAt = 0;
    txLimit = 32;
    now = 0;
    mapped = true;
    stuckRx = stuckDone = stalledClock = false;
    reg(Status) = 0x41000;
    reg(MClock) = reg(SClock) = 0x41;
    reg(MCommand) = reg(SCommand) = 0x08000000;
    reg(MIrq) = 0x40000001;
    reg(TxParam) = reg(RxParam) = 0x20102a64;
    reg(Firmware) = 0x201;
    reg(TxPack0) = reg(RxPack0) = 0x4380e;
    reg(TxPack1) = reg(RxPack1) = 0xc3e0e;
}
} // namespace

int main() {
    char row[512];
    uint8_t data[80] = {};
    resetModel();
    assert(!radxa_q8b_uart_status(row, sizeof row) && !row[0]);
    assert(!radxa_q8b_uart_read(data, 1) && !radxa_q8b_uart_write(data, 1) && !accesses);
    mapped = false;
    assert(!radxa_q8b_uart_init() && !accesses);
    mapped = true;
    reg(DmaMode) = 1;
    assert(!radxa_q8b_uart_init() && !writes);
    reg(DmaMode) = 0;
    reg(RxPack1) = 0;
    assert(!radxa_q8b_uart_init() && !writes);
    resetModel();
    reg(Status) &= ~SActive;
    reg(SIrq) |= Done;
    reg(RxPack1) = reg(RxParam) = 0;
    available = 1;
    assert(radxa_q8b_uart_init_tx() && !radxa_q8b_uart_init() && !writes);
    assert(!radxa_q8b_uart_read(data, 1) && !consumed && !starts && (reg(SIrq) & Done));
    assert(radxa_q8b_uart_write(data, 4) == 4 && !consumed && !starts);
    resetModel();
    assert(radxa_q8b_uart_init() && radxa_q8b_uart_init() && maps == 1 && !writes);
    assert(!radxa_q8b_uart_init_tx());
    const unsigned before = accesses;
    const unsigned rowSize = radxa_q8b_uart_status(row, sizeof row);
    assert(rowSize == std::strlen(row));
    assert(std::strstr(row, "[q8b-uart] ready=1") && std::strstr(row, "irq=40000001/0"));
    assert(radxa_q8b_uart_status(row, 9) == 8 && !row[8]);
    assert(!radxa_q8b_uart_status(nullptr, 3) && !radxa_q8b_uart_status(row, 0));
    __atomic_test_and_set(&copying, __ATOMIC_ACQUIRE);
    assert(!radxa_q8b_uart_status(row, sizeof row) && !row[0]);
    __atomic_clear(&copying, __ATOMIC_RELEASE);
    assert(!radxa_q8b_uart_write(nullptr, 1) && !radxa_q8b_uart_read(data, 0) && accesses == before);

    incoming[0] = 0x0a0d0041;
    incoming[1] = 0xdead80ff;
    available = tail = 2;
    assert(radxa_q8b_uart_read(data, 1) == 1 && consumed == 1);
    assert(radxa_q8b_uart_init() && radxa_q8b_uart_read(data + 1, 4) == 4 && consumed == 2);
    assert(radxa_q8b_uart_read(data + 5, 75) == 1 && !radxa_q8b_uart_read(data, 80));
    assert(!std::memcmp(data, "A\0\r\n\xff\x80", 6));
    reg(MIrq) |= 1u << 31;
    assert(radxa_q8b_uart_write(data, 6) == 6 && reg(TxLength) == 6);
    assert(outgoing[0] == incoming[0] && outgoing[1] == 0x80ff && (reg(MIrq) >> 31));
    assert(radxa_q8b_uart_write(data, sizeof data) == 32 && queuedWords == 8);

    reg(Status) &= ~SActive;
    reg(SIrq) = (1u << 25) | Done;
    available = 1;
    tail = consumed = 0;
    assert(radxa_q8b_uart_read(data, 80) == 4 && starts == 1 && !reg(SIrq));
    assert(state.error == RxFault && state.faultS == 0x02000001);
    assert(!radxa_q8b_uart_read(data, 80) && starts == 1);
    available = 1;
    tail = 7;
    assert(!radxa_q8b_uart_read(data, 80) && state.error == InvalidFifo && available == 1);

    reg(Status) |= MActive;
    const unsigned prior = writes;
    assert(!radxa_q8b_uart_write(data, 8) && writes == prior && !aborts);
    reg(Status) &= ~MActive;
    reg(TxStatus) = 1;
    assert(!radxa_q8b_uart_write(data, 8) && writes == prior);
    reg(TxStatus) = 0;
    stuckDone = true;
    assert(!radxa_q8b_uart_write(data, 8) && state.error == TxFault);
    stuckDone = false;
    txLimit = 3;
    now = 0;
    assert(radxa_q8b_uart_write(data, 8) == 3 && aborts == 1 && state.timeouts == 1);
    assert(now >= StallUs && now <= TxBudgetUs);
    txLimit = 0;
    stalledClock = true;
    assert(!radxa_q8b_uart_write(data, 8) && aborts == 2 && state.timeouts == 2);
    txLimit = 32;
    assert(radxa_q8b_uart_write(data, 8) == 8);

    resetModel();
    assert(radxa_q8b_uart_init());
    byteUs = 87;
    assert(radxa_q8b_uart_write(data, 32) == 32 && now >= 32 * byteUs && !aborts);
    now = 0;
    byteUs = 210;
    assert(radxa_q8b_uart_write(data, 32) == 19 && aborts == 1 && state.error == TxTimeout);
    assert(now >= TxBudgetUs && now <= TxBudgetUs + 2);
    byteUs = 0;
    failAt = 2;
    assert(radxa_q8b_uart_write(data, 8) == 2 && state.error == TxFault);
    assert(state.tx == 53 && state.timeouts == 1);

    resetModel();
    reg(Status) = 0;
    stuckRx = true;
    assert(!radxa_q8b_uart_init() && now <= RxBudgetUs + 1 && starts == 1);
    stuckRx = false;
    reg(TxPack0) = reg(RxPack0) = 0xf;
    assert(radxa_q8b_uart_init() && starts == 2 && maps == 1);
    assert(radxa_q8b_uart_write(data, 32) == 16 && queuedWords == 16);
    available = 1;
    assert(radxa_q8b_uart_read(data, 80) == 1 && data[0] == 'A');
    std::puts("Q8B UART polling tests passed");
}
