// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP MDSS0. All offsets include the 0x1000 MDP subregion.
#include "RadxaQ8BDpu.h"
#include "RadxaQ8BDpuIrq.h"
#include "RadxaQ8BDpuPipe.h"
#include "RadxaQ8BDpuMisr.h"
#include "RadxaQ8BDpuSmmu.h"
#include "RadxaQ8BScanout.h"
#include "RadxaQ8BTypeCMirror.h"
#ifdef RADXA_Q8B_DPU_ASYNC_TEST
// The standalone host peer includes this driver as a single translation unit.
#include "RadxaQ8BTypeCMirror.cpp"
#endif
#ifndef RADXA_Q8B_DPU_ASYNC_TEST
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#endif

namespace {
#ifndef RADXA_Q8B_DPU_ASYNC_TEST
struct Window {
    uint32_t writes;
    IOMemoryMap *mapping;
    volatile uint32_t *words;

    bool open(uint64_t base, unsigned bytes) {
        IODeviceMemory *range = IODeviceMemory::withRange(base, bytes);
        if (!range) return false;
        mapping = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        if (!mapping || mapping->getLength() != bytes || !mapping->getVirtualAddress()) {
            OSSafeReleaseNULL(mapping);
            return false;
        }
        words = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
        return true;
    }

    void write(unsigned offset, uint32_t value) {
        words[offset / 4] = value;
        asm volatile("dsb sy" ::: "memory");
        // Count only scanout programming. IRQ acknowledge runs concurrently.
        if (offset == RadxaQ8BDpuPipe::sspp + 0x14 || offset == RadxaQ8BDpuPipe::ctl + 0x18) ++writes;
    }

    uint32_t read(unsigned offset) const {
        const uint32_t v = words[offset / 4];
        asm volatile("dsb sy" ::: "memory");
        return v;
    }
};
#endif

Window mdss;
Window pingpong, vbif;
using Mirror = RadxaQ8BTypeCMirror;
Mirror mirrors[] = {Mirror(0), Mirror(1)};
unsigned mode, version, initial, pitch, offered;
extern "C" volatile uint32_t native_legacy_formats[10];

void inspectDisplay() {
    version = mdss.read(0);
    IOLog("[Q8B] MDSS version=%x mdp=%x\n", version, mdss.read(0x1000));
    for (unsigned i = 0; i < 8; ++i) {
        unsigned b = (i < 4 ? 0x5000 : 0x25000) + (i % 4) * 0x2000;
        uint32_t pa = mdss.read(b + 0x14);
        if (pa) {
            IOLog("[Q8B] SSPP %x src=%x/%x dst=%x/%x addr=%x stride=%x fmt=%x/%x op=%x sw=%x rect=%x\n",
                  b, mdss.read(b), mdss.read(b+8), mdss.read(b+12), mdss.read(b+16), pa,
                  mdss.read(b+0x24), mdss.read(b+0x30), mdss.read(b+0x34), mdss.read(b+0x38),
                  mdss.read(b+0x70), mdss.read(b+0x170));
        }
    }
    for (unsigned i = 0; i < 6; ++i) {
        unsigned b = 0x16000 + i * 0x1000;
        uint32_t active = mdss.read(b+0xf4);
        uint32_t lm = mdss.read(0x45004 + i * 0x1000);
        if (active || lm) {
            IOLog("[Q8B] CTL %u intf=%x lm=%x layers=%x/%x/%x/%x/%x/%x ext=%x/%x/%x top=%x flush=%x fetch=%x/%x/%x\n",
                  i, active, lm, mdss.read(b), mdss.read(b+4), mdss.read(b+8), mdss.read(b+12),
                  mdss.read(b+16), mdss.read(b+0x24), mdss.read(b+0x48), mdss.read(b+0x78),
                  mdss.read(b+0xa8), mdss.read(b+0x14), mdss.read(b+0x18), mdss.read(b+0xfc),
                  mdss.read(b+0x12c), mdss.read(b+0x130));
        }
    }
    initial = mdss.read(0x3b0ac);
    IOLog("[Q8B] INTF6 en=%x mux=%x/%x cfg=%x hsync=%x vsync=%x counters=%x frame=%x line=%x\n",
          mdss.read(0x3b000), mdss.read(0x3b25c), mdss.read(0x3b26c), mdss.read(0x3b004),
          mdss.read(0x3b008), mdss.read(0x3b00c), mdss.read(0x3b0a8), initial, mdss.read(0x3b0b0));
    Window io = {};
    if (io.open(0x15000000, 0x100000) && io.read(0x810) == 0x84021000 && io.read(0xc10) == 4) {
        IOLog("[Q8B] MDSS SMMU id=%x/%x/%x route=%x/%x CB4=%x/%x sctlr=%x table=%u tcr=%x/%x mair=%x fsr=%x gfsr=%x\n",
              io.read(0x20), io.read(0x24), io.read(0x28), io.read(0x810), io.read(0xc10),
              io.read(0x1010), io.read(0x1810), io.read(0x84000),
              unsigned((io.read(0x84020) | io.read(0x84024)) != 0),
              io.read(0x84030), io.read(0x84010), io.read(0x84038),
              io.read(0x84058), io.read(0x48));
    }
    OSSafeReleaseNULL(io.mapping);
    IOSleep(40);
    IOLog("[Q8B] INTF6 frame=%x line=%x\n", mdss.read(0x3b0ac), mdss.read(0x3b0b0));
}

// The IOMFB work loop serializes submissions. This lock also covers diagnostic
// readers and the power coordinator. The GPU never calls back with its lock held.
extern "C" uint64_t native_adreno_now_us();
extern "C" void flush_dcache64(addr64_t, unsigned, int);
IOLock *displayLock;
RadxaQ8BDpuPipe pipe;
RadxaQ8BDpuSmmu dma;
constexpr unsigned kPageCount = RadxaQ8BDpuSmmu::kFramePages;
constexpr uint32_t kBgra = 0x42475241;
static_assert(RadxaQ8BDpuPipe::bytes == RadxaQ8BDpuSmmu::kFrameBytes);
static_assert(RadxaQ8BDpuPipe::gop == RadxaQ8BDpuSmmu::kGop);

struct Slot {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    QcomMacosScanTicket ticket;
    uint32_t iova, identity, mapped, format;
    uint64_t pages[kPageCount];
};
Slot slots[2];
Slot *front, *pending;
IOMemoryMap *reader;
uint64_t verifiedPages[kPageCount];
unsigned pins, releases, submitted, latched, repeated, fallbacks, latchErrors, producerErrors, stopped;
int failure;
uint32_t faults, finalBase, drainFrame;
bool attached, uncertain, draining, diagnostic, closing, publishing, quiesceFailed;

// The ArmCpu route lives until reset. Only irqLock is taken by the ISR.
// Process-context code can take it under displayLock, never in reverse.
extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
constexpr uint32_t kMdssIntid = 32 + 83;
IOSimpleLock *irqLock;
RadxaQ8BDpuIrq irq;
struct Interrupt {
    RadxaQ8BDpuPipe::Edge edge;
    uint64_t time;
    uint32_t count, gaps, duplicates, underruns, foreign;
};
Interrupt latest;
void (*wake)(void *);
void *wakeOwner;
bool routed, disabled, vsyncClient, awaiting;
uint32_t baseline, consumed, work, completions, timeouts, cancels;
uint32_t lastFlip, streak, longest;
// One in-flight trigger. An IRQ may be coalesced while the work loop is
// busy. Preserve the earliest reliable presentation independently of the
// later IRQ that authorizes returning the buffer.
struct Posted {
    uint32_t frame, source;
    uint64_t first;
    bool ambiguous;
};
Posted posted;

// INTF6 reports the completed scan. The next scan can start several frames
// before the work loop finishes returning the old producer's lease.
struct PresentTimes {
    uint64_t write, completed, offered, acquired, armed, returned;
};
struct Visible {
    uint32_t generation, fence, frame;
    PresentTimes times;
};
struct Pixel {
    uint64_t time;
    uint32_t frame, crc;
    Visible image;
};
constexpr unsigned kSamples = 512; // > two extended BootLog periods at 60 Hz
Pixel *pixels;
RadxaQ8BDpuMisr monitor;
unsigned motionPid, sampled, exported, missing;
bool streaming;
Visible visible, armedImage;

// The display lock protects begin/end against both the still-frame diagnostic
// and a new submission. The primary interrupt can only read an active stream.
void updateMonitor(bool allow) {
    if (mode != 3 || !diagnostic || !irqLock) return;
    const bool wanted = allow && latched >= 64 && __atomic_load_n(&motionPid, __ATOMIC_ACQUIRE);
    if (wanted == streaming) return;
    if (wanted && !pixels) {
        pixels = static_cast<Pixel *>(IOMallocData(kSamples * sizeof(Pixel)));
        if (!pixels) return;
    }
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const uint32_t endFrame = latest.edge.frame;
    if (wanted) {
        streaming = monitor.begin(mdss, pipe);
        if (streaming) {
            visible = {latched, front->ticket.target, lastFlip, {}};
        } else if (monitor.owned()) {
            diagnostic = false;
        }
    } else {
        streaming = false;
        if (!monitor.end(mdss)) diagnostic = false;
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    if (wanted && streaming)
        IOLog("[Q8B] stream begin hw=%u ctl=%x idle=%x\n", monitor.armed, monitor.control, monitor.original);
    if (!wanted)
        IOLog("[Q8B] stream end hw=%u samples=%u missing=%u restore=%x/%x\n",
              endFrame, sampled, missing, monitor.original, monitor.restored);
}

void observeScan(const RadxaQ8BDpuPipe::Edge &edge, uint64_t timestamp, uint32_t step) {
    if (streaming && edge.frame - monitor.armed > 2) {
        uint32_t crc;
        if (sampled - exported >= kSamples || !monitor.stream(mdss, edge.frame, crc))
            ++missing;
        else
            pixels[sampled++ % kSamples] = {timestamp, edge.frame, crc, visible};
    }
    // Attribute the next CRC to the first stable post-arm hardware edge.
    // This observation cannot retire a swap or release either mapping.
    if (!awaiting) return;
    if (step != 1) posted.ambiguous = true;
    if (edge.source != posted.source || (edge.flush & RadxaQ8BDpuPipe::flushMask)) {
        if (posted.first) posted.ambiguous = true;
        return;
    }
    // A trigger spanning this very edge cannot identify which image went
    // live first. Keep both leases and invalidate the diagnostic stream.
    const uint32_t delta = edge.frame - posted.frame;
    if (!delta || delta >= 0x80000000u || edge.frame != edge.end) {
        posted.ambiguous = true;
        if (streaming) ++missing;
        return;
    }
    if (posted.first) return;
    posted.first = timestamp;
    if (streaming) {
        visible = armedImage;
        visible.frame = edge.frame;
    }
}

void vblank(void *) {
    const uint64_t timestamp = mach_absolute_time();
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    if (!irq.active) {
        armcpu_spi_mask(kMdssIntid, true);
        IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
        return;
    }
    const auto bits = irq.ack(mdss);
    if (bits & RadxaQ8BDpuIrq::underrun) ++latest.underruns;
    if (bits & RadxaQ8BDpuIrq::vsync) {
        const auto edge = RadxaQ8BDpuPipe::capture(mdss);
        const uint32_t delta = edge.frame - latest.edge.frame;
        if (latest.count && !delta) {
            // A second delivery in this frame cannot revise a busy edge.
            ++latest.duplicates;
        } else {
            if (latest.count) {
                if (delta < 0x80000000u) latest.gaps += delta - 1;
                else ++latest.foreign;
            }
            latest.edge = edge;
            latest.time = timestamp;
            observeScan(edge, timestamp, delta);
        }
        ++latest.count;
    }
    if (irq.fault || !bits || latest.foreign) {
        if (!(bits & RadxaQ8BDpuIrq::underrun)) ++latest.foreign;
        armcpu_spi_mask(kMdssIntid, true);
    }
    if (wake && (vsyncClient || awaiting)) wake(wakeOwner);
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
}

Interrupt snapshot() {
    if (!irqLock) return {};
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const Interrupt result = latest;
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    return result;
}

bool stopInterrupts() {
    if (!routed) return monitor.end(mdss);
    updateMonitor(false);
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const bool masked = armcpu_spi_mask(kMdssIntid, true) == kIOReturnSuccess;
    disabled = irq.disable(mdss) && masked;
    const bool restored = monitor.end(mdss);
    wake = nullptr;
    wakeOwner = nullptr;
    awaiting = vsyncClient = false;
    posted = {};
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    return disabled && restored;
}

int startInterrupts() {
    irqLock = IOSimpleLockAlloc();
    if (!irqLock || !irq.probe(mdss)) return 50;
    uint32_t config = 0;
    const IOReturn rc = armcpu_spi_attach(kMdssIntid, false, vblank, nullptr, &config, nullptr);
    if (rc != kIOReturnSuccess) {
        IOLog("[Q8B] INTF6 attach=%x\n", rc);
        return 51;
    }
    routed = true;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const bool enabled = armcpu_spi_mask(kMdssIntid, true) == kIOReturnSuccess &&
                         (config & 6u) == 2u && irq.enable(mdss) &&
                         armcpu_spi_mask(kMdssIntid, false) == kIOReturnSuccess;
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    if (!enabled) return 52;
    IOSleep(65);
    const Interrupt sample = snapshot();
    IOLog("[Q8B] INTF6 intid=%u cfg=%x irq=%u frame=%u line=%u src=%x flush=%x\n",
          kMdssIntid, config, sample.count, sample.edge.frame, mdss.read(RadxaQ8BDpuPipe::intf + 0xb0),
          sample.edge.source, sample.edge.flush);
    if (sample.underruns || sample.foreign || sample.count < 2 || sample.count == sample.duplicates + 1)
        return 53;
    return 0;
}

int prepareMirrors() {
    // A port that lost its timing must stop fetching before a new arm.
    // Keep all potentially sleeping operations outside the ISR lock.
    for (unsigned i = 0; i < Mirror::count; ++i) {
        const bool active = mirrors[i].running();
        if (!mirrors[i].prepare(pipe.current)) return 60;
        if (active && !mirrors[i].running())
            IOLog("[Q8B] DPU DP%u lost scanout before flip=%u\n", i, submitted + 1);
    }
    return 0;
}

// Serialize the MMIO trigger and IRQ baseline. The ISR must never observe
// the new address with the previous generation's ownership record.
int submitFlip(Slot &next, PresentTimes &times) {
    if (int rc = prepareMirrors()) return rc;
    const bool async = mode == 3;
    const auto flags = async ? IOSimpleLockLockDisableInterrupt(irqLock) : 0;
    int result = 0;
    if (async && (!irq.active || !wake || latest.foreign || latest.underruns)) {
        result = 54;
    } else if (!pipe.submit(mdss, next.iova)) {
        result = 23;
    } else {
        for (auto &mirror : mirrors) mirror.arm(next.iova);
        ++submitted;
        pending = &next;
        if (async) {
            baseline = latest.count - latest.duplicates;
            posted = {pipe.frame, next.iova, 0, false};
            awaiting = true;
            if (streaming) {
                times.armed = native_adreno_now_us();
                armedImage = {submitted, next.ticket.target, pipe.frame, times};
            }
        }
    }
    if (async) IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    return result;
}

bool describe(Slot &slot, OSObject *surface, IOMemoryDescriptor *memory) {
    if (slot.memory || memory->getLength() < RadxaQ8BDpuPipe::bytes ||
        memory->getLength() > RadxaQ8BDpuSmmu::kSlotBytes || memory->prepare() != kIOReturnSuccess)
        return false;
    surface->retain();
    memory->retain();
    slot.surface = surface;
    slot.memory = memory;
    ++pins;
    // A descriptor can coalesce adjacent physical pages. Slice every run into
    // 4 KiB leaves, excluding the alignment tail of the final 16 KiB CPU page.
    unsigned index = 0;
    while (index < kPageCount) {
        IOByteCount length = 0;
        const uint64_t pa = memory->getPhysicalSegment(uint64_t(index) * 4096, &length, kIOMemoryMapperNone);
        if (!pa || (pa & 4095) || length < 4096 || (length & 4095)) return false;
        for (uint64_t off = 0; off < length && index < kPageCount; off += 4096)
            slot.pages[index++] = pa + off;
    }
    slot.identity = qcom_macos_scan_fingerprint(slot.pages, kPageCount);
    return slot.identity != 0;
}

bool releaseSlot(Slot &slot) {
    if (!slot.memory) return true;
    if (slot.iova && !dma.unmap(unsigned(&slot - slots))) return false;
    slot.iova = 0;
    if (slot.memory->complete() != kIOReturnSuccess) return false;
    if (slot.ticket.serial) radxa_q8b_gpu_scan_release(&slot.ticket);
    slot.ticket = {};
    OSSafeReleaseNULL(slot.memory);
    OSSafeReleaseNULL(slot.surface);
    ++releases;
    return true;
}

// A flush can become visible at the boundary before all prior reads finish.
// Require the new address for an additional physical refresh before unpinning.
bool waitLatch() {
    const uint64_t start = native_adreno_now_us();
    // A newly posted trigger supersedes the old drain. A retry after
    // confirmation must resume from the original accepted frame.
    if (pipe.pending) draining = false;
    for (unsigned attempt = 0; attempt < 100 && native_adreno_now_us() - start < 90000; ++attempt) {
        if (!draining && pipe.confirm(mdss)) {
            drainFrame = pipe.frame;
            draining = true;
        }
        if (draining && mdss.read(RadxaQ8BDpuPipe::intf + 0xac) != drainFrame && pipe.validate(mdss) &&
            pipe.frame != drainFrame && pipe.frame - drainFrame < 0x80000000u) {
            draining = false;
            return true;
        }
        IOSleep(1);
    }
    ++latchErrors;
    IOLog("[Q8B] DPU timeout phase=%u current=%x pending=%x src=%x flush=%x frame=%u/%u line=%u\n",
          pipe.phase, pipe.current, pipe.pending, mdss.read(RadxaQ8BDpuPipe::sspp + 0x14),
          mdss.read(RadxaQ8BDpuPipe::ctl + 0x18), drainFrame, pipe.frame, pipe.line);
    return false;
}

bool restore() {
    if (!attached) return !uncertain;
    // Quiesce both readers, even when only one failed. A failed stop
    // retains CB4 and both producer leases for a later clocked retry.
    bool quiet = true;
    for (auto &mirror : mirrors)
        if (!mirror.disable()) quiet = false;
    if (!quiet) return false;
    // A timeout, cancellation or shutdown can race a posted trigger. Do not
    // overwrite a live FLUSH. Retain both leases through the GOP drain.
    if (pipe.pending && pipe.pending != RadxaQ8BDpuPipe::gop) {
        for (unsigned n = 0; n < 90 && !pipe.confirm(mdss); ++n) IOSleep(1);
    }
    if (!pipe.restore(mdss) || ((pipe.pending || draining) && !waitLatch()) || pipe.current != RadxaQ8BDpuPipe::gop)
        return false;
    // If translation recovery failed, leave all potentially referenced memory
    // pinned. TLB synchronization is required even after the address changes.
    faults |= dma.faults();
    if (!dma.restore()) return false;
    for (auto &slot : slots) {
        slot.iova = 0;
        if (!releaseSlot(slot)) return false;
    }
    front = pending = nullptr;
    attached = false;
    return true;
}

int acquireProducer(Slot &slot) {
    const uint64_t start = native_adreno_now_us();
    int rc = 1;
    unsigned polls = 0;
    for (; polls < 250 && native_adreno_now_us() - start < 250000; ++polls) {
        rc = radxa_q8b_gpu_scan_reserve(slot.pages, kPageCount, &slot.ticket);
        if (rc != 1) break;
        IOSleep(1);
    }
    const auto &ticket = slot.ticket;
    if (rc || !ticket.serial || !ticket.writer || ticket.target <= 2 ||
        ticket.done < ticket.target || ticket.fingerprint != slot.identity ||
        (front && ticket.target <= front->ticket.target)) {
        ++producerErrors;
        IOLog("[Q8B] DPU producer rc=%d ws=%u serial=%u hash=%x/%x fence=%u/%u old=%u wait=%u/%llu\n",
              rc, ticket.writer, ticket.serial, slot.identity, ticket.fingerprint,
              ticket.target, ticket.done, front ? front->ticket.target : 0, polls, native_adreno_now_us() - start);
        return 30 + (rc < 0 ? -rc : rc);
    }
    return 0;
}

// Sample the pixel stream after the mixer on a handful of RAM-trial frames.
// Hold the same surface across two acquisitions to check stability, and
// sample later frames for change. Never touch a MISR owned by firmware.
void sampleOutput(bool captured) {
    if (!diagnostic) return;
    if (!captured && latched != 1 && latched != 4 && latched != 16 && latched != 64) return;
    if (streaming) updateMonitor(false);
    if (monitor.owned()) return;
    // Keep logging out of the gap between two independent arms. Their
    // shared boundary is checked by the replay against the physical clock.
    struct Record {
        uint32_t armed, frame, control, signature, original, restored, address;
        uint32_t discarded, finalFrame, finalControl, phase;
        bool retried, ok;
    } results[2];
    // Both promote() and the export path hold displayLock and the front
    // producer lease. Discard a read straddling VBlank and revalidate the
    // same pixels on the immediately following frame, once per arm.
    const auto boundary = RadxaQ8BDpuMisr::Boundary::ReadNext;
    unsigned count = 0;
    for (auto &record : results) {
        const bool armed = monitor.begin(mdss, pipe);
        // INTF6 may still report ENABLE without READY on the second edge.
        // Allow three periods before reading the diagnostic signature.
        if (armed) IOSleep(55);
        const bool ok = armed && monitor.sample(mdss, boundary);
        record = {monitor.armed, monitor.frame, monitor.control, monitor.signature,
                  monitor.original, monitor.restored, monitor.address, monitor.discardedFrame,
                  monitor.finalFrame, monitor.finalControl, pipe.phase, monitor.retried, ok};
        ++count;
        if (monitor.owned()) {
            diagnostic = false;
            break;
        }
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto &sample = results[i];
        if (!sample.ok || sample.retried)
            IOLog("[Q8B] INTF6 still generation=%u phase=%u retry=%u discarded=%u hw=%u/%u ctl=%x/%x ok=%u\n",
                  latched, sample.phase, unsigned(sample.retried), sample.discarded, sample.frame,
                  sample.finalFrame, sample.control, sample.finalControl, unsigned(sample.ok));
        IOLog("[Q8B] DPU MISR generation=%u addr=%x fp=%08x fence=%u ok=%u hw=%u/%u ctl=%x crc=%08x restore=%x/%x shot=%u\n",
              latched, sample.address, front->identity, front->ticket.target, unsigned(sample.ok),
              sample.armed, sample.frame, sample.control, sample.signature, sample.original, sample.restored,
              unsigned(captured));
    }
}

int retireFront(uint32_t address) {
    // The INTF6 edge only authorizes retiring HDMI. The two other timing
    // engines can have different phases, even at exactly the same rate.
    for (unsigned i = 0; i < Mirror::count; ++i) {
        const bool active = mirrors[i].running();
        if (!mirrors[i].retire(address)) return 61;
        if (active && !mirrors[i].running())
            IOLog("[Q8B] DPU DP%u isolated on flip=%u\n", i, submitted);
    }
    if (!dma.ready()) return 24;
    if (front && !releaseSlot(*front)) return 25;
    front = nullptr;
    return 0;
}

// WindowServer blanks with an empty swap. IOMFB paints the GOP black,
// then submits normal IOSurfaces on wake. Keep the live timing engines,
// vblank IRQ and SMMU mappings for that next swap.
int presentBlank() {
    if (pending) return 27;
    if (!front) return 0;
    updateMonitor(false);
    if (int rc = prepareMirrors()) return rc;
    if (!pipe.restore(mdss)) return 23;
    for (auto &mirror : mirrors) mirror.arm(RadxaQ8BDpuPipe::gop);
    if (!waitLatch()) return 24;
    return retireFront(RadxaQ8BDpuPipe::gop);
}

int promote(Slot &next) {
    if (int rc = retireFront(next.iova)) return rc;
    front = &next;
    pending = nullptr;
    __atomic_add_fetch(&latched, 1u, __ATOMIC_RELEASE);
    if (latched <= 3)
        IOLog("[Q8B] DPU latched=%u frame=%u addr=%x hash=%08x/%08x/%08x fence=%u/%u\n",
              latched, pipe.frame, next.iova, next.identity, next.mapped,
              next.ticket.fingerprint, next.ticket.target, next.ticket.done);
    sampleOutput(false);
    return 0;
}

int flip(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride, uint32_t format,
         uint32_t planes, bool fullscreen) {
    if (pending) return 27;
    if (!fullscreen || !surface || !memory || stride != RadxaQ8BDpuPipe::stride ||
        format != kBgra || planes) {
        IOLog("[Q8B] DPU layout full=%u surface=%u memory=%u stride=%llu format=%x planes=%u\n",
              unsigned(fullscreen), unsigned(surface != nullptr), unsigned(memory != nullptr),
              stride, format, planes);
        return 20;
    }
    // IOMFB can present its current IOSurface twice. It still owns the same
    // writer lease. Retire just the request, with no new fence, flip or pin.
    if (front && front->memory == memory && front->surface == surface) {
        if (front->iova != pipe.current || !pipe.validate(mdss) ||
            !dma.verify(unsigned(front - slots), front->pages, kPageCount)) return 26;
        if (++repeated <= 3)
            IOLog("[Q8B] DPU repeat=%u generation=%u frame=%u fence=%u\n",
                  repeated, latched, pipe.frame, front->ticket.target);
        return 0;
    }
    const unsigned index = front == &slots[0] ? 1 : 0;
    auto &next = slots[index];
    PresentTimes preparing{};
    if (streaming) preparing.offered = native_adreno_now_us();
    if (!describe(next, surface, memory)) return 21;
    next.format = format;
    if (int rc = acquireProducer(next)) return rc;
    if (streaming) {
        preparing.write = next.ticket.submittedUs;
        preparing.completed = next.ticket.completedUs;
        preparing.acquired = native_adreno_now_us();
    }
    next.iova = dma.map(index, next.pages, kPageCount);
    if (!next.iova || !dma.verify(index, next.pages, kPageCount, verifiedPages)) return 22;
    next.mapped = qcom_macos_scan_fingerprint(verifiedPages, kPageCount);
    if (next.mapped != next.identity) return 23;
    if (int rc = submitFlip(next, preparing)) return rc;
    if (mode == 3) return 0;
    if (!waitLatch()) return 24;
    return promote(next);
}

void reportFailure() {
    IOLog("[Q8B] DPU rc=%d phase=%u flip=%u/%u fault=%x mismatch=%x/%x/%x/%x pins=%u/%u\n",
          failure, pipe.phase, submitted, latched, faults, dma.mismatchOffset, dma.mismatchExpected,
          dma.mismatchActual, dma.mismatchMask, pins, releases);
}

void recover() {
    const bool quiet = stopInterrupts();
    if (irqLock) {
        const auto event = snapshot();
        IOLog("[Q8B] VBlank rc=%d irq=%u hw=%u src=%x flush=%x summary=%x en=%x status=%x raw=%x/%x/%x\n",
              failure, event.count, event.edge.frame, event.edge.source, event.edge.flush,
              irq.top, irq.en, irq.status, mdss.read(0x10), mdss.read(0x1010), mdss.read(0x1014));
    }
    if (attached) faults |= dma.faults();
    reportFailure();
    uncertain = !restore() || !quiet;
}

bool flipsDrained() {
    return !pending && !publishing && submitted == latched;
}

// Called with displayLock held and the GPU gate free. Leave the IRQ and
// work loop live until IOMFB has published the last confirmed swap.
bool drainFlips() {
    closing = true;
    for (unsigned i = 0; i < 120 && !stopped && !failure && (pending || publishing); ++i) {
        IOLockUnlock(displayLock);
        IOSleep(1);
        IOLockLock(displayLock);
    }
    return flipsDrained();
}

// Start a new independent timing engine near the end of the HDMI scan.
// This reduces the chance of having to wait for it in promote(). It is
// only a scheduling hint. Retirement always checks each hardware frame.
// Release the display lock between samples so a queued flip can finish
// or shutdown can take over. Recheck the port request before programming.
unsigned mirrorRequest[Mirror::count];
void alignMirrorStart() {
    constexpr unsigned intf = RadxaQ8BDpuPipe::intf;
    const unsigned lines = pipe.frameLines;
    const unsigned lead = lines * 60 * 2 / 1000; // about 2 ms at 60 Hz
    const uint32_t start = mdss.read(intf + 0xac);
    for (unsigned i = 0; i < 17; ++i) {
        if (mdss.read(intf + 0xb0) >= lines - lead || mdss.read(intf + 0xac) != start) break;
        IOLockUnlock(displayLock);
        IOSleep(1);
        IOLockLock(displayLock);
        if (!attached || failure || closing || stopped) break;
    }
}
} // namespace

bool RadxaQ8BTypeCMirror::open() {
    constexpr unsigned base = 0x0ae00000;
    return (pingpong.mapping || pingpong.open(base + ppWindow, 0x4000)) &&
           (vbif.mapping || vbif.open(base + vbifWindow, 0x4000));
}

uint32_t RadxaQ8BTypeCMirror::read(unsigned offset) {
    if (offset >= vbifWindow) return vbif.read(offset - vbifWindow);
    if (offset >= ppWindow) return pingpong.read(offset - ppWindow);
    return mdss.read(offset);
}

void RadxaQ8BTypeCMirror::write(unsigned offset, uint32_t value) {
    if (offset >= vbifWindow) vbif.write(offset - vbifWindow, value);
    else if (offset >= ppWindow) pingpong.write(offset - ppWindow, value);
    else mdss.write(offset, value);
}

void RadxaQ8BTypeCMirror::sleepMs() { IOSleep(1); }
void RadxaQ8BTypeCMirror::delay10us() { IODelay(10); }

extern "C" bool radxa_q8b_typec_mirror(unsigned index, bool enable) {
    if (index >= Mirror::count) return false;
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) < 2) return !enable;
    IOLockLock(displayLock);
    auto &mirror = mirrors[index];
    const unsigned request = ++mirrorRequest[index];
    if (enable && mode == 3 && !mirror.owned() && attached && !failure && !closing && !stopped)
        alignMirrorStart();
    bool ok = false;
    if (!enable) {
        ok = mirror.disable();
    } else if (request == mirrorRequest[index] && attached && !failure && !uncertain && !closing && !stopped &&
               (mode != 3 || radxa_q8b_dpu_vblank_active())) {
        const Slot *image = pending ? pending : front;
        const uint32_t iova = image ? image->iova : RadxaQ8BDpuPipe::gop;
        const bool mapped = image
            ? iova == RadxaQ8BDpuSmmu::slotIova(unsigned(image - slots)) &&
              dma.verify(unsigned(image - slots), image->pages, kPageCount)
            : dma.ready();
        if (mapped && pipe.canMirror(mdss, iova) && mirror.enable(iova)) {
            ok = dma.ready();
            if (!ok) mirror.disable();
        }
    }
    IOLog("[Q8B] DPU DP%u mirror=%u ok=%u owned=%u flip=%u/%u\n",
          index, unsigned(enable), unsigned(ok), unsigned(mirror.owned()), submitted, latched);
    IOLockUnlock(displayLock);
    return ok;
}

// Preserve the original console while the display bank is reconfigured. The
// first map outside GOP is published only after an actual WindowServer write.
extern "C" void radxa_q8b_dpu_init(IOService *panel) {
    unsigned gpu = 0, selected = 0;
    if (!panel || !PE_parse_boot_argn("q8b-gpu", &gpu, sizeof gpu) || gpu != 4 ||
        !PE_parse_boot_argn("q8b-dpu", &selected, sizeof selected) || selected < 1 || selected > 3)
        return;
    displayLock = IOLockAlloc();
    if (!displayLock) return;
    panel->setProperty("IOMFBSupportsICC", kOSBooleanFalse);
    if (!mdss.open(0x0ae00000, 0x50000)) {
        IOLockFree(displayLock);
        displayLock = nullptr;
        IOLog("[Q8B] DPU MMIO unavailable\n");
        return;
    }
    if (selected == 1) {
        inspectDisplay();
    } else {
        unsigned shot = 0;
        diagnostic = PE_parse_boot_argn("q8b-shot", &shot, sizeof shot) && shot;
        if (!pipe.probe(mdss)) failure = 10;
        if (!failure) {
            IOSleep(40);
            if (!pipe.validate(mdss)) failure = 11;
        }
        if (!failure) {
            failure = dma.prepare();
            attached = !failure;
            uncertain = failure == -10;
            faults = dma.faults();
        }
        if (!failure && selected == 3) failure = startInterrupts();
        if (failure) recover();
        else IOLog("[Q8B] DPU VIG2 CTL2 INTF6 frame=%u CB4 ASID=%u\n", pipe.frame, dma.asid);
    }
    __atomic_store_n(&mode, selected, __ATOMIC_RELEASE);
}

// registerService runs inside the family start, before startVsync installs
// its work-loop callback. The board has already brought up the IRQ by then.
extern "C" bool radxa_q8b_dpu_vblank_active() {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3 || !irqLock) return false;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const bool active = irq.active && !latest.foreign && !latest.underruns;
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    return active;
}

extern "C" int sheng_dpu_vblank_register(void (*callback)(void *), void *owner) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3 || !irqLock || !callback || !owner) return -1;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    const bool ok = irq.active && !wake && !latest.foreign && !latest.underruns;
    if (ok) {
        wake = callback;
        wakeOwner = owner;
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    return ok ? 0 : -1;
}

extern "C" void sheng_dpu_vblank_arm(bool enable) {
    if (!irqLock) return;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    vsyncClient = enable;
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
}

extern "C" uint64_t sheng_dpu_vblank_last_abs() {
    return snapshot().time;
}

extern "C" void radxa_q8b_dpu_disconnect(void *owner) {
    if (!irqLock) return;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    if (wakeOwner == owner) {
        wake = nullptr;
        wakeOwner = nullptr;
        vsyncClient = false;
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
}

extern "C" int radxa_q8b_dpu_present(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride,
                               uint32_t format, uint32_t planes, bool fullscreen) {
    if (!__atomic_load_n(&mode, __ATOMIC_ACQUIRE)) return 0;
    IOLockLock(displayLock);
    int result = 0;
    if (mode == 1) {
        if (memory && fullscreen) {
            if (!offered || pitch != stride)
                IOLog("[Q8B] MDSS surface format=%x stride=%llu bytes=%llu\n", format, stride,
                      (unsigned long long)memory->getLength());
            pitch = (unsigned)stride;
            ++offered;
        }
    } else if (closing || stopped) {
        result = -1;
        // finishRadxaQ8B can kick the next head before drainFlips reacquires
        // displayLock. Check publication here and keep a prior timeout fatal.
        if (mode == 3 && closing && !stopped && !failure && !uncertain && !quiesceFailed &&
            flipsDrained() && !faults && radxa_q8b_dpu_vblank_active() && !dma.faults())
            result = kRadxaQ8BDpuQuiesced;
    } else {
        const bool blank = !surface && !memory;
        if (!failure) {
            failure = blank ? presentBlank() : flip(surface, memory, stride, format, planes, fullscreen);
            if (failure) recover();
        }
        if (!failure) result = blank ? 0 : pending ? 2 : 1;
        else if (uncertain) result = -1;
        else ++fallbacks;
    }
    IOLockUnlock(displayLock);
    return result;
}

extern "C" int radxa_q8b_dpu_complete(uint64_t *confirmed, uint64_t *presented) {
    IOLockLock(displayLock);
    int result = -1;
    if (!stopped && !failure && pending) {
        const Interrupt event = snapshot();
        const uint32_t sequence = event.count - event.duplicates;
        result = 0;
        if (event.underruns || event.foreign) {
            failure = 55;
        } else if (sequence != baseline && sequence != consumed) {
            consumed = sequence;
            ++work;
            // Like dpu_encoder_phys_vid_vblank_irq, check the flush at the
            // edge itself. Also require post-arm frame progression and live
            // readback of our actual pipe before freeing the old DMA target.
            if (pipe.confirm(mdss, &event.edge)) {
                const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
                awaiting = false;
                const uint64_t first = posted.first && !posted.ambiguous && posted.first <= event.time
                    ? posted.first : event.time;
                posted = {};
                IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
                failure = promote(*pending);
                if (!failure) {
                    *confirmed = event.time;
                    if (presented) *presented = first;
                    streak = completions && event.edge.frame - lastFlip == 1 ? streak + 1 : 1;
                    if (streak > longest) longest = streak;
                    lastFlip = event.edge.frame;
                    ++completions;
                    updateMonitor(true);
                    publishing = true;
                    result = 1;
                }
            } else if (pipe.phase != RadxaQ8BDpuPipe::WaitingFrame) {
                // A contradictory live MMIO read invalidates the early
                // presentation time. A worker merely crossing a frame does not.
                const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
                posted.ambiguous = true;
                IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
            }
        }
        if (failure) {
            recover();
            result = -1;
        }
    }
    IOLockUnlock(displayLock);
    return result;
}

extern "C" void radxa_q8b_dpu_retired(bool success) {
    IOLockLock(displayLock);
    if (streaming) {
        const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
        if (visible.generation == latched) visible.times.returned = native_adreno_now_us();
        else ++missing;
        IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    }
    publishing = false;
    if (!success && !failure && !stopped) {
        ++cancels;
        failure = 58;
        recover();
    }
    IOLockUnlock(displayLock);
}

extern "C" bool radxa_q8b_dpu_cancel(bool timeout) {
    IOLockLock(displayLock);
    if (!stopped && !failure && pending) {
        if (timeout) ++timeouts;
        else ++cancels;
        failure = timeout ? 56 : 57;
        recover();
    }
    const bool safe = !uncertain && !stopped;
    IOLockUnlock(displayLock);
    return safe;
}

extern "C" unsigned radxa_q8b_dpu_generation() {
    return __atomic_load_n(&latched, __ATOMIC_ACQUIRE);
}

extern "C" void radxa_q8b_dpu_motion(unsigned pid, int active) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3) return;
    if (active) __atomic_store_n(&motionPid, pid, __ATOMIC_RELEASE);
    else __atomic_compare_exchange_n(&motionPid, &pid, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
}

// One consumer, BootLog. Peek a batch without consuming it. A failed slot
// write must be able to retry the exact same sequence on the next round.
extern "C" unsigned radxa_q8b_dpu_pixels(char *out, unsigned capacity, unsigned *through) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3 || !irqLock) return 0;
    IOLockLock(displayLock);
    if (!stopped && !failure && !pending && front) updateMonitor(true);
    IOLockUnlock(displayLock);
    unsigned n = 0;
    unsigned cursor = exported;
    while (capacity - n >= 224) {
        const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
        if (cursor == sampled) {
            IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
            break;
        }
        const Pixel pixel = pixels[cursor % kSamples];
        IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(pixel.time, &ns);
        const auto &image = pixel.image;
        const auto &times = image.times;
        const int length = snprintf(out + n, capacity - n, "[q8b-px] %u %llu %08x %u %u %u "
                                    "%llu/%llu/%llu/%llu/%llu/%llu\n",
                                    pixel.frame, (unsigned long long)(ns / 1000), pixel.crc,
                                    image.generation, image.fence, image.frame,
                                    (unsigned long long)times.write, (unsigned long long)times.completed,
                                    (unsigned long long)times.offered, (unsigned long long)times.acquired,
                                    (unsigned long long)times.armed, (unsigned long long)times.returned);
        if (length < 1 || unsigned(length) >= capacity - n) break;
        n += unsigned(length);
        ++cursor;
    }
    *through = cursor;
    return n;
}

extern "C" void radxa_q8b_dpu_pixels_commit(unsigned through) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3 || !irqLock) return;
    IOLockLock(displayLock);
    Pixel *finished = nullptr;
    const auto flags = IOSimpleLockLockDisableInterrupt(irqLock);
    if (through - exported <= sampled - exported) exported = through;
    if (!streaming && exported == sampled) {
        finished = pixels;
        pixels = nullptr;
    }
    IOSimpleLockUnlockEnableInterrupt(irqLock, flags);
    IOLockUnlock(displayLock);
    if (finished) IOFreeData(finished, kSamples * sizeof(Pixel));
}

extern "C" const volatile uint32_t *radxa_q8b_dpu_begin_read(unsigned *generation) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) < 2) return nullptr;
    IOLockLock(displayLock);
    if (front && !failure && !stopped && front->iova == pipe.current &&
        pipe.validate(mdss) && dma.verify(unsigned(front - slots), front->pages, kPageCount)) {
        reader = front->memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (reader && reader->getVirtualAddress() && reader->getLength() >= RadxaQ8BDpuPipe::bytes) {
            flush_dcache64(reader->getVirtualAddress(), RadxaQ8BDpuPipe::bytes, false);
            *generation = latched;
            return reinterpret_cast<const volatile uint32_t *>(reader->getVirtualAddress());
        }
        OSSafeReleaseNULL(reader);
    }
    IOLockUnlock(displayLock);
    return nullptr;
}

extern "C" void radxa_q8b_dpu_end_read(bool captured) {
    OSSafeReleaseNULL(reader);
    // Only the one full-resolution SHOT. Still holding displayLock and
    // the producer lease, so the pixels correspond to the exported frame.
    if (captured) sampleOutput(true);
    IOLockUnlock(displayLock);
}

// Timed reboot can revoke the IOMFB queue head before GPU PM runs.
// Keep the front buffer and its producer lease until the final GOP handoff.
extern "C" void radxa_q8b_dpu_quiesce() {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 3) return;
    IOLockLock(displayLock);
    if (!closing) {
        const bool drained = drainFlips();
        // Late retirement or a successful GOP restore cannot undo a timeout
        // or a failed publication after the hardware latch.
        quiesceFailed = !drained || failure;
        if (!drained && !stopped && !failure) ++timeouts;
    }
    IOLockUnlock(displayLock);
}

extern "C" bool radxa_q8b_dpu_shutdown() {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) < 2) return true;
    IOLockLock(displayLock);
    const bool drained = drainFlips();
    if (!stopped) {
        if (!drained) ++timeouts;
        const bool quiet = stopInterrupts();
        if (!restore() || !quiet || !drained || quiesceFailed) {
            if (!failure) failure = 41;
            reportFailure();
            stopped = 2;
        } else {
            stopped = 1;
        }
        finalBase = mdss.read(RadxaQ8BDpuPipe::sspp + 0x14);
        if (finalBase != RadxaQ8BDpuPipe::gop || pins != releases) stopped = 2;
        IOLog("[Q8B] DPU stop=%u base=%x flips=%u repeats=%u pins=%u/%u\n",
              stopped, finalBase, latched, repeated, pins, releases);
    }
    const bool ok = stopped == 1;
    IOLockUnlock(displayLock);
    return ok;
}

extern "C" unsigned radxa_q8b_dpu_status(char *row, unsigned cap, char *vblank, unsigned capacity) {
    if (vblank && capacity) vblank[0] = 0;
    if (!__atomic_load_n(&mode, __ATOMIC_ACQUIRE)) return 0;
    IOLockLock(displayLock);
    const char *prefix = mode == 3 ? "[q8b-dpu] mode=3 rc=" : "[q8b-dpu] mode=2 rc=";
    unsigned n;
    if (mode == 1) {
        n = snprintf(row, cap, "[q8b-dpu] mode=1 ver=%x start=%u hw=%u pitch=%u offer=%u formats=%u/%u/%u",
                     version, initial, mdss.read(RadxaQ8BDpuPipe::intf + 0xac), pitch, offered,
                     native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2]);
    } else if (stopped) {
        n = snprintf(row, cap, "%s%d stop=%u base=%x flip=%u/%u copy=%u/%u/%u err=%x/%u/%u pin=%u/%u",
                     prefix, failure, stopped, finalBase, submitted, latched, native_legacy_formats[8] + native_legacy_formats[9],
                     native_legacy_formats[6] + native_legacy_formats[7], fallbacks,
                     faults, producerErrors, latchErrors, pins, releases);
        if (mode == 3 && n < cap) {
            const Interrupt event = snapshot();
            n += snprintf(row + n, cap - n, " vb=%u/%u/%u/%u/%u", event.count, completions, repeated,
                          event.underruns + event.foreign + timeouts + cancels, unsigned(disabled));
        }
    } else {
        const Interrupt event = snapshot();
        const uint32_t base = mdss.read(RadxaQ8BDpuPipe::sspp + 0x14);
        const uint32_t frame = mdss.read(RadxaQ8BDpuPipe::intf + 0xac);
        const uint64_t us = native_adreno_now_us();
        if (attached) faults |= dma.faults();
        QcomMacosScanTicket ticket = front ? front->ticket : QcomMacosScanTicket{};
        n = snprintf(row, cap, "%s%d pipe=2/6 base=%x frame=%u us=%llu wr=%u err=%x/%u/%u "
                     "ws=%u surf=%u/%u addr=%x fmt=%x ref=%u fence=%u/%u flip=%u/%u copy=%u/%u/%u pin=%u/%u",
                     prefix, failure, base, frame, (unsigned long long)us, mdss.writes, faults, producerErrors, latchErrors,
                     ticket.writer, front ? front->identity : 0, front ? front->mapped : 0,
                     front ? front->iova : 0, front ? front->format : 0, ticket.fingerprint,
                     ticket.target, ticket.done, submitted, latched,
                     native_legacy_formats[8] + native_legacy_formats[9], native_legacy_formats[6] + native_legacy_formats[7],
                     fallbacks, pins, releases);
        if (mode == 3 && n < cap) {
            const auto queued = pending ? pending->ticket : QcomMacosScanTicket{};
            n += snprintf(row + n, cap - n, " pending=%u/%u/%u/%u",
                          pending ? pending->iova : 0, queued.fingerprint, queued.target, queued.done);
            if (vblank && capacity) {
                uint64_t ns = 0;
                absolutetime_to_nanoseconds(event.time, &ns);
                snprintf(vblank, capacity,
                         "[q8b-vb] irq=%u hw=%u us=%llu work=%u done=%u repeat=%u gaps=%u dup=%u "
                         "err=%u/%u/%u/%u run=%u/%u last=%u",
                         event.count, event.edge.frame, (unsigned long long)(ns / 1000), work, completions, repeated,
                         event.gaps, event.duplicates, event.underruns, event.foreign, timeouts,
                         cancels, streak, longest, lastFlip);
            }
        }
    }
    IOLockUnlock(displayLock);
    return n < cap ? n : 0;
}
