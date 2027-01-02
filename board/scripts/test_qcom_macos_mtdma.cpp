// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native arm64 host test. Add the patched WTLWireless core to the include path.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include "MtkChip.h"

constexpr uint32_t PAGE_SIZE = 16384;
constexpr uint32_t poolBytes = 4u << 20;
constexpr uint32_t physical = 0xffc00000; // The last byte is exactly UINT32_MAX.
alignas(PAGE_SIZE) uint8_t storage[poolBytes];
const uintptr_t mapped = reinterpret_cast<uintptr_t>(storage);
unsigned translations, lockInitializations;
uint32_t wrongPage = UINT32_MAX;

static uint64_t ml_vtophys(uintptr_t va) {
    assert(va >= mapped && va - mapped < poolBytes && !(va % PAGE_SIZE));
    ++translations;
    const uintptr_t off = va - mapped;
    return physical + off + (off / PAGE_SIZE == wrongPage ? PAGE_SIZE : 0);
}

using IOLock = std::mutex;
static void IOLockInlineInit(IOLock *) { ++lockInitializations; }
static void IOLockLock(IOLock *lock) { lock->lock(); }
static void IOLockUnlock(IOLock *lock) { lock->unlock(); }
static void IOLog(const char *format, ...) { assert(strstr(format, "[q8b-mtdma]")); }

#define QCOM_MACOS_MT_DMA_TEST
#include "../package/QcomMacosMtDma.cpp"

// Exercise the patched MMIO operations directly on a memory-backed BAR.
#define MTKWLAN_HPP
struct WTLWireless {
    volatile uint8_t *mmio = nullptr;
    uint32_t mmioLen = 0, badAccess = 0, backupL1 = 0, backupL2 = 0;
    const MtkChip *chip = nullptr;
    uint32_t rawRead(uint32_t);
    void rawWrite(uint32_t, uint32_t);
    uint32_t rawRmw(uint32_t, uint32_t, uint32_t);
    void remapRestore();
    uint32_t mapL1(uint32_t);
    uint32_t mapL2(uint32_t);
    uint32_t regAddr(uint32_t);
    uint32_t rr(uint32_t);
    void wr(uint32_t, uint32_t);
    uint32_t rmw(uint32_t, uint32_t, uint32_t);
    bool pollMsec(uint32_t, uint32_t, uint32_t, int, int);
};
static uint32_t bar[0x200000 / 4];
static unsigned slept;
static void IOSleep(unsigned ms) { slept += ms; }
#include "MtkRegs.cpp"

static void testBinding() {
    MtkDmaMem buffer;
    assert(buffer.alloc(1, nullptr) == 1);
    buffer.free();
    assert(!qcom_macos_mt_dma_pool_init(0, physical, poolBytes));
    assert(!qcom_macos_mt_dma_pool_init(mapped + 1, physical, poolBytes));
    assert(!qcom_macos_mt_dma_pool_init(mapped, 0x80001000, poolBytes));
    assert(!qcom_macos_mt_dma_pool_init(mapped, 0x40000000, poolBytes));
    assert(!qcom_macos_mt_dma_pool_init(mapped, physical, poolBytes - PAGE_SIZE));
    assert(!qcom_macos_mt_dma_pool_init(mapped, physical + PAGE_SIZE, poolBytes));
    assert(!qcom_macos_mt_dma_pool_init(UINTPTR_MAX - PAGE_SIZE + 1, physical, poolBytes));
    assert(!translations);

    wrongPage = 255;
    assert(!qcom_macos_mt_dma_pool_init(mapped, physical, poolBytes));
    assert(translations == 256 && !lockInitializations && buffer.alloc(1, nullptr) == 1);
    wrongPage = UINT32_MAX;
    assert(qcom_macos_mt_dma_pool_init(mapped, physical, poolBytes));
    assert(translations == 512 && lockInitializations == 1);
    assert(buffer.alloc(0, nullptr) == 2 && buffer.alloc(UINT32_MAX, nullptr) == 2);
    assert(buffer.alloc(1, nullptr, 0) == 2 && buffer.alloc(1, nullptr, 3) == 2);
    assert(buffer.alloc(1, nullptr, 1u << 31) == 2);
    assert(buffer.alloc(1, reinterpret_cast<IOMapper *>(storage)) == 2);
    assert(!buffer.va && !buffer.iova && !buffer.phys && !buffer.len);
}

static void testRings() {
    // Descriptor then payload for txData, txMcu, txFwdl, rxMcu and rxData.
    constexpr unsigned sizes[] = {1024 * 16, 1024 * 2048, 32 * 16, 32 * 2048,
                                  32 * 16, 32 * 4096, 128 * 16, 128 * 2048, 512 * 16, 512 * 2048};
    MtkDmaMem buffers[10], tail, extra;
    memset(storage, 0x55, poolBytes);
    unsigned used = 0;
    for (unsigned i = 0; i < 10; ++i) {
        auto &buffer = buffers[i];
        assert(!buffer.alloc(sizes[i], nullptr, PAGE_SIZE));
        assert(buffer.va == storage + used && buffer.phys == physical + used);
        assert(buffer.iova == buffer.phys && buffer.len == (sizes[i] + PAGE_SIZE - 1) / PAGE_SIZE * PAGE_SIZE);
        buffer.fromDevice();
        for (unsigned j = 0; j < buffer.len; ++j) assert(!buffer.va[j]);
        memset(buffer.va, int(i + 1), buffer.len);
        buffer.toDevice();
        used += buffer.len;
    }
    assert(used == 0x384000 && storage[used] == 0x55);
    assert(qcom_macos_mt_dma_pool_init(mapped, physical, poolBytes) && lockInitializations == 1);
    assert(buffers[0].alloc(1, nullptr) == 3 && storage[0] == 1);
    assert(tail.alloc(poolBytes - used + 1, nullptr) == 4 && !tail.va);
    assert(!tail.alloc(poolBytes - used, nullptr) && tail.phys + tail.len == (1ULL << 32));
    assert(extra.alloc(1, nullptr) == 4);

    buffers[0].free();
    buffers[0].free();
    buffers[2].free();
    assert(!buffers[0].va && !buffers[0].iova && !buffers[0].phys && !buffers[0].len);
    assert(extra.alloc(2 * PAGE_SIZE, nullptr) == 4); // Two disjoint pages.
    assert(!extra.alloc(512, nullptr, 4096) && extra.va == storage && extra.len == PAGE_SIZE);
    assert(!storage[0] && buffers[1].va[0] == 2 && buffers[1].va[buffers[1].len - 1] == 2);
    for (auto &buffer : buffers) buffer.free();
    extra.free();
    tail.free();
    assert(!extra.alloc(1, nullptr));
    assert(!tail.alloc(PAGE_SIZE + 1, nullptr, 65536));
    assert(tail.iova == physical + 65536 && tail.len == 65536);
    extra.free();
    tail.free();
}

static void testConcurrentAllocation() {
    MtkDmaMem a, b;
    std::thread first([&] { assert(!a.alloc(poolBytes / 2, nullptr)); });
    std::thread second([&] { assert(!b.alloc(poolBytes / 2, nullptr)); });
    first.join();
    second.join();
    assert(a.phys + a.len == b.phys || b.phys + b.len == a.phys);
    a.free();
    b.free();
    assert(!a.alloc(poolBytes, nullptr) && a.va == storage);
    a.free();
}

static void testRegisters() {
    WTLWireless dev;
    assert(dev.rawRead(0) == UINT32_MAX);
    dev.mmio = reinterpret_cast<uint8_t *>(bar);
    dev.mmioLen = 3;
    dev.rawWrite(0, 0xbad);
    dev.mmioLen = sizeof(bar);
    assert(dev.rawRmw(1, 1, 1) == UINT32_MAX);
    dev.rawWrite(sizeof(bar), 0xbad);
    dev.rawWrite(0xfffffffc, 0xbad);
    ++dev.mmio;
    dev.rawWrite(0, 0xbad);
    --dev.mmio;
    assert(dev.badAccess == 6 && !bar[0]);
    dev.rawWrite(0x1ffffc, 0xaabbccdd);
    assert(dev.rawRead(0x1ffffc) == 0xaabbccdd && dev.mmio[0x1ffffc] == 0xdd);
    assert(dev.rawRmw(0x1ffffc, 0xff00, 0x1200) == 0xaabb00dd);
    assert(bar[0x1ffffc / 4] == 0xaabb12dd);

    const MtkRegMap fixed[] = {{0x7c060000, 0xe0000, 0x10000}, {0x7c070000, 0x180000, 0x10000}};
    MtkChip chip = {};
    chip.fixedMap = fixed;
    chip.nFixedMap = 2;
    dev.chip = &chip;
    dev.wr(0x7c060010, 2);
    assert(bar[0xe0010 / 4] == 2 && dev.rr(0x7c060010) == 2);
    assert(dev.regAddr(0x7c070000) == 0x180000);
    bar[0x155024 / 4] = 0x45670033;
    bar[0x130200 / 4] = 0x7925;
    assert(dev.rr(0x70010200) == 0x7925 && bar[0x155024 / 4] == 0x70010033);
    dev.rmw(0x7c060010, 3, 1);
    assert(bar[0x155024 / 4] == 0x45670033 && bar[0xe0010 / 4] == 1);
    assert(dev.pollMsec(0x7c060010, 3, 1, 10, 1) && !slept);
    assert(!dev.pollMsec(0x7c060010, 3, 0, 10, 0) && !slept);
    assert(!dev.pollMsec(0x7c060010, 3, 0, 10, 4) && slept == 10);
    assert(!dev.pollMsec(0x70010201, 1, 1, 10, 1) && dev.badAccess == 7 && slept == 10);
    assert(dev.regAddr(0x90001234) == 0x130000);
    assert(bar[0x155024 / 4] == 0x18500033 && bar[0x120 / 4] == 0x90001234);
}

int main() {
    testBinding();
    testRings();
    testConcurrentAllocation();
    testRegisters();
    puts("Q8B MT7925 DMA and MMIO PASS");
}
