// SPDX-License-Identifier: BSD-2-Clause-Patent
// Independent MMU-500 peer, using Q8B UFS_PROBE.LOG and round 102 CB4.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using ppnum_t = unsigned;
using IOOptionBits = unsigned;
using IOByteCount = size_t;
constexpr unsigned PAGE_SIZE = 16384, kIODirectionInOut = 3, kIOMemoryMapperNone = 4;
constexpr unsigned kIOMapAnywhere = 1, kIOMapInhibitCache = 2;
unsigned long gPhysBase = 0x101000000ULL, gPhysSize = 12256UL << 20;

namespace {
constexpr unsigned cb = 0x84000, gop = 0xc6200000, frame = 0x7e9000, page = 4096;
constexpr unsigned window = 0x10000000, stride = 0x800000;
constexpr uint64_t attributes = 0x0060000000000cc3ULL;
constexpr uint64_t tableBase = 0x1a4000000ULL;
constexpr unsigned tableStep = 3 * PAGE_SIZE; // Noncontiguous physical segments.
constexpr unsigned smr(unsigned n) { return 0x800 + 4 * n; }
constexpr unsigned s2cr(unsigned n) { return 0xc00 + 4 * n; }
constexpr unsigned context(unsigned n) { return 0x80000 + n * 4096; }

struct Peer {
    uint32_t regs[0x100000 / 4], initial[0x100000 / 4];
    alignas(PAGE_SIZE) uint64_t words[6 * PAGE_SIZE / 8];
    uint64_t pages[2048];
    unsigned maps, closes, allocations, releases, writes, flushes, cleans, samples, delays;
    unsigned drop, busy, fault, collide, badSegment;
    bool noMap, noMemory, timeout, readOnly, lateOwner, shareAtSync, foreignRoot;

    uint32_t &reg(unsigned offset) {
        assert(!(offset & 3) && offset < sizeof(regs));
        return regs[offset / 4];
    }

    void snapshot() { memcpy(initial, regs, sizeof(regs)); }

    void checkRestored() const {
        assert(!memcmp(regs, initial, sizeof(regs)));
        assert(allocations == releases && maps == closes);
    }

    void reset(bool usbAttached = true) {
        memset(this, 0, sizeof(*this));
        reg(0) = 0x270406;
        reg(0x20) = 0x4c017ea2;
        reg(0x24) = 0x6000006e;
        reg(0x28) = 0x5111;
        const uint32_t routes[] = {0x800000e0, 0x800004a0, 0x800004e0, 0x800000c0,
            0x84021000, 0x80110584, 0x80000820, 0x80000860, 0x80000800};
        for (unsigned i = 0; i < 9; ++i) {
            reg(smr(i)) = routes[i];
            reg(s2cr(i)) = i < 6 ? i : 6;
        }
        reg(context(0)) = 0x0a9f00e0;
        reg(context(6)) = 0xe0;
        if (usbAttached) {
            reg(s2cr(8)) = 100;
            reg(context(100)) = 0x1027;
            reg(context(100) + 0x24) = 255u << 16;
        }
        reg(0x1010) = 0x1f000;
        reg(0x1810) = 1;
        reg(cb) = 0xe0;
        reg(cb + 0x10) = 0x60;
        reg(cb + 0x58) = 0x400;
        // Unused TTBR1 and MAIR1 must never be written.
        reg(cb + 0x28) = 0x77770000;
        reg(cb + 0x3c) = 0xbbccccbb;
        memset(words, 0xa5, sizeof(words));
        for (unsigned i = 0; i < 2048; ++i)
            pages[i] = 0x2a0000000ULL + (i / 4) * 5 * PAGE_SIZE + (i % 4) * page;
        pages[0] = 0x90004000; // pmap-adopted low PA.
        snapshot();
    }

    const uint64_t *table(uint64_t address) const {
        const uint64_t delta = address - tableBase;
        assert(!(address & 4095) && delta / tableStep < 6 && delta % tableStep < PAGE_SIZE);
        return words + (delta / tableStep * PAGE_SIZE + delta % tableStep) / 8;
    }

    uint64_t walk(uint32_t iova) const {
        const uint64_t ttbr = regs[(cb + 0x20) / 4] | (uint64_t(regs[(cb + 0x24) / 4]) << 32);
        const uint64_t *t = table(ttbr & 0x0000fffffffff000ULL);
        for (unsigned shift : {30u, 21u}) {
            const uint64_t entry = t[(iova >> shift) & 511];
            if (!entry) return 0;
            assert((entry & 4095) == 3);
            t = table(entry & ~4095ULL);
        }
        return t[(iova >> 12) & 511];
    }

    void walkAll(unsigned mask) const {
        for (uint64_t iova = 0; iova < 0x100000000ULL; iova += page) {
            uint64_t expected = 0;
            if (iova >= gop && iova < gop + frame) expected = iova | attributes;
            if (iova >= window && iova < window + 4 * stride) {
                const unsigned slot = unsigned((iova - window) / stride);
                const unsigned offset = unsigned(iova % stride);
                if ((mask & (1u << slot)) && offset < frame) expected = pages[offset / page] | attributes;
            }
            assert(walk(uint32_t(iova)) == expected);
        }
    }
} peer;
} // namespace

bool pmap_valid_page(ppnum_t pn) {
    const uint64_t pa = uint64_t(pn) * PAGE_SIZE;
    return (pa >= gPhysBase && pa < gPhysBase + gPhysSize && pa != 0x102000000ULL) ||
           pa == 0x90004000 || pa == gop;
}

void IODelay(unsigned us) { assert(us == 10); ++peer.delays; }
void IOSleep(unsigned ms) {
    assert(ms == 10 && (peer.reg(cb) & 1));
    ++peer.samples;
    if (peer.samples == 2) peer.reg(cb + 0x58) |= peer.fault;
    if (peer.lateOwner) peer.reg(cb + 0x20) = 0x12340000;
}

struct IOMemoryMap {
    size_t getLength() { return sizeof(peer.regs); }
    uintptr_t getVirtualAddress() { return reinterpret_cast<uintptr_t>(peer.regs); }
    void release() { ++peer.closes; }
};

struct IODeviceMemory {
    static IODeviceMemory *withRange(uint64_t base, size_t bytes) {
        static IODeviceMemory range;
        assert(base == 0x15000000 && bytes == sizeof(peer.regs));
        return &range;
    }
    IOMemoryMap *map(unsigned flags) {
        static IOMemoryMap m;
        assert(flags == (kIOMapAnywhere | kIOMapInhibitCache));
        if (peer.noMap) return nullptr;
        ++peer.maps;
        return &m;
    }
    void release() {}
};

struct IOBufferMemoryDescriptor {
    static IOBufferMemoryDescriptor *withOptions(unsigned flags, unsigned bytes, unsigned align) {
        static IOBufferMemoryDescriptor buffer;
        assert(flags == 7 && bytes == sizeof(peer.words) && align == PAGE_SIZE);
        if (peer.noMemory) return nullptr;
        ++peer.allocations;
        return &buffer;
    }
    size_t getLength() { return sizeof(peer.words); }
    void *getBytesNoCopy() { return peer.words; }
    uint64_t getPhysicalSegment(unsigned offset, size_t *length, unsigned flags) {
        assert(flags == kIOMemoryMapperNone && !(offset % PAGE_SIZE) && offset < sizeof(peer.words));
        *length = PAGE_SIZE;
        if (offset == 4 * PAGE_SIZE) {
            if (peer.badSegment == 1) *length = PAGE_SIZE - 1;
            if (peer.badSegment == 2) return tableBase;
            if (peer.badSegment == 3) return tableBase + page;
            if (peer.badSegment == 4) return 1ULL << 36;
        }
        return tableBase + tableStep * (offset / PAGE_SIZE);
    }
    void release() {
        assert(!(peer.reg(cb) & 1) && !peer.busy);
        ++peer.releases;
    }
};

#define RADXA_Q8B_DPU_SMMU_TEST
#include "../package/RadxaQ8BDpuSmmu.h"

uint32_t RadxaQ8BDpuSmmu::read(unsigned offset) const {
    assert(offset < 0xa00 || offset >= 0xc00);
    assert(offset < 0xe00 || offset >= 0x1000);
    assert(offset < context(110));
    if (offset == cb + 0x7f4 && peer.busy) { --peer.busy; return 1; }
    return peer.reg(offset);
}

uint64_t RadxaQ8BDpuSmmu::readRoot() const {
    return peer.reg(cb + 0x20) | (uint64_t(peer.reg(cb + 0x24)) << 32);
}

void RadxaQ8BDpuSmmu::writeRoot(uint64_t value) {
    ++peer.writes;
    assert(peer.cleans && !(peer.reg(cb) & 1));
    if (peer.drop == cb + 0x20) { peer.drop = 0; return; }
    if (peer.foreignRoot) { peer.reg(cb + 0x20) = 0x12340000; return; }
    peer.reg(cb + 0x20) = uint32_t(value);
    peer.reg(cb + 0x24) = uint32_t(value >> 32);
}

void RadxaQ8BDpuSmmu::write(unsigned offset, uint32_t value) {
    ++peer.writes;
    assert(peer.cleans);
    assert(offset == cb || offset == cb + 0x10 || offset == cb + 0x30 ||
           offset == cb + 0x38 || offset == cb + 0x58 || offset == cb + 0x610 || offset == cb + 0x7f0);
    if (peer.drop == offset) { peer.drop = 0; return; }
    if (offset == cb + 0x610) {
        assert(value == asid && asid && asid != 255);
        ++peer.flushes;
        return;
    }
    if (offset == cb + 0x7f0) {
        if (peer.timeout) { peer.busy = 1002; peer.timeout = false; }
        if (peer.shareAtSync) peer.reg(s2cr(7)) = 4;
        return;
    }
    if (offset == cb + 0x58) {
        assert(!(value & 0x600));
        peer.reg(offset) &= ~value;
        return;
    }
    if (offset != cb) assert(!(peer.reg(cb) & 1));
    if (offset == cb && (value & 1)) {
        assert(value == 0x1027 && peer.flushes && !peer.busy);
        assert(peer.reg(cb + 0x30) == 0x803520 && peer.reg(cb + 0x38) == 0x44);
        assert(readRoot() == (tableBase | (uint64_t(asid) << 48)));
        assert(peer.walk(gop) == (gop | attributes));
        if (peer.readOnly) value &= ~0x1006u;
    }
    if (peer.readOnly && offset == cb + 0x10) value |= 0x60;
    peer.reg(offset) = value;
}

void RadxaQ8BDpuSmmu::clean(const void *base, unsigned bytes) {
    const auto offset = reinterpret_cast<uintptr_t>(base) - reinterpret_cast<uintptr_t>(peer.words);
    assert(offset % PAGE_SIZE == 0 && offset + bytes <= sizeof(peer.words));
    assert((!offset && bytes == sizeof(peer.words)) ||
           (offset >= 2 * PAGE_SIZE && (bytes == 2025 * 8 || bytes == PAGE_SIZE)));
    if (peer.collide) {
        peer.reg(smr(127)) = 0x80001402;
        peer.reg(s2cr(127)) = 6;
    }
    ++peer.cleans;
}

static void reject(unsigned offset, uint32_t value, int reason) {
    peer.reset();
    peer.reg(offset) = value;
    peer.snapshot();
    RadxaQ8BDpuSmmu dma;
    assert(dma.probe() == reason && dma.prepare() == reason);
    assert(!peer.writes && !peer.allocations && !dma.ready() && dma.restore());
    peer.checkRestored();
}

static void admission() {
    reject(0x20, 0x4c017e80, -2);
    reject(0x24, 0x6000006f, -2);
    reject(0x28, 0x5110, -2);
    reject(0, 0x270407, -2);
    reject(0, 0x27040e, -2);
    reject(smr(4), 0, -3);
    reject(smr(4), 0x80021c00, -3);
    reject(smr(4), 0x84001000, -3);
    reject(s2cr(4), 6, -3);
    reject(s2cr(4), 0x10004, -3);
    reject(s2cr(4), 0x20004, -3);
    reject(s2cr(8), 4, -3);
    reject(s2cr(7), 110, -3);
    reject(context(109), UINT32_MAX, -3);
    reject(0x1010, 0x2f000, -3);
    reject(0x1810, 0, -3);
    for (unsigned other : {0x80001000u, 0x80001002u, 0x80001400u, 0x80001402u,
                           0x88001c02u, 0x84021000u, 0xffffffffu})
        reject(smr(127), other, -3);
    reject(cb, 0xe1, -4);
    reject(cb + 0x10, 0x38001, -4);
    reject(cb + 0x20, 4096, -4);
    reject(cb + 0x30, 28, -4);
    reject(cb + 0x38, 0xff, -4);
    reject(cb + 0x58, 0x402, -4);
    reject(cb + 0x7f4, 1, -4);
    reject(0x48, 2, -4);

    peer.reset();
    RadxaQ8BDpuSmmu dma;
    peer.noMap = true;
    assert(dma.prepare() == -2);
    peer.noMap = false;
    peer.noMemory = true;
    assert(dma.prepare() == -5);
    peer.noMemory = false;
    for (unsigned i = 1; i <= 4; ++i) {
        peer.badSegment = i;
        assert(dma.prepare() == -5 && !peer.writes);
        peer.checkRestored();
    }
    peer.badSegment = 0;
    peer.collide = 1;
    assert(dma.prepare() == -6 && !peer.writes);
    assert(peer.reg(smr(127)) == 0x80001402 && peer.allocations == peer.releases);
}

static void mappings() {
    using Dma = RadxaQ8BDpuSmmu;
    static_assert(Dma::kFramePages == 2025 && Dma::kMaxPages == 2048);
    static_assert(Dma::slotIova(0) == window && Dma::slotIova(3) == 0x11800000);
    static_assert(!Dma::slotIova(4) && !Dma::slotIova(~0u));
    static_assert(Dma::validIova(window, frame) && !Dma::validIova(window, frame + 1));
    static_assert(!Dma::validIova(window, 0) && !Dma::validIova(window + page));
    static_assert(!Dma::validIova(0x12000000) && !Dma::validIova(0x110000000ULL));
    static_assert(!Dma::validIova(gop) && !Dma::validIova(0));

    uint64_t verified[2026];
    for (bool usb : {false, true}) {
        peer.reset(usb);
        peer.readOnly = usb;
        peer.reg(context(86)) = 1;
        peer.reg(context(86) + 0x24) = 1u << 16;
        peer.reg(context(86) + 0x2c) = 2u << 16;
        peer.reg(context(6) + 0x34) = 3;
        peer.snapshot();
        Dma dma;
        assert(dma.probe() == 0 && !peer.writes && !peer.allocations);
        assert(!dma.map(0, peer.pages, 2025) && !dma.ready());
        assert(dma.prepare() == 0 && dma.ready() && !dma.faults());
        assert(dma.asid == 4 && peer.samples == 5 && dma.prepare() == -1);
        peer.walkAll(0);
        const unsigned before = peer.writes;
        for (unsigned count : {0u, 2024u, 2049u, ~0u}) assert(!dma.map(0, peer.pages, count));
        assert(!dma.map(4, peer.pages, 2025) && !dma.map(0, nullptr, 2025) && !dma.unmap(4));
        const uint64_t original = peer.pages[2024];
        for (uint64_t bad : {0ULL, 0x15000000ULL, 0xc6200000ULL, 0x102000000ULL,
                             0x1a4002000ULL, 0x2a0000001ULL, 1ULL << 36, ~0xfffULL}) {
            peer.pages[2024] = bad;
            assert(!dma.map(0, peer.pages, 2028));
        }
        peer.pages[2024] = original;
        assert(peer.writes == before && peer.cleans == 1);
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned count = i == 0 ? 2025 : i == 3 ? 2048 : 2028;
            assert(dma.map(i, peer.pages, count) == window + i * stride);
            assert(dma.verify(i, peer.pages, count) && !dma.map(i, peer.pages, count));
        }
        peer.walkAll(15);
        memset(verified, 0xff, sizeof(verified));
        peer.pages[777] += page;
        assert(!dma.verify(1, peer.pages, 2028, verified));
        peer.pages[777] -= page;
        peer.pages[2024] |= 1ULL << 53;
        assert(!dma.verify(1, peer.pages, 2025, verified));
        peer.pages[2024] &= ~(1ULL << 53);
        // A detached or aliased leaf table can still contain matching PTEs.
        for (unsigned i : {0u, 512u + (window >> 21) + 7, 3u * 2048 + 1111}) {
            peer.words[i] ^= page;
            assert(!dma.verify(1, peer.pages, 2025, verified));
            peer.words[i] ^= page;
        }
        peer.words[3 * 2048 + 2026] = attributes;
        assert(!dma.verify(1, peer.pages, 2028, verified));
        peer.words[3 * 2048 + 2026] = 0;
        for (uint64_t value : verified) assert(value == UINT64_MAX);
        assert(dma.verify(1, peer.pages, 2025, verified));
        for (unsigned i = 0; i < 2025; ++i) {
            assert(verified[i] == peer.pages[i]);
            assert(verified[i] == (peer.walk(window + stride + i * page) & 0xffffff000ULL));
        }
        assert(verified[2025] == UINT64_MAX);
        assert(dma.unmap(1) && dma.unmap(1) && !dma.verify(1, peer.pages, 2028));
        peer.walkAll(13);
        peer.pages[777] += 2 * page;
        assert(dma.map(1, peer.pages, 2025) == window + stride);
        assert(peer.walk(window + stride + 777 * page) == (peer.pages[777] | attributes));
        assert(peer.walk(window + 777 * page) != peer.walk(window + stride + 777 * page));
        assert(dma.restore() && dma.restore() && !dma.ready());
        assert(dma.prepare() == 0 && dma.restore());
        peer.checkRestored();
    }
}

static void isolation() {
    for (unsigned offset : {cb + 0x10, cb + 0x30, cb + 0x20, cb + 0x38, cb}) {
        peer.reset();
        RadxaQ8BDpuSmmu dma;
        peer.drop = offset;
        assert(dma.prepare() == (offset == cb ? -9 : -7) && dma.mismatchOffset == offset);
        assert(!dma.ready() && dma.restore());
        peer.checkRestored();
    }
    peer.reset();
    RadxaQ8BDpuSmmu dma;
    peer.fault = 0x80000002;
    assert(dma.prepare() == -9 && dma.faults() == peer.fault);
    peer.checkRestored();
    peer.fault = 0;
    peer.timeout = true;
    assert(dma.prepare() == -10 && !dma.ready() && peer.delays == 1000);
    assert(peer.allocations == peer.releases + 1 && dma.restore());
    peer.checkRestored();
    peer.shareAtSync = true;
    assert(dma.prepare() == -10 && !(peer.reg(cb) & 1));
    const unsigned before = peer.writes;
    assert(!dma.restore() && peer.writes == before && peer.allocations == peer.releases + 1);
    peer.shareAtSync = false;
    peer.reg(s2cr(7)) = 6;
    assert(dma.restore());
    peer.checkRestored();
    peer.foreignRoot = true;
    assert(dma.prepare() == -10 && !(peer.reg(cb) & 1));
    assert(!dma.restore() && peer.reg(cb + 0x20) == 0x12340000);
    peer.foreignRoot = false;
    peer.reg(cb + 0x20) = 0;
    assert(dma.restore());
    peer.checkRestored();
    peer.lateOwner = true;
    assert(dma.prepare() == -10);
    const unsigned start = peer.writes;
    assert(!dma.restore() && peer.writes == start && peer.reg(cb + 0x20) == 0x12340000);
    peer.reg(cb + 0x20) = uint32_t(tableBase);
    peer.lateOwner = false;
    assert(dma.restore());
    peer.checkRestored();

    assert(!dma.prepare() && dma.map(0, peer.pages, 2028));
    const unsigned written = peer.writes;
    peer.reg(s2cr(8)) = 4;
    assert(!dma.ready() && !dma.verify(0, peer.pages, 2025));
    assert(!dma.unmap(0) && !dma.map(1, peer.pages, 2025) && !dma.restore());
    peer.reg(s2cr(8)) = 100;
    peer.reg(context(100) + 0x24) = dma.asid << 16;
    assert(!dma.restore() && !dma.unmap(0) && peer.writes == written);
    peer.reg(context(100) + 0x24) = 255u << 16;
    assert(dma.verify(0, peer.pages, 2028));
    peer.timeout = true;
    assert(!dma.unmap(0) && !dma.ready() && !dma.map(1, peer.pages, 2025));
    assert(!dma.unmap(1) && !dma.unmap(0) && dma.unmap(0) && dma.ready());
    peer.drop = cb;
    assert(!dma.restore() && !dma.ready() && (peer.reg(cb) & 1));
    assert(peer.allocations == peer.releases + 1);
    peer.drop = cb + 0x20;
    assert(!dma.restore() && !(peer.reg(cb) & 1) && peer.reg(cb + 0x20));
    assert(dma.restore());
    peer.checkRestored();

    assert(dma.prepare() == 0 && dma.map(0, peer.pages, 2025));
    peer.reg(cb + 0x58) |= 8;
    assert(!dma.unmap(0) && !dma.ready() && dma.faults() == 8);
    assert(peer.walk(window) == (peer.pages[0] | attributes));
    assert(dma.restore() && dma.faults() == 8);
    peer.checkRestored();
}

int main() {
    admission();
    mappings();
    isolation();
    puts("Q8B DPU SMMU PASS: CB4 admission, 4 GiB walks, RO/XN slots, conflicts, rollback and retry");
}
