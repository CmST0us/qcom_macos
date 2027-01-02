// Host-only MMU-500 peer for the Q8B patches. XnuMemoryFixture supplies wired descriptors.
#include "XnuMemoryFixture.h"
#include "ArmSmmu4KMmio.h"
#include "NativeAdrenoGpuContext.h"
#include "../package/RadxaQ8BAdrenoSmmu.h"
#include <cassert>
#include <cstdio>
#include <set>

extern "C" { volatile uint32_t native_adreno_table_switches[8]; }

IOReturn NativeAdrenoQueryCpuPages(NativeAdrenoCpuState *cpu)
{
    const size_t page = fixture.cpu_page_bytes;
    const uint64_t tcr = page == 16384 ? (2ull << 14) | (1ull << 30) : (2ull << 30);
    *cpu = {tcr, 0, 0x10004000, 1, page, page};
    return NativeAdrenoCpuGeometryMatches(*cpu, page) ? kIOReturnSuccess : kIOReturnUnsupported;
}

IOReturn NativeAdrenoMaintainOwnedPages(void *ptr, size_t bytes, NativeAdrenoCacheOperation op)
{
    assert(ptr && bytes && !((uintptr_t(ptr) | bytes) & 4095) && op <= NativeAdrenoInvalidate);
    ++fixture.cache_calls;
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoMaintainPhysicalPages(uint64_t pa, size_t bytes, NativeAdrenoCacheOperation)
{
    assert(pa && bytes && !((pa | bytes) & 4095));
    return kIOReturnSuccess;
}

namespace {
std::set<uint64_t> wcPages;
unsigned wcCalls, wcChecks, failSwitch, loseLastPage;
}

IOReturn NativeAdrenoSetPagesCacheMode(const NativeAdrenoPhysicalSpan *spans, size_t count, bool wc)
{
    if (wc && ++wcCalls == failSwitch) return kIOReturnIOError;
    const size_t page = fixture.cpu_page_bytes;
    for (size_t i = 0; i < count; ++i) {
        const auto &s = spans[i];
        assert(s.bytes && !(s.bytes % page) && !(s.physical % page));
        for (size_t offset = 0; offset < s.bytes; offset += page) {
            if (wc) wcPages.insert(s.physical + offset);
            else wcPages.erase(s.physical + offset);
        }
    }
    // Simulate a successful setter with one lost pmap update.
    if (wc && wcCalls == loseLastPage) {
        const auto &last = spans[count - 1];
        wcPages.erase(last.physical + last.bytes - page);
    }
    return kIOReturnSuccess;
}

IOReturn NativeAdrenoReassertWriteCombined(const NativeAdrenoPhysicalSpan *spans, size_t count, uint32_t *reset)
{
    ++wcChecks;
    const size_t page = fixture.cpu_page_bytes;
    for (size_t i = 0; i < count; ++i) {
        assert(!(spans[i].bytes % page));
        for (size_t offset = 0; offset < spans[i].bytes; offset += page)
            if (wcPages.insert(spans[i].physical + offset).second) ++*reset;
    }
    return kIOReturnSuccess;
}

namespace {
constexpr size_t window = 0x20000, cb0 = 0x10000, cb1 = 0x11000;
constexpr uint32_t fault = 2u << 16, resetSlot = 0x007220ff, mask = 0xc00;
constexpr uint64_t addressMask = 0x0000fffffffff000ull;
alignas(8) uint32_t regs[window / 4];
unsigned writes, tlbSyncs;
uint32_t smrValid, s2crValid;
bool dropMask;

uint32_t &smr(unsigned slot) { return regs[0x800 / 4 + slot]; }
uint32_t &s2cr(unsigned slot) { return regs[0xc00 / 4 + slot]; }
unsigned groups() { return regs[0x20 / 4] & 255; }
unsigned banks() { return regs[0x24 / 4] & 255; }

void reset(bool exids)
{
    std::memset(regs, 0, sizeof(regs));
    writes = tlbSyncs = 0;
    wcCalls = wcChecks = failSwitch = loseLastPage = 0;
    wcPages.clear();
    dropMask = false;
    smrValid = exids ? 0 : 1u << 31;
    s2crValid = exids ? 1u << 10 : 0;
    // Q8B trial 86: 9 stream groups, 7 CBs, 15 SID bits, no EXIDS.
    // Keep the synthetic 10/10 EXIDS peer to exercise the other valid bit.
    regs[0] = exids ? 0x40e : 0x210406;
    regs[0x20 / 4] = exids ? 0x4800190a : 0x4c017e09;
    regs[0x24 / 4] = exids ? 0x3000000a : 0x30000007;
    regs[0x28 / 4] = 0x5511;
    regs[0x48 / 4] = 0;
    for (unsigned slot = 0; slot < groups(); ++slot) {
        smr(slot) = 0x123;
        s2cr(slot) = resetSlot;
    }
}

// Check the implemented register counts independently of the aperture size.
void checkRegister(size_t off)
{
    if (off >= 0x800 && off < 0x1000) assert((off % 0x400) / 4 < groups());
    if (off >= 0x1000 && off < 0x1c00) assert((off % 0x400) / 4 < banks());
    if (off >= cb0) assert((off - cb0) / 4096 < banks());
}

int read32(void *, size_t off, uint32_t *out)
{
    assert(off % 4 == 0 && off <= window - 4);
    checkRegister(off);
    *out = regs[off / 4];
    return 0;
}

int read64(void *, size_t off, uint64_t *out)
{
    assert(off % 8 == 0 && off <= window - 8);
    checkRegister(off);
    std::memcpy(out, regs + off / 4, 8);
    return 0;
}

int write32(void *, size_t off, uint32_t value)
{
    assert(off % 4 == 0 && off >= 0x800 && off < cb1 + 4096);
    checkRegister(off);
    ++writes;
    if (off >= 0xc00 && off < 0x1000) {
        assert(((value >> 16) & 3) != 1); // No bypass writes.
    }
    if (dropMask && off == 0x804) value &= ~(mask << 16);
    if (off >= cb0 && off % 4096 == 0x7f0) ++tlbSyncs;
    if (off >= cb0 && off % 4096 == 0x58) regs[off / 4] &= ~value;
    else regs[off / 4] = value;
    return 0;
}

int write64(void *, size_t off, uint64_t value)
{
    assert(off % 8 == 0 && off >= cb0 && off <= cb1 + 4096 - 8);
    checkRegister(off);
    ++writes;
    std::memcpy(regs + off / 4, &value, 8);
    return 0;
}

int barrier(void *) { return 0; }
const ArmSmmu4KIo io{regs, window, read32, read64, write32, write64, barrier};
constexpr unsigned slots[] = {0, 1};
constexpr uint16_t sids[] = {0, 1};

struct BoardWindow {
    uint32_t read(unsigned off) {
        uint32_t value;
        assert(!io.read32(io.cookie, off, &value));
        return value;
    }
    uint64_t read64(unsigned off) {
        uint64_t value;
        assert(!io.read64(io.cookie, off, &value));
        return value;
    }
    bool set(unsigned off, uint32_t value) {
        return !io.write32(io.cookie, off, value) && read(off) == value;
    }
};

void refusals(bool exids)
{
    ArmSmmu4KStreamResult check{};
    const ArmSmmu4KStream collision[] = {{0, 0, mask}, {1, 0x400, 1}};
    assert(ArmSmmu4KCheckFaultedStreams(&io, collision, 2, 0, &check) == ArmSmmu4KOverlap);
    const ArmSmmu4KStream invalid{1, 0x405, mask};
    assert(ArmSmmu4KCheckFaultedStreams(&io, &invalid, 1, 1, &check) == ArmSmmu4KArgument);
    const ArmSmmu4KStream beyond{groups(), 5, mask};
    assert(ArmSmmu4KCheckFaultedStreams(&io, &beyond, 1, 1, &check) == ArmSmmu4KArgument);
    const ArmSmmu4KStream target{2, 5, mask};
    if (!exids) {
        regs[0x20 / 4] &= ~(15u << 9);
        regs[0x20 / 4] |= 11u << 9;
        assert(ArmSmmu4KCheckFaultedStreams(&io, &target, 1, 1, &check) == ArmSmmu4KArgument);
        reset(exids);
    }
    smr(2) = smrValid | (mask << 16) | 5;
    s2cr(2) = resetSlot | s2crValid;
    assert(ArmSmmu4KCheckFaultedStreams(&io, &target, 1, 1, &check) == ArmSmmu4KBusy);
    s2cr(2) = fault | s2crValid;
    assert(!ArmSmmu4KCheckFaultedStreams(&io, &target, 1, 1, &check) && !writes);
    for (uint32_t type : {0u, 1u, 3u}) {
        reset(exids);
        s2cr(2) = (resetSlot & ~0x30000u) | (type << 16);
        NativeAdrenoGmuContext gmu;
        NativeAdrenoGmuContextReport report{};
        assert(gmu.bringUp(&io, 1, 1, 2, 5, nullptr, &report) != kIOReturnSuccess);
        assert(!writes && !gmu.ready() && report.route_status == ArmSmmu4KBusy);
    }
    for (unsigned attempt = 0; attempt < 7; ++attempt) {
        reset(exids);
        switch (attempt) {
        case 0: regs[cb0 / 4] = 1; break;
        case 1: regs[(cb0 + 0x58) / 4] = 2; break;
        case 2: smr(8) = smrValid | 0x801; s2cr(8) = s2crValid | 3; break;
        case 3: smr(8) = smrValid | (5u << 16) | 0x400; s2cr(8) = s2crValid | 3; break;
        case 4: smr(8) = smrValid | 7; s2cr(8) = s2crValid; break;
        case 5: smr(0) = smrValid | 7; s2cr(0) = s2crValid | fault; break;
        case 6: regs[0] &= ~0x400u; break;
        }
        NativeAdrenoGpuContext gpu;
        NativeAdrenoGmuContextReport report{};
        assert(gpu.bringUp(&io, 0, 2, slots, sids, nullptr, &report) != kIOReturnSuccess);
        assert(!writes && !gpu.ready());
    }
    reset(exids);
    NativeAdrenoGpuContext gpu;
    NativeAdrenoGmuContextReport report{};
    dropMask = true;
    assert(gpu.bringUp(&io, 0, 2, slots, sids, nullptr, &report) != kIOReturnSuccess);
    assert(report.route_status == ArmSmmu4KStateMismatch && !gpu.ready());
    assert((s2cr(0) & 0x30000) == fault && (s2cr(1) & 0x30000) == fault);
    assert(smr(0) == (smrValid | mask << 16) && s2cr(2) == resetSlot);
}

void checkTableBacking()
{
    const size_t cpu = fixture.cpu_page_bytes;
    NativeAdrenoTablePages tables;
    assert(tables.begin(36, cpu - 1) == kIOReturnNoResources);
    assert(!tables.begin(36, 2 * cpu));
    const auto *provider = tables.provider();
    uint64_t first = 0, second = 0, extra = 0;
    volatile uint64_t *mapped = nullptr;
    assert(!provider->allocate(provider->cookie, &first, &mapped));
    assert(!provider->allocate(provider->cookie, &second, &mapped));
    assert(second > first + cpu && tables.backingBytes() == 2 * cpu);
    assert(tables.overlaps(first + cpu - 4096, 4096));
    assert(!tables.overlaps(first + cpu, 4096));
    assert(!provider->find(provider->cookie, first + 4096));
    assert(provider->allocate(provider->cookie, &extra, &mapped));
    assert(!extra && !mapped && tables.pageCount() == 2);
    assert(!tables.release() && !tables.backingBytes());
}

void checkRecheck(bool exids)
{
    reset(exids);
    // A synthetic firmware route in the last visible slot and bank.
    const unsigned last = groups() - 1, bank = banks() - 1;
    smr(last) = smrValid | (mask << 16) | 3;
    s2cr(last) = s2crValid | bank;
    NativeAdrenoTablePages tables;
    NativeAdrenoSmmuContext context;
    const ArmSmmu4KStream target{2, 5, mask};
    assert(!context.prepare(&tables, 0, 0, 0x4000, 4, 1, 1, 1000, 36, 32));
    ArmSmmu4KProgramResult outside{};
    assert(ArmSmmu4KProgramDisabledContext(&io, banks(), context.configHandle(), 1000, &outside)
           == ArmSmmu4KUnsupported);
    assert(!writes);
    assert(!context.programForStreams(&io, &target, 1));
    assert(!context.attach(&target, 1) && !context.observe());
    ArmSmmu4KStreamResult result{};
    auto observe = [&] {
        return ArmSmmu4KObserveOwnedStreams(&io, context.streamsHandle(), context.configHandle(), &result);
    };
    assert(!observe());
    smr(2) ^= 0x08000000;
    assert(observe() == ArmSmmu4KStateMismatch && context.observe() == kIOReturnIOError);
    smr(2) ^= 0x08000000;
    assert(!ArmSmmu4KFaultStreams(&io, context.streamsHandle(), &result));
    assert(smr(2) == (smrValid | mask << 16 | 5) && s2cr(2) == (fault | s2crValid));
    assert(!context.disable() && !tables.release());
    assert(smr(last) == (smrValid | mask << 16 | 3) && s2cr(last) == (s2crValid | bank));
}

// Walk through fixture descriptors by PA, independently of the kit's lookup and audit.
uint64_t translate(uint64_t ttbr, unsigned bits, uint64_t va)
{
    uint64_t table = ttbr & addressMask;
    for (unsigned level = 4 - (bits - 12 + 8) / 9; level <= 3; ++level) {
        auto it = std::find_if(fixture.live.begin(), fixture.live.end(),
                               [table](auto *d) { return d->physical_base == table; });
        assert(it != fixture.live.end() && (*it)->bytes == fixture.cpu_page_bytes);
        assert(!(*it)->contiguous && table % fixture.cpu_page_bytes == 0);
        unsigned shift = 39 - 9 * level;
        auto *entries = static_cast<uint64_t *>((*it)->raw);
        uint64_t desc = entries[(va >> shift) & 511];
        if (!(desc & 1)) return 0;
        table = desc & addressMask;
        if (level == 3 || (desc & 3) == 1) return table | (va & ((1ull << shift) - 1));
    }
    std::abort();
}

void checkProcesses(NativeAdrenoGpuContext &gpu)
{
    const auto initial = fixture.live.size();
    assert(!gpu.enableSwitching());
    NativeAdrenoProcessVm *a = nullptr, *b = nullptr;
    assert(!gpu.createVm(&a) && !gpu.createVm(&b));
    assert(a->vm()->ttbr0() >> 48 != b->vm()->ttbr0() >> 48);
    assert((a->vm()->ttbr0() >> 48) >= 16 && (b->vm()->ttbr0() >> 48) >= 16);
    const auto va = GpuClientVaStart;
    const unsigned bits = gpu.inputBits();
    uint64_t observed = 0;
    assert(!gpu.writeTtbr0(a->vm()->ttbr0()));
    assert(!gpu.readTtbr0(&observed) && observed == a->vm()->ttbr0());
    NativeAdrenoMemory small, scattered;
    assert(!small.allocate(4096, 36, false, 4096));
    assert(small.bytes() == 4096 && small.backingBytes() == fixture.cpu_page_bytes);
    assert(!scattered.allocate(0x5000, 36, false, 0x5000));
    assert(scattered.spanCount() == (fixture.cpu_page_bytes == 16384 ? 2 : 5));
    uint64_t first = 0, second = 0;
    assert(!a->vm()->map(&small, 0, va, 3, 0, 2, &first));
    assert(!b->vm()->map(&scattered, 0, va, 3, 0, 2, &second));
    assert(translate(a->vm()->ttbr0(), bits, va) == small.spans()[0].physical);
    assert(!translate(a->vm()->ttbr0(), bits, va + 4096));
    for (size_t i = 0; i < scattered.spanCount(); ++i) {
        const auto &span = scattered.spans()[i];
        for (size_t off = 0; off < span.bytes; off += 4096)
            assert(translate(b->vm()->ttbr0(), bits, va + span.offset + off) == span.physical + off);
    }
    assert(!translate(b->vm()->ttbr0(), bits, va + 0x5000));
    assert(!translate(gpu.vm()->ttbr0(), bits, va));
    assert(!gpu.writeTtbr0(gpu.vm()->ttbr0()));
    assert(!gpu.readTtbr0(&observed) && observed == gpu.vm()->ttbr0());
    const unsigned syncs = tlbSyncs;
    assert(!a->vm()->unmap(first) && !b->vm()->unmap(second));
    assert(!translate(a->vm()->ttbr0(), bits, va) && !translate(b->vm()->ttbr0(), bits, va));
    assert(!gpu.destroyVm(a) && !gpu.destroyVm(b) && !gpu.liveVms());
    assert(tlbSyncs >= syncs + 2);
    assert(!small.release() && !scattered.release() && fixture.live.size() == initial);
}

void checkBoard(bool exids)
{
    reset(exids);
    auto *mmio = reinterpret_cast<volatile uint8_t *>(regs);
    NativeAdrenoGmuContextReport gmu{}, gpu{};
    assert(!NativeAdrenoGmuContextObject() && !NativeAdrenoGpuContextObject());
    if (fixture.cpu_page_bytes != 16384) {
        assert(NativeAdrenoGmuContextBringup(mmio, window, 1, 1, 2, 5, nullptr, &gmu) == kIOReturnUnsupported);
        assert(NativeAdrenoGpuContextBringup(mmio, window, 0, 2, 0, 0, 1, 1, nullptr, &gpu) == kIOReturnUnsupported);
        assert(!writes && !wcCalls && !NativeAdrenoGmuContextObject() && !NativeAdrenoGpuContextObject());
        return;
    }
    // The Q8B capture covers only the five global registers. Model three
    // free slots and disabled CBs, then pass the board lease to both drivers.
    for (unsigned i = 0; i < 3; ++i) smr(i) = 0;
    BoardWindow board;
    RadxaQ8BAdrenoSmmu lease{};
    assert(lease.claim(board) && lease.phase == 5 && !lease.fault);
    assert(groups() == (exids ? 10u : 9u) && banks() == (exids ? 10u : 7u));
    assert(lease.control == (exids ? 0x40eu : 0x210406u));
    assert(lease.asid[0] == 1 && lease.asid[1] == 2);
    for (unsigned i = 0; i < 3; ++i) assert(lease.slot[i] == i && s2cr(i) == fault);
    assert(!NativeAdrenoGmuContextBringup(mmio, window, 1, lease.asid[1], lease.slot[2], 5, nullptr, &gmu));
    assert(wcCalls == 5 && wcChecks == 5 && NativeAdrenoGmuContextObject());
    assert(!NativeAdrenoGpuContextBringup(mmio, window, 0, lease.asid[0], lease.slot[0], 0,
                                         lease.slot[1], 1, nullptr, &gpu));
    assert(wcCalls == 10 && wcChecks == 10 && NativeAdrenoGpuContextObject());
    for (const auto *report : {&gmu, &gpu}) {
        assert(report->step == NativeAdrenoGmuContext::Ready && !report->status);
        assert(report->id1 == lease.id1 && report->id2 == lease.id2);
        assert(report->program_phase == 5 && report->program_enabled && report->program_readback_valid);
        assert(report->route_phase == 4 && !report->route_status && !report->program_status);
        assert(report->image.cbar == 0x1f300 && report->image.cba2r == 1 && report->image.tcr2 == 0x38011);
        assert(report->image.mair0 == 0xff44 && report->image.sctlr == 0x1167);
    }
    assert(gmu.routes_verified == 1 && gpu.routes_verified == 2);
    assert(gmu.output_bits == 36 && gpu.output_bits == 36);
    assert(gmu.image.ttbr0 >> 48 == lease.asid[1] && gpu.image.ttbr0 >> 48 == lease.asid[0]);
    assert((gmu.image.ttbr0 & addressMask) != (gpu.image.ttbr0 & addressMask));
    assert(gmu.image.tcr == 0x80803520 && gpu.image.tcr == 0x80803510);
    assert(board.read64(cb0 + 0x20) == gpu.image.ttbr0 && board.read64(cb1 + 0x20) == gmu.image.ttbr0);
    assert((regs[cb0 / 4] & 1) && (regs[cb1 / 4] & 1));
    assert(s2cr(3) == resetSlot && smr(3) == 0x123);
    const unsigned sidBits = exids ? 16 : ((lease.id >> 9) & 15);
    assert(sidBits == (exids ? 16u : 15u));
    for (unsigned slot = 0; slot < 3; ++slot) {
        const unsigned sid = slot == 2 ? 5 : slot;
        assert(smr(slot) == (smrValid | mask << 16 | sid));
        assert(s2cr(slot) == (s2crValid | (slot == 2)));
        for (unsigned id = 0; id < (1u << sidBits); ++id) {
            const unsigned ignore = (smr(slot) >> 16) & 0x7fff;
            const bool hit = ((id ^ (smr(slot) & 0xffff)) & ~ignore) == 0;
            assert(hit == ((id & ~mask) == sid));
        }
    }
    NativeAdrenoGmuPayload payloads[5];
    assert(!NativeAdrenoGmuContextPayloads(payloads));
    auto &alloc = NativeAdrenoGmuContextObject()->allocator();
    const NativeAdrenoMemory *objects[] = {&alloc.icache(), &alloc.dummy(), &alloc.debug(), &alloc.log(), &alloc.hfi()};
    auto checkWc = [](const NativeAdrenoMemory &bo) {
        assert(bo.mapping() == bo.descriptor()->getBytesNoCopy() && bo.writeCombined());
        assert(bo.backingBytes() == ((bo.bytes() + 16383) & ~size_t(16383)));
        for (size_t offset = 0; offset < bo.backingBytes(); offset += 16384)
            assert(wcPages.count(bo.spans()[0].physical + offset));
    };
    constexpr uint64_t addresses[] = {0x4000, 0x60000000, 0x60400000, 0x60004000, 0x60008000};
    size_t pages = 0;
    for (unsigned i = 0; i < 5; ++i) {
        const auto &p = payloads[i];
        checkWc(*objects[i]);
        assert(p.iova == addresses[i]);
        for (size_t off = 0; off < p.bytes; off += 4096) {
            assert(translate(gmu.ttbr0, 32, p.iova + off) == p.physical + off);
            ++pages;
        }
    }
    assert(pages == 4111 && !translate(gmu.ttbr0, 32, 0x60407000));
    NativeAdrenoGpuBuffer buffers[GpuBufferCount];
    assert(!NativeAdrenoGpuContextBuffers(buffers));
    auto &ctx = *NativeAdrenoGpuContextObject();
    assert(ctx.inputBits() == 48 && ctx.vm()->ttbr0() == gpu.image.ttbr0);
    for (size_t off = 0; off < GpuZeroPageBytes; off += 4096)
        assert(translate(ctx.vm()->ttbr0(), ctx.inputBits(), GpuZeroPageIova + off)
               == ctx.zeroPage().spans()[0].physical + off);
    for (unsigned i = 0; i < GpuBufferCount; ++i) {
        const auto &buf = buffers[i];
        assert(ctx.buffer(i).synchronized());
        if (i < 5) checkWc(ctx.buffer(i));
        else assert(!ctx.buffer(i).writeCombined());
        assert(buf.physical % fixture.cpu_page_bytes == 0);
        for (size_t off = 0; off < buf.bytes; off += 4096)
            assert(translate(ctx.vm()->ttbr0(), ctx.inputBits(), buf.iova + off) == buf.physical + off);
        if (buf.bytes == 4096) assert(!ctx.buffer(i).descriptor()->contiguous);
    }
    assert(!translate(ctx.vm()->ttbr0(), ctx.inputBits(), uint64_t(GpuSqeIova) + GpuSqeBytes));
    assert(!translate(ctx.vm()->ttbr0(), ctx.inputBits(), GpuScratchIova + 4096));
    checkProcesses(ctx);
    assert(regs[0] == lease.control && !regs[0x48 / 4]);
    assert(!regs[(cb0 + 0x58) / 4] && !regs[(cb1 + 0x58) / 4]);
    assert(board.read64(cb0 + 0x20) == gpu.image.ttbr0 && board.read64(cb1 + 0x20) == gmu.image.ttbr0);

    uint32_t status = 0, image[8]{};
    assert(!ctx.observeContext(&status, image));
    const unsigned last = groups() - 1;
    smr(last) = smrValid | 0xc01;
    s2cr(last) = s2crValid | 3;
    assert(ctx.observeContext(&status, image) && status == ArmSmmu4KOverlap);
    smr(last) = 0;
    s2cr(last) = resetSlot;
    smr(0) ^= 1u << 26;
    assert(ctx.observeContext(&status, image) && status == ArmSmmu4KStateMismatch);
    NativeAdrenoMemory extra;
    assert(!extra.allocate(4096, 36, false, 4096));
    uint64_t handle = 0;
    assert(ctx.vm()->map(&extra, 0, GpuClientVaStart, 3, 0, 2, &handle) == kIOReturnIOError);
    assert(!handle && ctx.vm()->poisoned() && ctx.vm()->lastResult().operation == ArmSmmu4KStateMismatch);
    assert(!extra.release());
}

void checkWcFailure(bool exids, bool lost)
{
    reset(exids);
    auto *mmio = reinterpret_cast<volatile uint8_t *>(regs);
    NativeAdrenoGmuContextReport report{};
    // GMU debug (28 KiB) and GPU scratch (4 KiB) have CPU-only padding.
    auto &inject = lost ? loseLastPage : failSwitch;
    inject = 3;
    assert(NativeAdrenoGmuContextBringup(mmio, window, 1, 1, 2, 5, nullptr, &report) == kIOReturnIOError);
    assert(!writes && !NativeAdrenoGmuContextObject() && report.step == NativeAdrenoGmuContext::Allocate);
    assert(wcPages.empty());
    inject = wcCalls + 5;
    assert(NativeAdrenoGpuContextBringup(mmio, window, 0, 2, 0, 0, 1, 1, nullptr, &report) == kIOReturnIOError);
    assert(!writes && !NativeAdrenoGpuContextObject() && report.step == NativeAdrenoGpuContext::Allocate);
}
} // namespace

// The public board entry points bind to the software W1C peer for this binary only.
extern "C" ArmSmmu4KStatus ArmSmmu4KBindMmio(ArmSmmu4KMmio *mmio, ArmSmmu4KIo *out)
{
    assert(mmio->mapping == reinterpret_cast<volatile uint8_t *>(regs) && mmio->bytes == window);
    *out = io;
    return ArmSmmu4KSuccess;
}

int main(int argc, char **argv)
{
    assert(argc == 3 || argc == 4);
    fixture.cpu_page_bytes = std::strtoul(argv[1], nullptr, 10);
    fixture.mode = ScatterUnlessContiguous;
    const bool exids = std::atoi(argv[2]);
    if (argc == 4) {
        checkWcFailure(exids, std::strcmp(argv[3], "lost") == 0);
        std::printf("PASS Q8B %s WC failure stops both contexts before register writes\n", argv[3]);
        return 0;
    }
    assert(NativeAdrenoSmmuOutputBits(0x5521) == 36);
    assert(NativeAdrenoSmmuOutputBits(0x5512) == 36);
    assert(NativeAdrenoSmmuOutputBits(0x551f) == 0);
    checkTableBacking();
    checkRecheck(exids);
    assert(fixture.live.empty() && fixture.metadata.empty());
    reset(exids);
    refusals(exids);
    checkBoard(exids);
    std::printf("PASS Q8B EXIDS=%d, groups=%u banks=%u, %s\n", exids, groups(), banks(), fixture.cpu_page_bytes == 16384 ?
                "16K CPU, 10 WC BOs, 12 SID aliases, 4111 GMU pages, GPU and process VM" :
                "4K table provider and Q8B board entry refusal");
}
