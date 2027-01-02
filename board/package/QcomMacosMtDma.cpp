// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B MT7925 PCIe6. XNU reserves low RAM while adopting the loader's
// outside pages. The caller owns the coherent mapping for the whole boot.
#include "MtkDma.hpp"
#ifndef QCOM_MACOS_MT_DMA_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <libkern/libkern.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#endif

namespace {
constexpr uint32_t kPage = 16u * 1024;
constexpr uint32_t kPoolBytes = 4u * 1024 * 1024;
constexpr unsigned kPages = kPoolBytes / kPage;

// The mutex and page owners live outside the DMA aperture. Only ring
// allocation and teardown use the mutex, never packet processing.
enum : unsigned { Empty, Binding, Ready };
unsigned state;
IOLock poolLock;
uintptr_t poolVA;
uint32_t poolPA;
MtkDmaMem *owners[kPages];

struct PoolGuard {
    PoolGuard() { IOLockLock(&poolLock); }
    ~PoolGuard() { IOLockUnlock(&poolLock); }
};

unsigned findRun(unsigned pages, uint32_t alignment) {
    unsigned run = 0;
    for (unsigned i = 0; i < kPages; ++i) {
        if (owners[i]) {
            run = 0;
            continue;
        }
        if (!run && ((poolPA + i * kPage) & (alignment - 1))) continue;
        if (++run == pages) return i + 1 - pages;
    }
    return kPages;
}
} // namespace

extern "C" bool qcom_macos_mt_dma_pool_init(uintptr_t va, uint32_t pa, uint32_t bytes) {
    if (PAGE_SIZE != kPage || bytes != kPoolBytes || !va || ((va | pa) & (kPage - 1)) ||
        va > UINTPTR_MAX - (kPoolBytes - 1) || pa < 0x80000000u ||
        uint64_t(pa) + bytes > (1ULL << 32)) {
        IOLog("[q8b-mtdma] invalid pool geometry bytes=%u\n", bytes);
        return false;
    }
    for (uint32_t off = 0; off < bytes; off += kPage) {
        if (ml_vtophys(va + off) != pa + off) {
            IOLog("[q8b-mtdma] pool mapping mismatch page=%u\n", off / kPage);
            return false;
        }
    }

    unsigned expected = Empty;
    if (!__atomic_compare_exchange_n(&state, &expected, Binding, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return expected == Ready && poolVA == va && poolPA == pa;

    IOLockInlineInit(&poolLock);
    poolVA = va;
    poolPA = pa;
    __atomic_store_n(&state, Ready, __ATOMIC_RELEASE);
    IOLog("[q8b-mtdma] pool ready pages=%u page_size=%u\n", kPages, kPage);
    return true;
}

int MtkDmaMem::alloc(uint32_t size, IOMapper *mapper, uint32_t align) {
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != Ready) {
        IOLog("[q8b-mtdma] missing DMA pool\n");
        return 1;
    }
    if (mapper || !size || size > kPoolBytes || !align || align > kPoolBytes ||
        (align & (align - 1))) return 2;
    if (align < kPage) align = kPage;
    const uint32_t bytes = (size + align - 1) & ~(align - 1);
    const unsigned pages = bytes / kPage;

    PoolGuard guard;
    if (va) return 3;
    const unsigned first = findRun(pages, align);
    if (first == kPages) {
        IOLog("[q8b-mtdma] no contiguous run pages=%u align=%u\n", pages, align);
        return 4;
    }
    for (unsigned i = first; i < first + pages; ++i) owners[i] = this;
    const uint32_t offset = first * kPage;
    va = reinterpret_cast<uint8_t *>(poolVA + offset);
    iova = poolPA + offset;
    phys = iova;
    len = bytes;
    bzero(va, len);
    toDevice();
    IOLog("[q8b-mtdma] ring first=%u pages=%u\n", first, pages);
    return 0;
}

void MtkDmaMem::free() {
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != Ready) return;
    PoolGuard guard;
    if (!va) return;
    // WFDMA is idle. Discard the old descriptors and payload before reuse.
    bzero(va, len);
    toDevice();
    for (auto &owner : owners) {
        if (owner == this) owner = nullptr;
    }
    va = nullptr;
    iova = 0;
    phys = 0;
    len = 0;
}
