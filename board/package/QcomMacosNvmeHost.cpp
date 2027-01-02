// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "QcomMacosNvmeHost.h"
#include "QcomMacosNvmeHostController.h"
#include "RadxaQ8BNvmePcie.h"
#ifndef QCOM_MACOS_NVME_HOST_TEST
#include "RadxaQ8BUart.h"
#include "BootTime.h"
#include <libkern/libkern.h>
#include <stdarg.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/debug.h>
#include <machine/machine_routines.h>
#endif

#ifdef QCOM_MACOS_BOOT_BENCH
namespace {
// The console must remain responsive while the storage worker is blocked
// or offline. Publish a bounded copy, never borrow its DMA buffer or gate.
qcom_macos_nvme::Health sample;
bool sampleBusy, sampleValid;
RadxaQ8BNvmePcieSnapshot initialLink, failedLink;
bool initialValid, failedValid;

void publishHealth(const qcom_macos_nvme::Health &value) {
    if (__atomic_test_and_set(&sampleBusy, __ATOMIC_ACQUIRE)) return;
    sample = value;
    sampleValid = true;
    __atomic_clear(&sampleBusy, __ATOMIC_RELEASE);
}

void captureLink(uint32_t csts, bool failed) {
    auto &link = failed ? failedLink : initialLink;
    auto &valid = failed ? failedValid : initialValid;
    if (radxa_q8b_nvme_pcie_snapshot(&link, csts, failed))
        __atomic_store_n(&valid, true, __ATOMIC_RELEASE);
}
}

extern "C" bool qcom_macos_nvme_health_status(char *row, unsigned capacity) {
    if (__atomic_test_and_set(&sampleBusy, __ATOMIC_ACQUIRE)) return false;
    const auto h = sample;
    const bool valid = sampleValid;
    __atomic_clear(&sampleBusy, __ATOMIC_RELEASE);
    if (!valid) return false;
    const int n = snprintf(row, capacity,
        "[q8b-nvme-health] seq=%u up=%u k=%u peak=%u sensor=%u/%u/%u warning=%x limits=%u/%u"
        " range=%u/%u hctm=%u/%u ps=%d apst=%d mins=%u/%u events=%u/%u secs=%u/%u"
        " unsafe=%llu media=%llu errors=%llu read=%llu written=%llu maxus=%u/%u"
        " ps3=%u/%u idle=%u pauses=%u",
        h.sequence, h.seconds, h.temperature, h.peak, h.sensor1, h.sensor2, h.hottest, h.warning,
        h.warningK, h.criticalK, h.minimumK, h.maximumK, h.thermal >> 16, h.thermal & 0xffff,
        h.powerState, h.apst, h.warningMinutes, h.criticalMinutes, h.transitions1, h.transitions2,
        h.seconds1, h.seconds2, static_cast<unsigned long long>(h.unsafe),
        static_cast<unsigned long long>(h.mediaErrors), static_cast<unsigned long long>(h.errors),
        static_cast<unsigned long long>(h.readBytes >> 20), static_cast<unsigned long long>(h.writtenBytes >> 20),
        h.slowestReadUs, h.slowestWriteUs, h.entryUs, h.exitUs, h.idleMs, h.pauses);
    return n > 0 && unsigned(n) < capacity;
}

extern "C" bool qcom_macos_nvme_link_status(char *row, unsigned capacity) {
    const bool failed = __atomic_load_n(&failedValid, __ATOMIC_ACQUIRE);
    if (!failed && !__atomic_load_n(&initialValid, __ATOMIC_ACQUIRE)) return false;
    const auto &s = failed ? failedLink : initialLink;
    const int n = snprintf(row, capacity,
        "[q8b-nvme-link] fault=%u checks=%x csts=%x ltssm=%x irq=%x debug=%x/%x"
        " parf=%x/%x/%x/%x aer=%x/%x/%x/%x"
        " rc=%x/%x/%x/%x up=%x/%x/%x/%x down=%x/%x/%x/%x ep=%x/%x/%x/%x bar=%llx/%llx",
        unsigned(failed), s.flags, s.csts, s.ltssm, s.irq, s.debug0, s.debug1,
        s.parfStatus, s.coreErrors, s.q2a, s.axi, s.aerUnc, s.aerCor, s.aerRoot, s.aerSource,
        s.rc.id, s.rc.cmd, s.rc.dev, s.rc.link, s.up.id, s.up.cmd, s.up.dev, s.up.link,
        s.down.id, s.down.cmd, s.down.dev, s.down.link, s.ep.id, s.ep.cmd, s.ep.dev, s.ep.link,
        static_cast<unsigned long long>(s.expectedBar0), static_cast<unsigned long long>(s.bar0));
    return n > 0 && unsigned(n) < capacity;
}
#endif

#ifndef QCOM_MACOS_NVME_HOST_TEST

namespace {
bool startupTx;

struct Platform {
    uintptr_t bar;
    static constexpr auto log = qcom_macos_nvme_log;
#ifdef QCOM_MACOS_BOOT_BENCH
    static constexpr auto captureLink = ::captureLink;
    static constexpr auto publishHealth = ::publishHealth;
#endif
    static uint64_t nowUs() { return boot_mach_us(mach_absolute_time()); }
    static void delayUs(uint32_t us) { IODelay(us); }
    static void sleepMs(uint32_t ms) { IOSleep(ms); }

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

#ifdef QCOM_MACOS_BOOT_BENCH
extern "C" void qcom_macos_nvme_early_message(const char *);
#endif

static void writeLine(const char *message, unsigned length) {
    const auto *data = reinterpret_cast<const uint8_t *>(message);
    for (unsigned offset = 0; offset < length;) {
        const unsigned sent = radxa_q8b_uart_write(data + offset, length - offset);
        if (!sent) break;
        offset += sent;
    }
}

#ifdef QCOM_MACOS_NVME_RECOVERY
extern "C" void qcom_macos_recovery_uart(const char *stage, uint32_t value) {
    // The port is initialized by qcom_macos_nvme_start. No RX worker runs in Recovery.
    // A panic can interrupt a regular progress report, so never wait for it.
    static bool busy;
    if (__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE)) return;
    char line[256];
    int n = snprintf(line, sizeof line, "\r\nQ8B_RECOVERY stage=%.190s value=%u\r\n", stage, value);
    if (n > 0 && n < (int)sizeof line) writeLine(line, (unsigned)n);
    __atomic_clear(&busy, __ATOMIC_RELEASE);
}
#endif

extern "C" void qcom_macos_nvme_log(const char *format, ...) {
    char message[256];
    va_list ap;
    va_start(ap, format);
    const int n = vsnprintf(message, sizeof(message), format, ap);
    va_end(ap);
    if (n <= 0) return;
    IOLog("%s", message);
#ifdef QCOM_MACOS_BOOT_BENCH
    qcom_macos_nvme_early_message(message);
#endif
    if (!startupTx) return;
    const unsigned length = unsigned(n) < sizeof(message) ? unsigned(n) : sizeof(message) - 1;
    writeLine(message, length);
}
#else
#define qcom_macos_nvme_log IOLog
#endif

namespace {
using namespace qcom_macos_nvme;
Platform platform;
Controller<Platform> controller;
IOBufferMemoryDescriptor *window;
IOLock requestGate;
enum : unsigned { Cold, Starting, Started, Failed, Retired };
unsigned state;
bool cleanReboot;

// The panic logger uses the serial console. A stopped CPU may own the gate.
bool canSleep() {
    return ml_get_interrupts_enabled() && !panic_active();
}

bool initialize() {
    IOLockInlineInit(&requestGate);
    constexpr IOOptionBits options = static_cast<IOOptionBits>(kIODirectionInOut) |
                                     static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous) |
                                     static_cast<IOOptionBits>(kIOMemoryMapperNone);
    window = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task, options, kDmaBytes, kCpuPage);
    if (!window || window->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(window);
        qcom_macos_nvme_log("[q8b-nvme] DMA allocation failed bytes=%u\n", kDmaBytes);
        return false;
    }
    IOByteCount length = 0;
    const uint64_t pa = window->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(window->getBytesNoCopy());
    if (!va || !pa || length < kDmaBytes || ((reinterpret_cast<uintptr_t>(va) | pa) & (kCpuPage - 1)) ||
        pa > UINT64_MAX - (kDmaBytes - 1)) {
        window->complete();
        OSSafeReleaseNULL(window);
        qcom_macos_nvme_log("[q8b-nvme] invalid DMA mapping length=%llu\n", static_cast<unsigned long long>(length));
        return false;
    }

    // PCIe may enable bus mastering. Keep the descriptor prepared from
    // this point until reboot, including failed initialization and timeouts.
    platform.bar = radxa_q8b_nvme_pcie_start(pa, kDmaBytes);
    if (!platform.bar) {
        qcom_macos_nvme_log("[q8b-nvme] PCIe start failed\n");
        return false;
    }
    return controller.start(platform, va, pa);
}

struct Request {
    bool owned = false;

    Request() {
        if (!canSleep() || __atomic_load_n(&state, __ATOMIC_ACQUIRE) != Started) return;
        IOLockLock(&requestGate);
        if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != Started) {
            IOLockUnlock(&requestGate);
            return;
        }
        owned = true;
    }

    ~Request() {
        if (owned) IOLockUnlock(&requestGate);
    }
};
} // namespace

extern "C" bool qcom_macos_nvme_start(uint32_t *sectorBytes, uint64_t *sectorCount, uint32_t *nsid,
                               uint32_t *commandBlocks) {
    if (!sectorBytes || !sectorCount || !nsid || !commandBlocks || !canSleep()) return false;
    unsigned expected = Cold;
    if (__atomic_compare_exchange_n(&state, &expected, Starting, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
#if !defined(QCOM_MACOS_BOOT_BENCH) && !defined(QCOM_MACOS_NVME_HOST_TEST)
        startupTx = radxa_q8b_uart_init_tx();
#endif
        const bool started = initialize();
#ifndef QCOM_MACOS_NVME_HOST_TEST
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

#ifdef QCOM_MACOS_NVME_RECOVERY
extern "C" bool qcom_macos_nvme_recovery_serial(uint8_t serial[20]) {
    if (!serial) return false;
    __builtin_memset(serial, 0, 20);
    Request request;
    return request.owned && !__atomic_load_n(&cleanReboot, __ATOMIC_ACQUIRE) &&
           controller.recoverySerial(serial);
}
#endif

extern "C" bool qcom_macos_nvme_read_sectors(uint64_t first, uint32_t sectors, void *dst) {
    Request request;
    return request.owned && controller.readSectors(first, sectors, dst);
}

extern "C" bool qcom_macos_nvme_read(uint64_t first4k, uint32_t count4k, void *dst) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, dst, nullptr);
}

extern "C" bool qcom_macos_nvme_read_previous_log(uint64_t first4k, uint32_t count4k, void *dst) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, dst, nullptr, IoPurpose::PreviousLog);
}

extern "C" bool qcom_macos_nvme_write(uint64_t first4k, uint32_t count4k, const void *src) {
    Request request;
    return request.owned && controller.transfer4k(first4k, count4k, nullptr, src);
}

extern "C" bool qcom_macos_nvme_flush(void) {
    Request request;
    return request.owned && controller.flush();
}

extern "C" void qcom_macos_nvme_arm_shutdown(void) {
    if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == Started)
        __atomic_store_n(&cleanReboot, true, __ATOMIC_RELEASE);
}

extern "C" bool qcom_macos_nvme_shutdown(void) {
    // Keep the arm latched so Recovery cannot read the SN between this
    // check and retirement. The state transition admits exactly one caller.
    if (!canSleep() || !__atomic_load_n(&cleanReboot, __ATOMIC_ACQUIRE)) return false;
    unsigned expected = Started;
    if (!__atomic_compare_exchange_n(&state, &expected, Retired, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return false;
    // No further callers can enter. Drain the single active transfer.
    // Even a failed shutdown keeps the DMA window pinned through PSCI.
    const uint64_t deadline = platform.nowUs() + kShutdownBudgetUs;
    while (!IOLockTryLock(&requestGate)) {
        if (platform.nowUs() >= deadline) {
            qcom_macos_nvme_log("[q8b-nvme] shutdown waiting for request gate\n");
            return false;
        }
        platform.sleepMs(1);
    }
    const bool done = controller.shutdown(deadline);
    IOLockUnlock(&requestGate);
    return done;
}
