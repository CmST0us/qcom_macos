// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the board driver with one producer and deterministic ISR / work-loop scheduling.
#include "../package/RadxaQ8BDpuIrq.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

// Reuse the handoff image, trigger checks and independent CB4 page-table walker.
// The two renamed standalone mains omit their implicit return and are never called.
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
namespace panel {
#define main pipeTests
#include "test_radxa_q8b_dpu_pipe.cpp"
#undef main
}
#define main smmuTests
#define IOSleep smmuSleep
#include "test_radxa_q8b_dpu_smmu.cpp"
#undef IOSleep
#undef main
#pragma GCC diagnostic pop

using IOReturn = int;
using addr64_t = uint64_t;
constexpr int kIOReturnSuccess = 0;
constexpr unsigned kIOMapReadOnly = 4, kIOMapCopybackCache = 8;
constexpr bool kOSBooleanFalse = false;
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)

class OSObject {
public:
    unsigned refs = 1;
    void retain() { assert(refs == 1); ++refs; }
    void release() { assert(refs == 2); --refs; }
};

class IOMemoryDescriptor : public OSObject {
public:
    explicit IOMemoryDescriptor(uint64_t address) : base(address) {}
    const uint64_t base;
    bool pinned = false;
    size_t getLength() const { return 507 * PAGE_SIZE; }
    int prepare() { assert(!pinned); pinned = true; return 0; }
    int complete() { assert(pinned); pinned = false; return 0; }
    uint64_t getPhysicalSegment(uint64_t offset, size_t *length, unsigned flags) {
        assert(pinned && flags == kIOMemoryMapperNone && offset < getLength() && !(offset % PAGE_SIZE));
        *length = PAGE_SIZE;
        return base + offset * 2;
    }
    IOMemoryMap *map(unsigned) { assert(false); return nullptr; }
};

class IOService {
public:
    void setProperty(const char *, bool) {}
};

using IOLock = bool;
using IOSimpleLock = bool;
IOLock *IOLockAlloc() { static bool lock; return &lock; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *lock) { assert(!*lock); *lock = true; }
void IOLockUnlock(IOLock *lock) { assert(*lock); *lock = false; }
IOSimpleLock *IOSimpleLockAlloc() { static bool lock; return &lock; }
bool IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock) { IOLockLock(lock); return true; }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, bool) { IOLockUnlock(lock); }
void IOLog(const char *, ...) {}
size_t allocation;
void *IOMallocData(size_t size) {
    assert(!allocation);
    allocation = size;
    return std::malloc(size);
}
void IOFreeData(void *address, size_t size) {
    assert(address && allocation == size);
    allocation = 0;
    std::free(address);
}
void IOSleep(unsigned ms);
bool PE_parse_boot_argn(const char *key, unsigned *out, size_t) {
    if (!strcmp(key, "q8b-gpu")) *out = 4;
    else if (!strcmp(key, "q8b-dpu")) *out = 3;
    else return false;
    return true;
}

using Irq = RadxaQ8BDpuIrq;
constexpr unsigned misrControl = 0x3b180, misrSignature = 0x3b184;
static IOSimpleLock *irqGuard;
struct Window : panel::Peer {
    IOMemoryMap *mapping = nullptr;
    bool stuckMonitor = false;
    bool open(uint64_t base, unsigned bytes) { return base == 0x0ae00000 && bytes == sizeof(words); }
    void write(unsigned offset, uint32_t value) {
        if (offset == Irq::intrClear) {
            reg(Irq::intrStatus) &= ~value;
            if (!reg(Irq::intrStatus)) reg(Irq::summary) = 0;
        } else if (offset == Irq::intrEn) {
            reg(offset) = value;
        } else if (offset == misrControl) {
            if (!stuckMonitor) reg(offset) = value;
        } else {
            if (offset == panel::src && value == gop) target = gop;
            if (offset == panel::ctlFlush && target != gop) assert(irqGuard && *irqGuard);
            panel::Peer::write(offset, value);
        }
    }
};

// 60 MHz gives exact ticks for both milliseconds and 60 Hz boundaries.
constexpr uint64_t msTicks = 60000, frameTicks = 1000000;
uint64_t now;
uint64_t mach_absolute_time() { return now; }
void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks * 1000 / 60; }
extern "C" uint64_t native_adreno_now_us() { return now / 60; }
extern "C" void flush_dcache64(addr64_t, unsigned, int) { assert(false); }

#define RADXA_Q8B_DPU_ASYNC_TEST
#include "../package/RadxaQ8BDpu.cpp"
// Include POSIX pipe() after the driver, which has a file-local object named pipe.
#include <sys/wait.h>
#include <unistd.h>

namespace {
// Define the stub in the same namespace as the driver's C-linkage declaration.
extern "C" { volatile uint32_t native_legacy_formats[10]; }

struct Buffer {
    OSObject surface;
    IOMemoryDescriptor memory;
    unsigned lease = 0;
    explicit Buffer(uint64_t pa) : memory(pa) {}
    void check(bool held) const {
        assert(memory.pinned == held && bool(lease) == held);
        assert(surface.refs == 1u + held && memory.refs == 1u + held);
    }
};
Buffer buffers[] = {Buffer(0x220000000ULL), Buffer(0x230000000ULL)};
unsigned produced, wakes, gopFrames;
uint32_t scanning = gop;
bool masked = true, stuckFlush, stallGopTrigger, stallGopDrain;
void (*isr)(void *);
void *contextArg;
}

extern "C" int radxa_q8b_gpu_scan_reserve(const uint64_t *pages, unsigned count, QcomMacosScanTicket *ticket) {
    auto &buffer = buffers[produced % 2];
    assert(buffer.memory.pinned && !buffer.lease && !ticket->serial && count == 2025);
    assert(pages[0] == buffer.memory.base);
    buffer.lease = ++produced;
    const uint64_t readyUs = native_adreno_now_us();
    *ticket = {42, produced, produced + 2, produced + 2, qcom_macos_scan_fingerprint(pages, count), readyUs, readyUs};
    return 0;
}

extern "C" void radxa_q8b_gpu_scan_release(const QcomMacosScanTicket *ticket) {
    const unsigned index = (ticket->serial - 1) % 2;
    auto &buffer = buffers[index];
    assert(buffer.lease == ticket->serial && !buffer.memory.pinned);
    const uint32_t iova = window + index * stride;
    assert(scanning != iova);
    if (scanning == gop) assert(masked && gopFrames >= 2 && !(peer.reg(cb) & 1));
    else assert(!peer.walk(iova));
    buffer.lease = 0;
}

extern "C" int armcpu_spi_attach(uint32_t id, bool edge, void (*handler)(void *), void *arg,
                                 uint32_t *config, uint64_t *) {
    assert(id == 115 && !edge && !isr);
    isr = handler;
    contextArg = arg;
    *config = 2;
    return 0;
}

extern "C" int armcpu_spi_mask(uint32_t id, bool mask) {
    assert(id == 115);
    masked = mask;
    return 0;
}

namespace {
void signalVblank(uint32_t extra = 0) {
    assert(!masked && (mdss.reg(Irq::intrEn) & Irq::vsync));
    mdss.reg(Irq::summary) = Irq::mdp;
    mdss.reg(Irq::intrStatus) = Irq::vsync | extra;
    isr(contextArg);
    assert(!mdss.reg(Irq::intrStatus));
}

void advance(uint64_t ticks, bool deliver = true) {
    const uint64_t end = now + ticks;
    while (now / frameTicks < end / frameTicks) {
        now += frameTicks - now % frameTicks;
        if (stallGopDrain && scanning == gop && gopFrames) continue;
        ++mdss.reg(panel::count);
        if (mdss.reg(misrControl) & 0x100) {
            mdss.reg(misrControl) |= 0x200;
            mdss.reg(misrSignature) = scanning;
        }
        if (!stuckFlush && !(stallGopTrigger && mdss.reg(panel::src) == gop)) {
            mdss.reg(panel::ctlFlush) &= ~4u;
            scanning = mdss.reg(panel::src);
        }
        gopFrames = scanning == gop ? gopFrames + 1 : 0;
        if (deliver && !masked) signalVblank();
    }
    now = end;
}

void queueFlip() {
    const unsigned index = produced % 2;
    auto &buffer = buffers[index];
    buffer.check(false);
    const uint32_t iova = window + index * stride;
    mdss.target = iova;
    assert(radxa_q8b_dpu_present(&buffer.surface, &buffer.memory, 7680, 0x42475241, 0, true) == 2);
    assert(mdss.reg(panel::src) == iova && (mdss.reg(panel::ctlFlush) & 4));
    assert(peer.walk(iova) == (buffer.memory.base | attributes));
    assert(!peer.walk(iova + frame));
    buffer.check(true);
    uint64_t stamp = 0;
    assert(radxa_q8b_dpu_complete(&stamp) == 0 && !stamp); // No post-arm IRQ yet.
    assert(radxa_q8b_dpu_generation() + 1 == produced);
}

void checkBothHeld() {
    for (unsigned i = 0; i < 2; ++i) {
        buffers[i].check(true);
        assert(peer.walk(window + i * stride) == (buffers[i].memory.base | attributes));
    }
}

void expectPending() {
    uint64_t stamp = 0;
    assert(radxa_q8b_dpu_complete(&stamp) == 0 && !stamp);
    assert(radxa_q8b_dpu_generation() + 1 == produced);
    checkBothHeld();
}

void confirmFlip(uint64_t first = 0) {
    const auto edgeTime = now - now % frameTicks;
    uint64_t stamp = 0, shown = 0;
    assert(radxa_q8b_dpu_complete(&stamp, &shown) == 1 && stamp == edgeTime);
    assert(shown == (first ? first : edgeTime));
    assert(radxa_q8b_dpu_generation() == produced);
    buffers[(produced - 1) % 2].check(true);
    buffers[produced % 2].check(false);
}

void completeFlip() {
    confirmFlip();
    radxa_q8b_dpu_retired();
}

void stream() {
    advance(frameTicks - now % frameTicks);
    const auto start = now;
    const auto firstIrq = snapshot().count;
    for (unsigned i = 0; i < 60; ++i) {
        queueFlip();
        advance(frameTicks);
        assert(wakes == i + 1);
        completeFlip();
    }
    assert(now - start == 1000 * msTicks && snapshot().count - firstIrq == 60);
    assert(completions == 60 && streak == 60 && longest == 60 && mdss.writes == 120);
    auto &same = buffers[1];
    assert(radxa_q8b_dpu_present(&same.surface, &same.memory, 7680, 0x42475241, 0, true) == 1);
    advance(frameTicks);
    assert(repeated == 1 && wakes == 60 && produced == 60 && radxa_q8b_dpu_generation() == 60);
}

void busyDuplicate(bool workerRan) {
    queueFlip();
    const unsigned previousWork = work;
    stuckFlush = true;
    advance(frameTicks);
    const auto busyTime = sheng_dpu_vblank_last_abs();
    stuckFlush = false;
    if (workerRan) expectPending();
    advance(msTicks);
    mdss.reg(panel::ctlFlush) &= ~4u;
    signalVblank();
    expectPending();
    assert(work == previousWork + 1 && sheng_dpu_vblank_last_abs() == busyTime);
    advance(frameTicks);
    completeFlip();
}

void lateAndCoalesced() {
    queueFlip();
    advance(frameTicks);
    advance(frameTicks, false); // Worker sees a newer physical frame than the saved IRQ.
    expectPending();
    advance(2 * frameTicks); // Two IRQs, a single work-loop dispatch.
    completeFlip();
    assert(snapshot().gaps == 1 && snapshot().duplicates == 2);
    assert(completions == 63 && streak == 1 && longest == 60);
}

void checkRestored() {
    assert(masked && !mdss.reg(Irq::intrEn) && scanning == gop && gopFrames >= 2);
    assert(pins == releases && !fallbacks);
    for (const auto &buffer : buffers) buffer.check(false);
    peer.checkRestored();
}

void watchdogTimeout() {
    stuckFlush = true;
    advance(90 * msTicks);
    assert(!radxa_q8b_dpu_cancel(true) && masked && timeouts == 1);
    checkBothHeld();
    uint64_t stamp = 0;
    assert(radxa_q8b_dpu_complete(&stamp) < 0 && !stamp);
    auto &same = buffers[0];
    assert(radxa_q8b_dpu_present(&same.surface, &same.memory, 7680, 0x42475241, 0, true) < 0);
    assert(!radxa_q8b_dpu_shutdown());
    checkBothHeld();
    assert(completions + 1 == produced && !fallbacks);
}

void shutdownTimeout() {
    assert(!radxa_q8b_dpu_shutdown()); // IRQs continue, but the worker never runs.
    assert(timeouts && stopped == 2);
    checkRestored();
    assert(completions + 1 == produced && !fallbacks);
}

void retryGopTrigger() {
    advance(frameTicks);
    stallGopTrigger = true;
    assert(!radxa_q8b_dpu_cancel(true) && !gopFrames && !draining && masked);
    checkBothHeld();
    stallGopTrigger = false;
    advance(frameTicks);
    assert(gopFrames == 1 && !radxa_q8b_dpu_shutdown());
    checkRestored();
}

void retryGopDrain() {
    advance(frameTicks);
    stallGopDrain = true;
    assert(!radxa_q8b_dpu_cancel(true) && gopFrames == 1 && draining && masked);
    checkBothHeld();
    stallGopDrain = false;
    assert(!radxa_q8b_dpu_shutdown() && !draining);
    checkRestored();
}

void retirementFailure() {
    const unsigned before = wakes;
    advance(frameTicks);
    assert(wakes == before + 1);
    confirmFlip();
    assert(publishing && !awaiting);

    // A VSync subscriber can still wake IOMFB while retireSwap is running.
    sheng_dpu_vblank_arm(true);
    advance(frameTicks);
    assert(wakes == before + 2);
    radxa_q8b_dpu_retired(false);
    assert(!publishing && failure == 58 && cancels == 1 && !timeouts);
    assert(disabled && !wake && !wakeOwner && !vsyncClient && !awaiting);
    assert(!uncertain && !attached && !front && !pending);
    checkRestored();
    advance(frameTicks);
    assert(wakes == before + 2 && completions == produced && radxa_q8b_dpu_generation() == produced);

    // The physical latch stands. Report the failed publication even after a clean GOP handoff.
    char row[512], vblank[384];
    assert(radxa_q8b_dpu_status(row, sizeof row, vblank, sizeof vblank));
    assert(strstr(row, " mode=3 rc=58 ") && strstr(vblank, " err=0/0/0/1 "));
    assert(radxa_q8b_dpu_shutdown());
    assert(radxa_q8b_dpu_status(row, sizeof row, vblank, sizeof vblank));
    assert(!vblank[0] && strstr(row, " mode=3 rc=58 stop=1 base=c6200000 "));
    char summary[80];
    snprintf(summary, sizeof summary, " vb=%u/%u/%u/1/1", snapshot().count, produced, repeated);
    assert(strstr(row, summary));
}

void beginCapture() {
    advance(frameTicks);
    completeFlip();
    diagnostic = true;
    radxa_q8b_dpu_motion(42, 1);
    char text[256];
    unsigned cursor = 0;
    assert(!radxa_q8b_dpu_pixels(text, sizeof text, &cursor) && streaming && pixels);
    advance(3 * frameTicks);
    assert(sampled == 1 && !missing);
}

void delayedRetirement() {
    beginCapture();
    const auto initialFrame = snapshot().edge.frame;
    const auto initialSource = scanning;
    queueFlip();
    advance(3 * frameTicks);
    checkBothHeld();
    assert(sampled == 4 && !missing && completions + 1 == produced);
    assert(pixels[1].crc == initialSource && pixels[1].image.generation == completions);
    for (unsigned i : {2u, 3u}) {
        const Pixel &pixel = pixels[i];
        assert(pixel.crc == scanning && scanning != initialSource);
        assert(pixel.image.frame == initialFrame + 1 && pixel.image.generation == produced);
        assert(!pixel.image.times.returned);
    }
    confirmFlip(now - now % frameTicks - 2 * frameTicks);
    radxa_q8b_dpu_retired();
    advance(frameTicks);
    assert(pixels[4].image.times.returned && pixels[4].image.frame == initialFrame + 1);
    radxa_q8b_dpu_motion(42, 0);
    char slot[1024], retry[1024];
    unsigned next = 0, again = 0;
    assert(radxa_q8b_dpu_pixels(slot, 224, &next) && next == 1 && !exported);
    assert(!streaming && !monitor.owned() && !mdss.reg(misrControl));
    assert(radxa_q8b_dpu_pixels(retry, 224, &again) && !strcmp(slot, retry) && next == again);
    radxa_q8b_dpu_pixels_commit(next);
    assert(exported == 1 && pixels);
    assert(radxa_q8b_dpu_pixels(slot, sizeof slot, &next) && next == sampled);
    radxa_q8b_dpu_pixels_commit(next);
    assert(exported == sampled && !pixels && !allocation);
    assert(radxa_q8b_dpu_shutdown());
    checkRestored();
}

void coalescedTiming() {
    // Resident mode has no MISR stream or pixel ring. Only the first clean
    // boundary can supply an earlier presentation timestamp.
    assert(!diagnostic && !pixels);
    advance(frameTicks);
    const auto first = sheng_dpu_vblank_last_abs();
    advance(2 * frameTicks);
    confirmFlip(first);
    radxa_q8b_dpu_retired();
    queueFlip();
    advance(frameTicks);
    stuckFlush = true;
    mdss.reg(panel::ctlFlush) |= 4;
    advance(frameTicks);
    stuckFlush = false;
    advance(frameTicks);
    completeFlip(); // Contradictory edge discards the earlier candidate.
    assert(radxa_q8b_dpu_shutdown());
    checkRestored();
}

void monitorFailure() {
    beginCapture();
    mdss.stuckMonitor = true;
    radxa_q8b_dpu_motion(42, 0);
    char slot[512];
    unsigned next = 0;
    assert(radxa_q8b_dpu_pixels(slot, sizeof slot, &next));
    radxa_q8b_dpu_pixels_commit(next);
    assert(!streaming && !diagnostic && monitor.owned() && !allocation);
    assert(!radxa_q8b_dpu_shutdown() && stopped == 2 && failure && monitor.owned());
    checkRestored();
}

void ambiguousTrigger() {
    beginCapture();
    mdss.edgeOnFlush = true;
    queueFlip();
    mdss.edgeOnFlush = false;
    mdss.reg(panel::ctlFlush) &= ~4u;
    signalVblank();
    expectPending();
    assert(missing == 1);
    advance(frameTicks);
    completeFlip();
    assert(radxa_q8b_dpu_shutdown());
    checkRestored();
}

enum class Worker { Idle, Waiting, Publishing, Rejecting, Retired };
Worker worker;

// Round 156 had one outstanding request when IOMFB tore down the queue.
void postLastSwap() {
    while (produced < 616) {
        advance(frameTicks);
        completeFlip();
        queueFlip();
    }
    assert(submitted == 616 && latched == 615 && completions == 615);
    checkBothHeld();
}

void checkClosedOffers(int expected) {
    auto &next = buffers[produced % 2];
    const auto writes = mdss.writes;
    assert(radxa_q8b_dpu_present(&next.surface, &next.memory, 7680, 0x42475241, 0, true) == expected);
    assert(radxa_q8b_dpu_present(nullptr, nullptr, 0, 0, 0, false) == expected);
    assert(mdss.writes == writes && !fallbacks);
}

void revokedHead() {
    postLastSwap();
    advance(frameTicks); // Even a clean IRQ cannot stand in for the family's work loop.
    assert(radxa_q8b_dpu_cancel(false) && failure == 57 && cancels == 1);
    radxa_q8b_dpu_quiesce();
    checkClosedOffers(-1);
    assert(!radxa_q8b_dpu_shutdown() && stopped == 2 && timeouts == 1);
    assert(submitted == 616 && latched == 615 && completions == 615);
    checkRestored();
}

void timedReboot() {
    postLastSwap();
    worker = Worker::Waiting;
    radxa_q8b_dpu_quiesce();
    assert(worker == Worker::Retired && closing && !pending && !publishing);
    assert(!masked && !stopped && attached && front && front->iova == scanning);
    checkClosedOffers(kRadxaQ8BDpuQuiesced);
    assert(submitted == 616 && latched == 616 && completions == 616);
    assert(pins == 616 && releases == 615);
    buffers[1].check(true);
    buffers[0].check(false);
    assert(radxa_q8b_dpu_shutdown() && stopped == 1 && !failure && !timeouts && !cancels);
    checkClosedOffers(-1);
    assert(submitted == 616 && pins == 616);
    checkRestored();
}

void faultAfterDrain() {
    advance(frameTicks);
    completeFlip();
    radxa_q8b_dpu_quiesce();
    checkClosedOffers(kRadxaQ8BDpuQuiesced);
    peer.reg(cb + 0x58) |= 8; // CB4 fault after retirement.
    checkClosedOffers(-1);
    assert(dma.faults() == 8);
    assert(radxa_q8b_dpu_shutdown() && faults == 8);
    checkRestored();
}

void underrunAfterDrain() {
    advance(frameTicks);
    completeFlip();
    radxa_q8b_dpu_quiesce();
    signalVblank(Irq::underrun);
    assert(snapshot().underruns == 1 && !radxa_q8b_dpu_vblank_active());
    checkClosedOffers(-1);
    assert(radxa_q8b_dpu_shutdown() && snapshot().underruns == 1);
    checkRestored();
}

void lateWorker() {
    const auto first = now - now % frameTicks + frameTicks;
    radxa_q8b_dpu_quiesce();
    assert(timeouts == 1 && pending && !masked && !stopped);
    checkBothHeld();
    confirmFlip(first);
    radxa_q8b_dpu_retired();
    radxa_q8b_dpu_quiesce();
    checkClosedOffers(-1);
    assert(!radxa_q8b_dpu_shutdown() && stopped == 2 && failure == 41 && timeouts == 1);
    checkRestored();
}

void rejectedDuringQuiesce() {
    advance(frameTicks);
    confirmFlip();
    worker = Worker::Rejecting;
    radxa_q8b_dpu_quiesce();
    assert(!publishing && failure == 58 && cancels == 1 && !timeouts);
    checkClosedOffers(-1);
    assert(!radxa_q8b_dpu_shutdown() && stopped == 2);
    checkRestored();
}

// Fork the same posted flip for terminal outcomes. The driver owns boot-lifetime globals.
void terminalCases() {
    for (auto scenario : {watchdogTimeout, shutdownTimeout, retryGopTrigger, retryGopDrain, retirementFailure,
                          delayedRetirement, coalescedTiming, monitorFailure, ambiguousTrigger,
                          revokedHead, timedReboot, faultAfterDrain, underrunAfterDrain,
                          lateWorker, rejectedDuringQuiesce}) {
        const auto child = fork();
        assert(child >= 0);
        if (!child) {
            scenario();
            _exit(0);
        }
        int status = 0;
        assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    }
}
} // namespace

void IOSleep(unsigned ms) {
    const auto before = wakes;
    advance(ms * msTicks);
    if (ms != 1 || masked) return;
    if (worker == Worker::Waiting && wakes != before) {
        assert(closing && pending && !publishing);
        checkClosedOffers(-1);
        checkBothHeld();
        confirmFlip();
        worker = Worker::Publishing;
    } else if (worker == Worker::Publishing || worker == Worker::Rejecting) {
        assert(closing && publishing && !pending);
        checkClosedOffers(-1);
        radxa_q8b_dpu_retired(worker == Worker::Publishing);
        // Round 183: finishRadxaQ8B kicks the next head before the drain thread wakes.
        checkClosedOffers(worker == Worker::Publishing ? kRadxaQ8BDpuQuiesced : -1);
        worker = Worker::Retired;
    }
}

int main() {
    peer.reset();
    IOService service;
    assert(!radxa_q8b_dpu_vblank_active());
    radxa_q8b_dpu_init(&service);
    irqGuard = irqLock;
    assert(!failure && !diagnostic && !masked && radxa_q8b_dpu_vblank_active());
    assert(sheng_dpu_vblank_register([](void *owner) { ++*static_cast<unsigned *>(owner); }, &wakes) == 0);
    stream();
    busyDuplicate(true);
    busyDuplicate(false);
    lateAndCoalesced();
    queueFlip();
    terminalCases();
    worker = Worker::Waiting;
    assert(radxa_q8b_dpu_shutdown() && worker == Worker::Retired);
    assert(submitted == 64 && completions == submitted && radxa_q8b_dpu_generation() == submitted);
    assert(!failure && !timeouts && !cancels);
    assert(radxa_q8b_dpu_shutdown() && !radxa_q8b_dpu_vblank_active());
    checkRestored();
    puts("PASS Q8B async: 60 simulated frames, duplicate, late/coalesced IRQ, timeout, retirement failure and timed reboot");
}
