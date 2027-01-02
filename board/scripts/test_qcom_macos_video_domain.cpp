// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone host test. Define RADXA_Q8B_VIDEO_DOMAIN_IRIS to also link the
// staged IrisMmu/IrisIova and ArmSmmu4K{,Context,Program,Live} C objects.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#define RADXA_Q8B_VIDEO_DOMAIN_TEST
#include "../package/RadxaQ8BVideoDomain.h"
#ifdef RADXA_Q8B_VIDEO_DOMAIN_IRIS
#include "QcomIrisMmu.h"
#endif

namespace {
constexpr unsigned cb(unsigned bank) { return 0x80000 + bank * 4096; }
constexpr unsigned smr(unsigned slot) { return 0x800 + 4 * slot; }
constexpr unsigned s2cr(unsigned slot) { return 0xc00 + 4 * slot; }
constexpr uint32_t matches[] = {0x84002a00, 0x84002a07};
constexpr uint64_t tableBase = 0x181000000ULL;

struct Model {
    alignas(8) uint32_t regs[0x100000 / 4], before[0x100000 / 4];
    unsigned writes, drop, liveBank;

    volatile uint8_t *base() { return reinterpret_cast<volatile uint8_t *>(regs); }
    uint32_t &word(unsigned at) {
        assert(!(at & 3) && at < cb(110));
        assert(at < smr(128) || at >= s2cr(0));
        assert(at < s2cr(128) || at >= 0x1000);
        return regs[at / 4];
    }
    void pair(unsigned slot, uint32_t match, uint32_t route) {
        word(smr(slot)) = match;
        word(s2cr(slot)) = route;
    }
    void snapshot() { memcpy(before, regs, sizeof(regs)); }
    void unchanged() const { assert(!memcmp(before, regs, sizeof(regs))); }

    void reset() {
        memset(this, 0, sizeof(*this));
        // UFS_PROBE.LOG SMR0..8, with the display on its own table.
        word(0) = 0x270406;
        word(0x20) = 0x4c017ea2;
        word(0x24) = 0x6000006e;
        word(0x28) = 0x5111;
        const uint32_t inherited[] = {0x800000e0, 0x800004a0, 0x800004e0, 0x800000c0,
            0x84021000, 0x80110584, 0x80000820, 0x80000860, 0x80000800};
        for (unsigned i = 0; i < 9; ++i) pair(i, inherited[i], i < 6 ? i : 6);
        word(cb(0)) = 0x0a9f00e0;
        word(cb(4)) = 0x1027;
        word(cb(4) + 0x24) = 1u << 16;
        word(cb(6)) = 0xe0;
        // Inactive SMR contents are not guaranteed to be zero.
        pair(9, 0x00120044, 0x20000);
        pair(10, 0x00100022, 0);
        snapshot();
    }

    void usb() {
        pair(8, 0x80000800, 100);
        word(cb(100)) = 0x1027;
        word(cb(100) + 0x24) = 255u << 16;
    }

    void residualRoots() {
        for (unsigned b = 7; b < 100; ++b) {
            word(cb(b)) = 0xe0;
            word(cb(b) + 0x58) = 0x400; // FSR.FORMAT
            word(cb(b) + 0x20) = 0x81000000 + 4096 * b;
            word(cb(b) + 0x24) = 0x20001;
            word(cb(b) + 0x28) = 0x92000000 + 4096 * b;
            word(cb(b) + 0x2c) = 0x30001;
        }
    }

    void program(const RadxaQ8BVideoDomain &d) {
        liveBank = d.bank;
        const unsigned at = cb(d.bank);
        word(0x1000 + d.bank * 4) = 0x1f000;
        word(0x1800 + d.bank * 4) = 1;
        word(at) = 0x161;
        word(at + 0x10) = 0x38071;
        word(at + 0x20) = uint32_t(tableBase);
        word(at + 0x24) = (d.asid << 16) | (tableBase >> 32);
        word(at + 0x28) = 0;
        word(at + 0x2c) = d.asid << 16;
        word(at + 0x30) = 0x80802020;
        word(at + 0x38) = 0xff44;
        snapshot();
    }

    void expectRoutes(unsigned first, unsigned second) {
        assert(word(smr(first)) == matches[0] && word(smr(second)) == matches[1]);
        assert(word(s2cr(first)) == liveBank && word(s2cr(second)) == liveBank);
        for (unsigned sid = 0; sid < 0x8000; ++sid) {
            unsigned hits = 0;
            for (unsigned i : {first, second}) {
                const uint32_t value = word(smr(i));
                if (!((value ^ sid) & 0x7fff & ~(value >> 16))) ++hits;
            }
            assert(hits == (sid == 0x2a00 || sid == 0x2e00 || sid == 0x2a07 || sid == 0x2e07));
        }
    }
} hw;
} // namespace

uint32_t RadxaQ8BVideoDomain::read(unsigned at) const {
    assert(regs == hw.base());
    return hw.word(at);
}

void RadxaQ8BVideoDomain::write(unsigned at, uint32_t value) {
    assert(regs == hw.base());
    const bool match = at >= smr(9) && at < smr(128);
    assert(match || (at >= s2cr(9) && at < s2cr(128)));
    const unsigned index = (at - (match ? smr(0) : s2cr(0))) / 4;
    if (!match) assert(!(hw.word(smr(index)) >> 31));
    if (match && (value >> 31)) {
        assert(hw.liveBank == bank && (hw.word(cb(bank)) & 1));
        assert(hw.word(s2cr(index)) == bank && hw.word(at) == (value & 0x7fffffff));
        assert(value == matches[0] || value == matches[1] || value == 0x80000c01u);
    }
    if (++hw.writes != hw.drop) hw.word(at) = value;
}

namespace {
void preference() {
    hw.reset();
    hw.residualRoots();
    hw.usb();
    // CB7..10 retain only one nonzero TTBR half each. A routed M=0 bank
    // remains reserved even when both of its TTBRs are blank.
    for (unsigned b = 7; b <= 11; ++b) {
        for (unsigned half = 0; half < 4; ++half)
            hw.word(cb(b) + 0x20 + 4 * half) = (b - 7 == half) ? 1 : 0;
    }
    hw.pair(127, 0x80003181, 11);
    hw.word(cb(12)) |= 1;
    hw.word(cb(13) + 0x58) = 2;
    hw.word(cb(14) + 0x7f4) = 1;
    for (unsigned off : {0x20u, 0x24u, 0x28u, 0x2cu}) hw.word(cb(99) + off) = 0;
    hw.snapshot();
    RadxaQ8BVideoDomain d;
    assert(!d.pick(hw.base()) && d.bank == 99 && d.asid == 4 && d.id2 == 0x5111);
    assert(d.idleBanks == 89 && d.blankBanks == 1 && d.freeSlots == 118 && !d.reservedTypes);
    assert(!hw.writes && d.pick(hw.base()) == -EBUSY);
    hw.unchanged();
    d.unroute(hw.base());
    assert(d.detached());
    hw.unchanged();

    hw.reset();
    hw.residualRoots();
    hw.snapshot();
    // Q8B m3b-200a7a14 reported 119 slots, 93 idle banks and zero
    // blank banks. The reset TTBR contents in this model are synthetic.
    assert(!d.pick(hw.base()) && d.bank == 7 && d.asid == 2);
    assert(d.idleBanks == 93 && !d.blankBanks && d.freeSlots == 119 && !d.reservedTypes);
    assert(d.route(hw.base()) != 0 && !hw.writes);
    hw.unchanged();
    hw.program(d);
    assert(!d.route(hw.base()));
    hw.expectRoutes(9, 10);
    hw.usb(); // USB comes up after video in the board's late probe.
    d.unroute(hw.base());
    assert(d.detached() && hw.word(s2cr(8)) == 100 && hw.word(cb(100)) == 0x1027);
    assert(hw.word(smr(9)) == 0x00120044 && hw.word(s2cr(9)) == 0x20000);
    assert(hw.word(smr(10)) == 0x00100022 && !hw.word(s2cr(10)));
}

void audioBesideVideo() {
    hw.reset();
    RadxaQ8BVideoDomain iris, audio;
    assert(!iris.pick(hw.base()));
    hw.program(iris);
    assert(!iris.route(hw.base()));
    hw.usb();
    auto streams = RadxaQ8BVideoDomain::Streams::Audio;
    assert(!audio.pick(hw.base(), streams));
    assert(audio.bank != iris.bank && audio.asid != iris.asid);
    hw.program(audio);
    assert(!audio.route(hw.base()));
    assert(hw.word(smr(11)) == 0x80000c01u && hw.word(s2cr(11)) == audio.bank);
    assert(!hw.word(smr(12)));
    audio.unroute(hw.base());
    assert(audio.detached());
    hw.unchanged();
    hw.pair(61, 0x80010c00, 3); // Firmware mask includes 0xc01.
    assert(audio.pick(hw.base(), streams) == -EBUSY);
    hw.pair(61, 0x80000c00, 3);
    assert(!audio.pick(hw.base(), streams));
    hw.program(audio);
    hw.drop = hw.writes + 3;
    assert(audio.route(hw.base()) == -EIO && audio.detached());
    hw.unchanged();
}

void refusals() {
    RadxaQ8BVideoDomain d;
    hw.reset();
    assert(d.pick(nullptr) && d.pick(hw.base() + 1) && d.route(hw.base()) && !hw.writes);
    for (unsigned offset : {0u, 0x20u, 0x24u, 0x28u, 0x48u}) {
        hw.reset();
        hw.word(offset) ^= 1;
        assert(d.pick(hw.base()) && d.detached() && !hw.writes);
    }
    for (uint32_t value : {0x80002a00u, 0x80002e00u, 0x80002a07u, 0x80002e07u,
                           0x80012e06u, 0x84072a00u, 0x84002a07u}) {
        for (uint32_t action : {9u, 0x10000u, 0x20000u}) {
            hw.reset();
            hw.pair(127, value, action);
            assert(d.pick(hw.base()) == -EBUSY && !hw.writes);
        }
    }
    hw.reset();
    hw.pair(127, 0x80003181, 110);
    assert(d.pick(hw.base()) && !hw.writes);
    hw.pair(127, 0x80003181, 0x30000);
    assert(d.pick(hw.base()) && !hw.writes);

    hw.reset();
    for (unsigned i = 9; i < 127; ++i) hw.pair(i, 0, 0x30000);
    assert(d.pick(hw.base()) == -ENOSPC && d.freeSlots == 1 && d.reservedTypes == 118);
    assert(!d.idleBanks && !d.blankBanks && !hw.writes);
    hw.pair(13, 0, 0x20000);
    assert(!d.pick(hw.base()) && d.freeSlots == 2 && d.reservedTypes == 117);
    hw.program(d);
    assert(!d.route(hw.base()));
    hw.expectRoutes(13, 127);
    d.unroute(hw.base());
    hw.unchanged();

    hw.reset();
    for (unsigned b = 7; b < 100; ++b) hw.word(cb(b)) = 1;
    assert(d.pick(hw.base()) == -ENOSPC && d.freeSlots == 119 && !d.idleBanks && !hw.writes);
    hw.reset();
    for (unsigned b = 7; b < 92; ++b) {
        const unsigned a = 2 + (b - 7) * 3;
        hw.word(cb(b)) = 1;
        hw.word(cb(b) + 0x24) = a << 16;
        hw.word(cb(b) + 0x2c) = (a + 1) << 16;
        hw.word(cb(b) + 0x34) = a + 2;
    }
    assert(d.pick(hw.base()) == -ENOSPC && d.idleBanks == 8 && !hw.writes);
}

void interference() {
    for (unsigned change = 0; change < 11; ++change) {
        hw.reset();
        RadxaQ8BVideoDomain d;
        assert(!d.pick(hw.base()));
        hw.program(d);
        switch (change) {
            case 0: hw.pair(127, 0x80012e06, 6); break;
            case 1: hw.pair(127, 0x80000821, d.bank); break;
            case 2: hw.word(cb(6) + 0x2c) = d.asid << 16; break;
            case 3: hw.word(cb(4) + 0x34) = d.asid; break;
            case 4: hw.word(cb(d.bank) + 0x24) ^= 1 << 16; break;
            case 5: hw.word(cb(d.bank) + 0x58) = 2; break;
            case 6: hw.word(cb(d.bank) + 0x7f4) = 1; break;
            case 7: hw.word(s2cr(10)) = 3; break;
            case 8: hw.pair(9, 0x80003182, 9); break;
            case 9: hw.word(0) |= 8; break;
            case 10: hw.word(0x48) = 2; break;
        }
        hw.snapshot();
        assert(d.route(hw.base()) && !hw.writes);
        hw.unchanged();
    }
}

void rollback() {
    for (unsigned failure = 1; failure <= 10; ++failure) {
        hw.reset();
        RadxaQ8BVideoDomain d;
        assert(!d.pick(hw.base()));
        hw.program(d);
        hw.drop = failure;
        if (failure <= 6) {
            assert(d.route(hw.base()) != 0);
        } else {
            assert(!d.route(hw.base()) && hw.writes == 6);
            assert(d.route(hw.base()) != 0 && hw.writes == 6);
            d.unroute(hw.base());
            assert(!d.detached());
            d.unroute(hw.base());
        }
        assert(d.detached());
        d.unroute(hw.base());
        hw.unchanged();
    }
    hw.reset();
    RadxaQ8BVideoDomain d;
    assert(!d.pick(hw.base()));
    hw.program(d);
    assert(!d.route(hw.base()));
    hw.pair(10, 0x80003181, 6);
    d.unroute(hw.base());
    assert(!d.detached() && hw.word(smr(10)) == 0x80003181 && hw.word(s2cr(10)) == 6);
    hw.pair(10, matches[1], d.bank);
    d.unroute(hw.base());
    assert(d.detached());
    hw.unchanged();
}

#ifdef RADXA_Q8B_VIDEO_DOMAIN_IRIS
// Exercise the board's actual C callers, including 64-bit TTBR writes,
// W1C fault status, read-only MMU-500 bits and a nonzero raw IO cookie.
struct Iris {
    qcom_iris_mmu mmu;
    alignas(16384) uint64_t pages[8][512];
    unsigned allocated, published, bank, asid, roots, syncs, attempts, invalidatedPages;
    bool pending, synced, timeout, rejectRoot;

    static int allocate(void *cookie, uint64_t *pa, volatile uint64_t **mapping) {
        auto &f = *static_cast<Iris *>(cookie);
        if (f.allocated == 8) return 1;
        *pa = tableBase + 4096 * f.allocated;
        *mapping = f.pages[f.allocated++];
        return 0;
    }
    static volatile uint64_t *find(void *cookie, uint64_t pa) {
        auto &f = *static_cast<Iris *>(cookie);
        if ((pa & 4095) || pa < tableBase || pa >= tableBase + f.allocated * 4096) return nullptr;
        return f.pages[(pa - tableBase) / 4096];
    }
    static int overlaps(void *cookie, uint64_t pa, uint64_t bytes) {
        auto &f = *static_cast<Iris *>(cookie);
        return pa < tableBase + f.allocated * 4096 && tableBase < pa + bytes;
    }
    static int publish(void *cookie, volatile uint64_t *page, size_t bytes) {
        auto &f = *static_cast<Iris *>(cookie);
        assert(page && bytes == 4096);
        ++f.published;
        return 0;
    }
    static int read32(void *cookie, size_t at, uint32_t *out) {
        auto &f = *static_cast<Iris *>(cookie);
        assert(at < sizeof(hw.regs));
        *out = hw.word(unsigned(at));
        if (at == cb(f.bank) + 0x7f4 && f.pending) {
            if (f.timeout) *out = 1;
            else {
                f.pending = false;
                f.synced = true;
                ++f.syncs;
            }
        }
        return 0;
    }
    static int read64(void *cookie, size_t at, uint64_t *out) {
        auto &f = *static_cast<Iris *>(cookie);
        assert(at == cb(f.bank) + 0x20 || at == cb(f.bank) + 0x28);
        memcpy(out, &hw.word(unsigned(at)), 8);
        return 0;
    }
    static int write32(void *cookie, size_t offset, uint32_t value) {
        auto &f = *static_cast<Iris *>(cookie);
        assert(offset < sizeof(hw.regs));
        const unsigned at = unsigned(offset), base = cb(f.bank);
        if (at == 0x1000 + 4 * f.bank) {
            assert(value == 0x1f300);
            value = 0x1f000;
        } else if (at == 0x1800 + 4 * f.bank) {
            assert(value == 1);
        } else if (at == base) {
            assert(!(hw.word(smr(9)) >> 31) && !(hw.word(smr(10)) >> 31));
            if (value & 1) {
                assert(f.roots == 3 && f.synced && f.published && !hw.writes);
                hw.liveBank = f.bank;
            }
            value = (value & ~0x1006u) | 0x0a5f0000;
        } else if (at == base + 0x58) {
            hw.word(at) &= ~value;
            return 0;
        } else if (at == base + 0x610) {
            assert(value == f.asid && f.roots == 3);
            f.synced = false;
        } else if (at == base + 0x7f0) {
            // The kit tries another disable/sync on a failed program.
            assert(!f.pending || (f.timeout && !(hw.word(base) & 1)));
            ++f.attempts;
            f.pending = true;
        } else {
            assert(!(hw.word(base) & 1));
            assert(at == base + 0x10 || at == base + 0x30 || at == base + 0x38 || at == base + 0x3c);
            if (at == base + 0x10) value |= 0x60;
        }
        hw.word(at) = value;
        return 0;
    }
    static int write64(void *cookie, size_t at, uint64_t value) {
        auto &f = *static_cast<Iris *>(cookie);
        const unsigned base = cb(f.bank);
        assert((value >> 48) == f.asid);
        if (at == base + 0x620) {
            assert((value & 0x0000ffffffffffffULL) == 0x25800 + f.invalidatedPages);
            ++f.invalidatedPages;
            f.synced = false;
            return 0;
        }
        assert(at == base + 0x20 || at == base + 0x28);
        assert(!hw.writes && !(hw.word(base) & 1) && hw.word(base + 0x30) == 0x80802020);
        const bool lower = at == base + 0x20;
        assert(value == ((uint64_t(f.asid) << 48) | (lower ? tableBase : 0)));
        f.roots |= lower ? 1u : 2u;
        if (!lower && f.rejectRoot) return 0; // TTBR1 retained its reset value.
        memcpy(&hw.word(unsigned(at)), &value, 8);
        return 0;
    }
} iris;

void translations() {
    auto &m = iris.mmu;
    // Model the 4 MiB HFI allocation as scattered 16 KiB XNU pages.
    // Each 4 KiB subpage has to be visible from the same device range.
    qcom_iris_segment queue[256];
    for (unsigned i = 0; i < 256; ++i) queue[i] = {0x120000000ULL + i * 32768, 16384};
    uint32_t address = 0;
    const qcom_iris_segment outside = {1ULL << 36, 4096};
    assert(qcom_iris_mmu_map(&m, &outside, 1, 4096, &address) && !address && !m.iova.allocated && !m.poisoned);
    assert(!qcom_iris_mmu_map(&m, queue, 256, 1 << 20, &address) && address == 0x25800000);
    assert(m.state.tables.leaf_pages == 1024 && m.iova.allocated == 4u << 20);
    assert(iris.syncs == 2 && m.state.context_offset == cb(iris.bank));
    const auto walk = [](uint32_t va) {
        const volatile uint64_t *table = iris.pages[0];
        for (unsigned shift : {30u, 21u}) {
            const uint64_t entry = table[(va >> shift) & 511];
            if (!entry) return uint64_t(0);
            assert((entry & 4095) == 3);
            table = Iris::find(&iris, entry & ~4095ULL);
            assert(table);
        }
        return uint64_t(table[(va >> 12) & 511]);
    };
    constexpr uint64_t attrs = 0x0060000000000f47ULL; // nG, AF, IS, RW, WB, XN
    for (unsigned page = 0; page < 1024; ++page) {
        const uint64_t physical = queue[page / 4].physical + (page % 4) * 4096;
        assert(walk(address + page * 4096) == (physical | attrs));
    }
    assert(!walk(address - 4096) && !walk(address + (4u << 20)) && !walk(0xdffff000));
    assert(!qcom_iris_mmu_unmap(&m, address, 4u << 20) && !m.iova.allocated && !m.count);
    assert(iris.syncs == 3 && !iris.invalidatedPages);
    for (unsigned page = 0; page < 1024; ++page) assert(!walk(address + page * 4096));
    // Reuse the first device address after TLBIASID, up to the last PA
    // page supported by ID2.OAS. Small unmaps use page invalidation.
    const qcom_iris_segment pages[] = {{0x190000000ULL, 4096}, {(1ULL << 36) - 4096, 4096}};
    assert(!qcom_iris_mmu_map(&m, pages, 2, 4096, &address) && address == 0x25800000);
    assert(walk(address) == (pages[0].physical | attrs));
    assert(walk(address + 4096) == (pages[1].physical | attrs));
    assert(!walk(address - 4096) && !walk(address + 8192) && !walk(0xdffff000));
    assert(!qcom_iris_mmu_unmap(&m, address, 8192) && !m.iova.allocated && !m.count);
    assert(!walk(address) && !walk(address + 4096) && iris.invalidatedPages == 2 && iris.syncs == 4);
}

void handoff(bool blank, bool rejectRoot, bool timeout) {
    hw.reset();
    hw.residualRoots();
    hw.usb();
    if (blank)
        for (unsigned off : {0x20u, 0x24u, 0x28u, 0x2cu}) hw.word(cb(48) + off) = 0;
    RadxaQ8BVideoDomain d;
    assert(!d.pick(hw.base()) && d.bank == (blank ? 48u : 7u) && d.asid == 2);
    memset(&iris, 0, sizeof(iris));
    iris.bank = d.bank;
    iris.asid = d.asid;
    iris.rejectRoot = rejectRoot;
    iris.timeout = timeout;
    const ArmSmmu4KTablePages pages = {&iris, Iris::allocate, Iris::find, Iris::overlaps};
    const ArmSmmu4KLiveVisibility visibility = {&iris, Iris::publish};
    const qcom_iris_mmu_memory memory = {
        nullptr, [](void *, size_t bytes) { return malloc(bytes); },
        [](void *, void *p, size_t) { free(p); }
    };
    const ArmSmmu4KIo io = {&iris, sizeof(hw.regs), Iris::read32, Iris::read64, Iris::write32,
                            Iris::write64, [](void *) { return 0; }};
    auto &m = iris.mmu;
    assert(!qcom_iris_mmu_prepare(&m, &memory, &pages, &visibility, 36));
    assert(m.arena.config.input_bits == 32 && m.arena.config.output_bits == 36);
    assert(m.arena.iova == 0x25800000 && m.arena.iova + m.arena.bytes == 0xe0000000);
    const int rc = qcom_iris_mmu_program(&m, &io, d.bank, d.asid, 16);
    assert(iris.roots == 3 && !hw.writes);
    if (rejectRoot || timeout) {
        assert(rc && m.poisoned && !m.programmed && !hw.liveBank && !(hw.word(cb(d.bank)) & 1));
        assert(m.last_status == (timeout ? ArmSmmu4KTimeout : ArmSmmu4KStateMismatch));
        assert(iris.attempts == 2 && iris.syncs == (timeout ? 0u : 2u));
        assert(d.route(hw.base()) && !hw.writes);
        return;
    }
    assert(!rc && m.programmed && iris.syncs == 1 && hw.liveBank == d.bank);
    hw.snapshot();
    assert(!d.route(hw.base()));
    hw.expectRoutes(9, 10);
    translations();
    hw.expectRoutes(9, 10);
    d.unroute(hw.base());
    assert(d.detached());
    hw.unchanged();
    assert(!qcom_iris_mmu_disable(&m) && !m.programmed);
    assert(!(hw.word(cb(iris.bank)) & 1) && iris.syncs == 5);
    qcom_iris_mmu_free(&m);
}

void aperture() {
    qcom_iris_iova space = {};
    constexpr uint32_t first = 0x25800000, end = 0xe0000000;
    qcom_iris_iova_init(&space, QCOM_IRIS_IOVA_BASE, QCOM_IRIS_IOVA_END);
    assert(qcom_iris_iova_alloc(&space, end - first, 1 << 20) == first);
    assert(!space.count && !qcom_iris_iova_alloc(&space, 1, 4096));
    for (unsigned invalid : {0u, first - 4096, end, 0xfffff000u})
        assert(!qcom_iris_iova_free(&space, invalid, 4096));
    assert(!qcom_iris_iova_free(&space, end - 4096, 4097));
    assert(!qcom_iris_iova_free(&space, first, UINT64_MAX));
    assert(!space.count && space.allocated == end - first);
    assert(qcom_iris_iova_free(&space, end - 4096, 4096));
    assert(qcom_iris_iova_alloc(&space, 1, 4096) == end - 4096);
    assert(qcom_iris_iova_free(&space, first, end - first));
    assert(!space.allocated && space.count == 1 && space.free[0].start == first && space.free[0].end == end);
    qcom_iris_iova_init(&space, UINT32_MAX, UINT32_MAX);
    assert(!space.count);
}
#endif
} // namespace

int main() {
    preference();
    audioBesideVideo();
    refusals();
    interference();
    rollback();
#ifdef RADXA_Q8B_VIDEO_DOMAIN_IRIS
    aperture();
    handoff(true, false, false);
    handoff(false, false, false);
    handoff(false, true, false);
    handoff(false, false, true);
    puts("Iris MMU and IOVA PASS");
#endif
    puts("Q8B video domain PASS");
}
