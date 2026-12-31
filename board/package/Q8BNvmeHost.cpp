// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Q8BNvmeHost.h"
#include "Q8BNvmeHostController.h"
#ifndef Q8B_NVME_HOST_TEST
#include "Q8BNvmePcie.h"
#include "Q8BUart.h"
#include "BootTime.h"
#include <libkern/libkern.h>
#include <stdarg.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>

namespace {
bool startupTx;

struct Platform {
    uintptr_t bar;
    static constexpr auto log = q8b_nvme_log;
    static uint64_t nowUs() { return boot_mach_us(mach_absolute_time()); }
    static void delayUs(uint32_t us) { IODelay(us); }

    uint32_t read32(uint32_t offset) const {
        const uint32_t value = *reinterpret_cast<volatile uint32_t *>(bar + offset);
        __asm__ volatile("dsb sy" ::: "memory");
        return value;
    }

    void write32(uint32_t offset, uint32_t value) const {
        __asm__ volatile("dsb sy" ::: "memory");
        *reinterpret_cast<volatile uint32_t *>(bar + offset) = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }

    // SC8280XP has 64-byte cache lines. DMA owns whole lines, separate
    // from the software state. Never clean a device-owned completion.
    static void publish(void *base, uint32_t bytes) {
        for (uint32_t i = 0; i < bytes; i += 64)
            __asm__ volatile("dc civac, %0" :: "r"(static_cast<uint8_t *>(base) + i) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }

    static void acquire(void *base, uint32_t bytes) {
        __asm__ volatile("dsb sy" ::: "memory");
        for (uint32_t i = 0; i < bytes; i += 64)
            __asm__ volatile("dc ivac, %0" :: "r"(static_cast<uint8_t *>(base) + i) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
};
} // namespace

#ifdef Q8B_BOOT_BENCH
extern "C" void q8b_nvme_early_message(const char *);
#endif

extern "C" void q8b_nvme_log(const char *format, ...) {
    char message[256];
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);
    if (n <= 0) return;
    IOLog("%s", message);
#ifdef Q8B_BOOT_BENCH
    q8b_nvme_early_message(message);
#endif
    if (!startupTx) return;
    const auto *data = reinterpret_cast<const uint8_t *>(message);
    const unsigned length = unsigned(n) < sizeof(message) ? unsigned(n) : sizeof(message) - 1;
    for (unsigned offset = 0; offset < length;) {
        const unsigned sent = q8b_uart_write(data + offset, length - offset);
        if (!sent) break;
        offset += sent;
    }
}
#else
#define q8b_nvme_log IOLog
#endif

namespace {
using namespace q8b_nvme;
Platform platform;
Controller<Platform> controller;
IOBufferMemoryDescriptor *window;
IOLock gate;
enum : unsigned { Cold, Starting, Started, Failed };
unsigned state;

// The panic logger uses the serial console. A stopped CPU may own the gate.
bool canSleep() {
    return ml_get_interrupts_enabled() && !panic_active();
}

bool initialize() {
    IOLockInlineInit(&gate);
    constexpr IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                     static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                                     static_cast<IOOptionBits>(kIOMemoryMapperNone);
    window = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, kDmaBytes, kCpuPage);
    if (!window || window->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(window);
        q8b_nvme_log("[q8b-nvme] DMA allocation failed bytes=%u\n", kDmaBytes);
        return false;
    }
    IOByteCount length = 0;
    const uint64_t pa = window->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(window->getBytesNoCopy());
    if (!va || !pa || length < kDmaBytes || ((reinterpret_cast<uintptr_t>(va) | pa) & (kCpuPage - 1)) ||
        pa > UINT64_MAX - (kDmaBytes - 1)) {
        window->complete();
        OSSafeReleaseNULL(window);
        q8b_nvme_log("[q8b-nvme] invalid DMA mapping length=%llu\n", static_cast<unsigned long long>(length));
        return false;
    }

    // PCIe may enable bus mastering. Keep the descriptor prepared from
    // this point until reboot, including failed initialization and timeouts.
    platform.bar = q8b_nvme_pcie_start(pa, kDmaBytes);
    if (!platform.bar) {
        q8b_nvme_log("[q8b-nvme] PCIe start failed\n");
        return false;
    }
    return controller.start(platform, va, pa);
}

struct Request {
    bool owned = false;

    Request() {
        if (!canSleep() || __atomic_load_n(&state, __ATOMIC_ACQUIRE) != Started) return;
        IOLockLock(&gate);
        owned = true;
    }

    ~Request() {
        if (owned) IOLockUnlock(&gate);
    }
};
} // namespace

extern "C" bool q8b_nvme_start(uint32_t *sectorBytes, uint64_t *sectorCount, uint32_t *nsid,
                               uint32_t *commandBlocks) {
    if (!sectorBytes || !sectorCount || !nsid || !commandBlocks || !canSleep()) return false;
    unsigned expected = Cold;
    if (__atomic_compare_exchange_n(&state, &expected, Starting, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#if !defined(Q8B_BOOT_BENCH) && !defined(Q8B_NVME_HOST_TEST)
        startupTx = q8b_uart_init_tx();
#endif
        const bool started = initialize();
#ifndef Q8B_NVME_HOST_TEST
        startupTx = false;
#endif
        __atomic_store_n(&state, started ? Started : Failed, __ATOMIC_RELEASE);
    }
    Request request;
    if (!request.owned || !controller.ready()) return false;
    const auto &disk = controller.geometry();
    *sectorBytes = disk.sectorBytes;
    *sectorCount = disk.sectorCount;
    *nsid = disk.nsid;
    *commandBlocks = controller.commandBlocks();
    return true;
}

extern "C" bool q8b_nvme_read_sectors(uint64_t first, uint32_t sectors, void *dst) {
    Request request;
    return request.owned && controller.readSectors(first, sectors, dst);
}

extern "C" bool q8b_nvme_read(uint64_t first4k, uint32_t count4k, void *dst) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, dst, nullptr);
}

extern "C" bool q8b_nvme_read_previous_log(uint64_t first4k, uint32_t count4k, void *dst) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, dst, nullptr, IoPurpose::PreviousLog);
}

extern "C" bool q8b_nvme_write(uint64_t first4k, uint32_t count4k, const void *src) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, nullptr, src);
}

extern "C" bool q8b_nvme_flush(void) {
    Request request;
    return request.owned && controller.flush();
}
