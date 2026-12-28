// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP MDSS0. All offsets include the 0x1000 MDP subregion.
#include "Q8BDpu.h"
#include "Q8BDpuPipe.h"
#include "Q8BDpuMisr.h"
#include "Q8BDpuSmmu.h"
#include "Q8BScanout.h"
#include <IOKit/IOLocks.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <pexpert/pexpert.h>

namespace {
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
        ++writes;
    }

    uint32_t read(unsigned offset) const {
        const uint32_t v = words[offset / 4];
        asm volatile("dsb sy" ::: "memory");
        return v;
    }
};

Window mdss;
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
Q8BDpuPipe pipe;
Q8BDpuSmmu dma;
constexpr unsigned kPageCount = Q8BDpuSmmu::kFramePages;
constexpr uint32_t kBgra = 0x42475241;
static_assert(Q8BDpuPipe::bytes == Q8BDpuSmmu::kFrameBytes);
static_assert(Q8BDpuPipe::gop == Q8BDpuSmmu::kGop);

struct Slot {
    OSObject *surface;
    IOMemoryDescriptor *memory;
    Q8BScanTicket ticket;
    uint32_t iova, identity, mapped, format;
    uint64_t pages[kPageCount];
};
Slot slots[2];
Slot *front;
IOMemoryMap *reader;
uint64_t verifiedPages[kPageCount];
unsigned pins, releases, submitted, latched, repeated, fallbacks, latchErrors, producerErrors, stopped;
int failure;
uint32_t faults, finalBase;
bool attached, uncertain, draining, diagnostic;

bool describe(Slot &slot, OSObject *surface, IOMemoryDescriptor *memory) {
    if (slot.memory || memory->getLength() < Q8BDpuPipe::bytes ||
        memory->getLength() > Q8BDpuSmmu::kSlotBytes || memory->prepare() != kIOReturnSuccess)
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
    slot.identity = q8b_scan_fingerprint(slot.pages, kPageCount);
    return slot.identity != 0;
}

bool releaseSlot(Slot &slot) {
    if (!slot.memory) return true;
    if (slot.iova && !dma.unmap(unsigned(&slot - slots))) return false;
    slot.iova = 0;
    if (slot.memory->complete() != kIOReturnSuccess) return false;
    if (slot.ticket.serial) q8b_gpu_scan_release(&slot.ticket);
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
    uint32_t accepted = 0;
    bool confirmed = false;
    for (unsigned attempt = 0; attempt < 100 && native_adreno_now_us() - start < 90000; ++attempt) {
        if (!confirmed && pipe.confirm(mdss)) {
            confirmed = true;
            accepted = pipe.frame;
            draining = true;
        }
        if (confirmed && mdss.read(Q8BDpuPipe::intf + 0xac) != accepted && pipe.validate(mdss) &&
            pipe.frame != accepted && pipe.frame - accepted < 0x80000000u) {
            draining = false;
            return true;
        }
        IOSleep(1);
    }
    ++latchErrors;
    IOLog("[Q8B] DPU timeout phase=%u current=%x pending=%x src=%x flush=%x frame=%u/%u line=%u\n",
          pipe.phase, pipe.current, pipe.pending, mdss.read(Q8BDpuPipe::sspp + 0x14),
          mdss.read(Q8BDpuPipe::ctl + 0x18), accepted, pipe.frame, pipe.line);
    return false;
}

bool restore() {
    if (!attached) return !uncertain;
    if (!pipe.restore(mdss) || (pipe.pending && !waitLatch()) || draining || pipe.current != Q8BDpuPipe::gop)
        return false;
    // If translation recovery failed, leave all potentially referenced memory
    // pinned. TLB synchronization is required even after the address changes.
    faults |= dma.faults();
    if (!dma.restore()) return false;
    for (auto &slot : slots) {
        slot.iova = 0;
        if (!releaseSlot(slot)) return false;
    }
    front = nullptr;
    attached = false;
    return true;
}

int acquireProducer(Slot &slot) {
    const uint64_t start = native_adreno_now_us();
    int rc = 1;
    unsigned polls = 0;
    for (; polls < 250 && native_adreno_now_us() - start < 250000; ++polls) {
        rc = q8b_gpu_scan_reserve(slot.pages, kPageCount, &slot.ticket);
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
    for (unsigned repeat = 0; repeat < 2; ++repeat) {
        Q8BDpuMisr sample;
        const bool armed = sample.begin(mdss, pipe);
        if (armed) IOSleep(40);
        const bool ok = armed && sample.sample(mdss);
        IOLog("[Q8B] DPU MISR generation=%u addr=%x fp=%08x fence=%u ok=%u hw=%u/%u ctl=%x crc=%08x restore=%x/%x shot=%u\n",
              latched, sample.address, front->identity, front->ticket.target, unsigned(ok),
              sample.armed, sample.frame, sample.control, sample.signature, sample.original, sample.restored,
              unsigned(captured));
        if (sample.restored != sample.original) {
            diagnostic = false;
            return;
        }
    }
}

int flip(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride, uint32_t format,
         uint32_t planes, bool fullscreen) {
    if (!fullscreen || !surface || !memory || stride != Q8BDpuPipe::stride ||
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
    if (!describe(next, surface, memory)) return 21;
    next.format = format;
    if (int rc = acquireProducer(next)) return rc;
    next.iova = dma.map(index, next.pages, kPageCount);
    if (!next.iova || !dma.verify(index, next.pages, kPageCount, verifiedPages)) return 22;
    next.mapped = q8b_scan_fingerprint(verifiedPages, kPageCount);
    if (next.mapped != next.identity || !pipe.submit(mdss, next.iova)) return 23;
    ++submitted;
    if (!waitLatch() || !dma.ready()) return 24;
    if (front && !releaseSlot(*front)) return 25;
    front = &next;
    __atomic_add_fetch(&latched, 1u, __ATOMIC_RELEASE);
    sampleOutput(false);
    if (latched <= 3)
        IOLog("[Q8B] DPU latched=%u frame=%u addr=%x hash=%08x/%08x/%08x fence=%u/%u\n",
              latched, pipe.frame, next.iova, next.identity, next.mapped,
              next.ticket.fingerprint, next.ticket.target, next.ticket.done);
    return 0;
}

void reportFailure() {
    IOLog("[Q8B] DPU rc=%d phase=%u flip=%u/%u fault=%x mismatch=%x/%x/%x/%x pins=%u/%u\n",
          failure, pipe.phase, submitted, latched, faults, dma.mismatchOffset, dma.mismatchExpected,
          dma.mismatchActual, dma.mismatchMask, pins, releases);
}
} // namespace

// Preserve the original console while the display bank is reconfigured. The
// first map outside GOP is published only after an actual WindowServer write.
extern "C" void q8b_dpu_init(IOService *panel) {
    unsigned gpu = 0, selected = 0;
    if (!panel || !PE_parse_boot_argn("q8b-gpu", &gpu, sizeof gpu) || gpu != 4 ||
        !PE_parse_boot_argn("q8b-dpu", &selected, sizeof selected) || (selected != 1 && selected != 2))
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
        if (failure) reportFailure();
        else IOLog("[Q8B] DPU VIG2 CTL2 INTF6 frame=%u CB4 ASID=%u\n", pipe.frame, dma.asid);
    }
    __atomic_store_n(&mode, selected, __ATOMIC_RELEASE);
}

extern "C" int q8b_dpu_present(OSObject *surface, IOMemoryDescriptor *memory, uint64_t stride,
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
    } else if (stopped) {
        result = -1;
    } else {
        if (!failure) {
            failure = flip(surface, memory, stride, format, planes, fullscreen);
            if (failure) {
                faults |= dma.faults();
                reportFailure();
                uncertain = !restore();
            }
        }
        if (!failure) result = 1;
        else if (uncertain) result = -1;
        else ++fallbacks;
    }
    IOLockUnlock(displayLock);
    return result;
}

extern "C" unsigned q8b_dpu_generation() {
    return __atomic_load_n(&latched, __ATOMIC_ACQUIRE);
}

extern "C" const volatile uint32_t *q8b_dpu_begin_read(unsigned *generation) {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 2) return nullptr;
    IOLockLock(displayLock);
    if (front && !failure && !stopped && front->iova == pipe.current &&
        pipe.validate(mdss) && dma.verify(unsigned(front - slots), front->pages, kPageCount)) {
        reader = front->memory->map(kIOMapAnywhere | kIOMapReadOnly | kIOMapCopybackCache);
        if (reader && reader->getVirtualAddress() && reader->getLength() >= Q8BDpuPipe::bytes) {
            flush_dcache64(reader->getVirtualAddress(), Q8BDpuPipe::bytes, false);
            *generation = latched;
            return reinterpret_cast<const volatile uint32_t *>(reader->getVirtualAddress());
        }
        OSSafeReleaseNULL(reader);
    }
    IOLockUnlock(displayLock);
    return nullptr;
}

extern "C" void q8b_dpu_end_read(bool captured) {
    OSSafeReleaseNULL(reader);
    // Only the one full-resolution SHOT. Still holding displayLock and
    // the producer lease, so the pixels correspond to the exported frame.
    if (captured) sampleOutput(true);
    IOLockUnlock(displayLock);
}

extern "C" bool q8b_dpu_shutdown() {
    if (__atomic_load_n(&mode, __ATOMIC_ACQUIRE) != 2) return true;
    IOLockLock(displayLock);
    if (!stopped) {
        if (!restore()) {
            if (!failure) failure = 41;
            reportFailure();
            stopped = 2;
        } else {
            stopped = 1;
        }
        finalBase = mdss.read(Q8BDpuPipe::sspp + 0x14);
        if (finalBase != Q8BDpuPipe::gop || pins != releases) stopped = 2;
        IOLog("[Q8B] DPU stop=%u base=%x flips=%u repeats=%u pins=%u/%u\n",
              stopped, finalBase, latched, repeated, pins, releases);
    }
    const bool ok = stopped == 1;
    IOLockUnlock(displayLock);
    return ok;
}

extern "C" unsigned q8b_dpu_status(char *row, unsigned cap) {
    if (!__atomic_load_n(&mode, __ATOMIC_ACQUIRE)) return 0;
    IOLockLock(displayLock);
    unsigned n;
    if (mode == 1) {
        n = snprintf(row, cap, "[q8b-dpu] mode=1 ver=%x start=%u hw=%u pitch=%u offer=%u formats=%u/%u/%u",
                     version, initial, mdss.read(Q8BDpuPipe::intf + 0xac), pitch, offered,
                     native_legacy_formats[0], native_legacy_formats[1], native_legacy_formats[2]);
    } else if (stopped) {
        n = snprintf(row, cap, "[q8b-dpu] mode=2 rc=%d stop=%u base=%x flip=%u/%u copy=%u/%u/%u err=%x/%u/%u pin=%u/%u",
                     failure, stopped, finalBase, submitted, latched, native_legacy_formats[8] + native_legacy_formats[9],
                     native_legacy_formats[6] + native_legacy_formats[7], fallbacks,
                     faults, producerErrors, latchErrors, pins, releases);
    } else {
        const uint32_t base = mdss.read(Q8BDpuPipe::sspp + 0x14);
        const uint32_t frame = mdss.read(Q8BDpuPipe::intf + 0xac);
        const uint64_t us = native_adreno_now_us();
        if (attached) faults |= dma.faults();
        Q8BScanTicket ticket = front ? front->ticket : Q8BScanTicket{};
        n = snprintf(row, cap, "[q8b-dpu] mode=2 rc=%d pipe=2/6 base=%x frame=%u us=%llu wr=%u err=%x/%u/%u "
                     "ws=%u surf=%u/%u addr=%x fmt=%x ref=%u fence=%u/%u flip=%u/%u copy=%u/%u/%u pin=%u/%u",
                     failure, base, frame, us, mdss.writes, faults, producerErrors, latchErrors,
                     ticket.writer, front ? front->identity : 0, front ? front->mapped : 0,
                     front ? front->iova : 0, front ? front->format : 0, ticket.fingerprint,
                     ticket.target, ticket.done, submitted, latched,
                     native_legacy_formats[8] + native_legacy_formats[9], native_legacy_formats[6] + native_legacy_formats[7],
                     fallbacks, pins, releases);
    }
    IOLockUnlock(displayLock);
    return n < cap ? n : 0;
}
