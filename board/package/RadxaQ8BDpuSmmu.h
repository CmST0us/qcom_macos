// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B MDSS0, based on RadxaQ8BUsbDma.h and ShengUfs/NativeUfs.cpp (dpuEnable).
// See ../UNIXNU-LICENSE. The 16 KiB CPU page contains four 4 KiB SMMU pages.
#pragma once
#include <stdint.h>

#ifndef RADXA_Q8B_DPU_SMMU_TEST
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <mach/vm_param.h>
extern "C" boolean_t pmap_valid_page(ppnum_t);
extern "C" unsigned long gPhysBase, gPhysSize;
#endif

// One boot-lifetime owner. Serialize takeover with USB/UFS initialization.
// prepare/restore require the DPU fetching only the validated firmware GOP.
// Keep each descriptor prepared until the last fetch retires AND unmap or
// restore succeeds. Do not access Apps SMMU after platform power-down starts.
struct RadxaQ8BDpuSmmu {
    static constexpr unsigned kSlots = 4, kSlotBytes = 8u << 20, kPage = 4096;
    static constexpr unsigned kFrameBytes = 7680 * 1080, kFramePages = kFrameBytes / kPage;
    static constexpr unsigned kMaxPages = kSlotBytes / kPage;
    static constexpr uint32_t kWindow = 0x10000000, kLimit = kWindow + kSlots * kSlotBytes;
    static constexpr uint32_t kGop = 0xc6200000;
    static_assert(kFramePages == 2025 && kFramePages * kPage == kFrameBytes);

    static constexpr uint32_t slotIova(unsigned slot) {
        return slot < kSlots ? kWindow + slot * kSlotBytes : 0;
    }

    // Only a plane base is a valid source address. Padding is never mapped.
    static constexpr bool validIova(uint64_t iova, uint64_t bytes = kFrameBytes) {
        return iova >= kWindow && iova < kLimit && !((iova - kWindow) % kSlotBytes) &&
               bytes && bytes <= kFrameBytes;
    }

    RadxaQ8BDpuSmmu() = default;
    RadxaQ8BDpuSmmu(const RadxaQ8BDpuSmmu &) = delete;
    RadxaQ8BDpuSmmu &operator=(const RadxaQ8BDpuSmmu &) = delete;

    // First failed readback. Never export the TTBR or a table address.
    unsigned mismatchOffset = 0, mismatchExpected = 0, mismatchActual = 0, mismatchMask = 0;
    unsigned asid = 0, lastFault = 0;

    int probe() {
        Guard guard;
        if (!guard.held || state != Idle) return -1;
        const int result = inspect();
        release();
        return result;
    }

    // Zero on success. -10 means ownership or TLB completion is uncertain;
    // retain this object and retry restore only while GOP is still latched.
    int prepare() {
        Guard guard;
        if (!guard.held || state != Idle) return -1;
        int result = inspect();
        if (!result && !buildTables()) result = -5;
        // Allocation can sleep. Compare the complete inherited state again.
        if (!result && (!exclusive() || !matches(saved) || !healthy())) result = -6;
        if (result) {
            release();
            return result;
        }

        state = Installing;
        current = saved;
        // TCR2.SEP=upstream, 36-bit PA, 32-bit IOVA, TTBR1 disabled,
        // coherent 4 KiB walks. Attribute 0 is Normal NC, as on Direct.
        if (!set(kTcr2, 0x38001, current.tcr2, kTcr2Mask) ||
            !set(kTcr, 0x803520, current.tcr, kTcrMask) ||
            !setRoot(tablePa[0] | (uint64_t(asid) << 48)) ||
            !set(kMair, 0x44, current.mair) || !matches(current)) return rollback(-7);
        if (!exclusive() || !invalidate() || !exclusive() || !matches(current) || !healthy())
            return rollback(-8);
        // No stall, no interrupt. Check the inherited scanout for three
        // 60 Hz frame periods before offering any IOSurface to the display.
        if (!set(kControl, 0x1027, current.control, kControlMask)) return rollback(-9);
        for (unsigned i = 0; i < 5; ++i) {
            IOSleep(10);
            if (!healthy()) return rollback(-9);
        }
        if (!exclusive() || !matches(current)) return rollback(-9);
        state = Live;
        return 0;
    }

    bool ready() {
        Guard guard;
        return guard.held && online() && exclusive();
    }

    uint32_t faults() {
        Guard guard;
        if (!guard.held) return UINT32_MAX;
        if (state != Idle) lastFault |= read(kFsr) & kFaults;
        return lastFault;
    }

    // Caller supplies a stable list of physical (kIOMemoryMapperNone) 4K
    // pages. A zero return has published no new mapping. No live replacement.
    uint32_t map(unsigned slot, const uint64_t *pages, unsigned count) {
        Guard guard;
        if (!guard.held || slot >= kSlots || occupied[slot] || !pages ||
            count < kFramePages || count > kMaxPages || !online()) return 0;
        for (unsigned i = 0; i < count; ++i)
            if (!surfacePage(pages[i])) return 0;
        uint64_t *leaf = slotTable(slot);
        for (unsigned i = 0; i < kMaxPages; ++i)
            if (leaf[i]) return 0;
        if (!exclusive() || !online() || !linked(slot)) return 0;
        // ArmSmmu4KLive: invalid -> valid needs publication only. Every
        // previous valid -> invalid transition completed TLBIASID first.
        for (unsigned i = 0; i < kFramePages; ++i) leaf[i] = pages[i] | kLeaf;
        clean(leaf, kFramePages * sizeof(uint64_t));
        occupied[slot] = true;
        return slotIova(slot);
    }

    // After a complete match, optionally return exactly kFramePages PA values
    // to the trusted caller for its digest. The 23 guard pages have no PA.
    // Use the actual walk's leaves, stripping every bit outside PA[35:12].
    bool verify(unsigned slot, const uint64_t *pages, unsigned count, uint64_t *verifiedPages = nullptr) {
        Guard guard;
        if (!guard.held || slot >= kSlots || !occupied[slot] || !pages ||
            count < kFramePages || count > kMaxPages || !online() || !linked(slot)) return false;
        const volatile uint64_t *leaf = slotTable(slot);
        constexpr uint64_t addressMask = (1ULL << 36) - kPage;
        for (unsigned i = 0; i < kFramePages; ++i)
            if ((pages[i] & ~addressMask) || leaf[i] != (pages[i] | kLeaf)) return false;
        for (unsigned i = kFramePages; i < kMaxPages; ++i)
            if (leaf[i]) return false;
        if (!exclusive() || !online()) return false;
        if (verifiedPages) {
            for (unsigned i = 0; i < kFramePages; ++i)
                verifiedPages[i] = leaf[i] & addressMask;
        }
        return true;
    }

    // On timeout keep the old descriptor pinned. Only retry this slot or
    // restore the whole bank after a confirmed return to GOP.
    bool unmap(unsigned slot) {
        Guard guard;
        if (!guard.held || slot >= kSlots || state != Live ||
            (pending != kSlots && pending != slot)) return false;
        if (!occupied[slot]) return true;
        if (!exclusive() || !matches(current) || !healthy() || !linked(slot)) return false;
        pending = slot;
        uint64_t *leaf = slotTable(slot);
        for (unsigned i = 0; i < kMaxPages; ++i) leaf[i] = 0;
        clean(leaf, kMaxPages * sizeof(uint64_t));
        if (!invalidate() || !exclusive() || !matches(current) || !healthy()) return false;
        occupied[slot] = false;
        pending = kSlots;
        return true;
    }

    bool restore() {
        Guard guard;
        return guard.held && restoreLocked();
    }

private:
    // UFS_PROBE.LOG and round 102: exactly one SMR, four SIDs, one CB.
    // The only writable offsets in this driver are inside CB4.
    static constexpr unsigned kBank = 4, kGroup = 4, kBanks = 110, kGroups = 128;
    static constexpr uint32_t kSmr = 0x84021000;
    static constexpr unsigned kControl = 0x84000, kTcr2 = kControl + 0x10;
    static constexpr unsigned kRoot = kControl + 0x20, kTcr = kControl + 0x30;
    static constexpr unsigned kMair = kControl + 0x38, kFsr = kControl + 0x58;
    static constexpr unsigned kTlbi = kControl + 0x610, kSync = kControl + 0x7f0;
    static constexpr unsigned kStatus = kControl + 0x7f4;
    // As on Q8B USB, AFE/TRE and ASIDPNE can read as zero; TBI can read
    // as one. ASIDs are reserved across all active or routed contexts.
    static constexpr uint32_t kControlMask = 0x1f1, kTcr2Mask = 0x38017, kTcrMask = 0xc0ffbf;
    static constexpr uint32_t kFaults = 0xc00001fe; // exclude FSR.FORMAT
    static constexpr unsigned kCpuPage = 16384, kBytes = (2 + kSlots) * kCpuPage;
    static_assert(kMaxPages * sizeof(uint64_t) == kCpuPage);
    static_assert(!(kGop & ((1u << 21) - 1)) && kLimit <= (1u << 30));
    // PXN, UXN, nG, AF, RO for both privilege levels, page descriptor.
    static constexpr uint64_t kLeaf = (3ULL << 53) | (3u << 10) | (3u << 6) | 3u;

    struct Guard {
        inline static bool busy = false;
        bool held = !__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE);
        ~Guard() { if (held) __atomic_clear(&busy, __ATOMIC_RELEASE); }
    };

    enum State { Idle, Installing, Live, Restoring } state = Idle;
    struct Image {
        uint32_t control, tcr2, tcr, mair;
        uint64_t root;
    } saved = {}, current = {};
    IOMemoryMap *mapping = nullptr;
    volatile uint32_t *regs = nullptr;
    IOBufferMemoryDescriptor *tables = nullptr;
    uint64_t *data = nullptr;
    uint64_t tablePa[2 + kSlots] = {};
    bool occupied[kSlots] = {};
    unsigned pending = kSlots;

#ifdef RADXA_Q8B_DPU_SMMU_TEST
    uint32_t read(unsigned offset) const;
    uint64_t readRoot() const;
    void write(unsigned offset, uint32_t value);
    void writeRoot(uint64_t value);
    static void clean(const void *base, unsigned bytes);
#else
    static void barrier() { __asm__ volatile("dsb sy" ::: "memory"); }
    uint32_t read(unsigned offset) const {
        const uint32_t value = regs[offset / 4];
        barrier();
        return value;
    }
    uint64_t readRoot() const {
        const uint64_t value = *reinterpret_cast<volatile uint64_t *>(regs + kRoot / 4);
        barrier();
        return value;
    }
    void write(unsigned offset, uint32_t value) {
        regs[offset / 4] = value;
        barrier();
    }
    void writeRoot(uint64_t value) {
        *reinterpret_cast<volatile uint64_t *>(regs + kRoot / 4) = value;
        barrier();
    }
    static void clean(const void *base, unsigned bytes) {
        for (unsigned offset = 0; offset < bytes; offset += 64)
            __asm__ volatile("dc cvac, %0" :: "r"(static_cast<const uint8_t *>(base) + offset) : "memory");
        barrier();
    }
#endif

    bool check(unsigned offset, uint32_t actual, uint32_t expected, uint32_t mask = ~0u) {
        if (!((actual ^ expected) & mask)) return true;
        if (!mismatchMask) {
            mismatchOffset = offset;
            mismatchActual = actual;
            mismatchExpected = expected;
            mismatchMask = mask;
        }
        return false;
    }

    bool matches(const Image &image) {
        return check(kControl, read(kControl), image.control, kControlMask) &&
               check(kTcr2, read(kTcr2), image.tcr2, kTcr2Mask) &&
               check(kTcr, read(kTcr), image.tcr, kTcrMask) &&
               check(kRoot, readRoot() == image.root, 1) &&
               check(kMair, read(kMair), image.mair);
    }

    bool set(unsigned offset, uint32_t value, uint32_t &observed, uint32_t mask = ~0u) {
        write(offset, value);
        observed = read(offset);
        return check(offset, observed, value, mask);
    }

    bool setRoot(uint64_t value) {
        writeRoot(value);
        const uint64_t actual = readRoot();
        // A blocked write leaves our previous image intact. A third root
        // belongs to an unknown owner and must fail the rollback check.
        if (!check(kRoot, actual == value, 1)) return false;
        current.root = value;
        return true;
    }

    bool geometry() {
        return check(0x20, read(0x20), 0x4c017ea2) && check(0x24, read(0x24), 0x6000006e) &&
               check(0x28, read(0x28), 0x5111) && check(0, read(0), 0x400, 0x409);
    }

    bool route() {
        return check(0x810, read(0x810), kSmr) && check(0xc10, read(0xc10), kBank) &&
               check(0x1010, read(0x1010), 0x1f000) && check(0x1810, read(0x1810), 1);
    }

    bool exclusive() {
        if (!geometry() || !route()) return false;
        bool routed[kBanks] = {}, used[256] = {};
        // IDR0 reports 162 groups. Only 128 SMR/S2CR pairs are reliable
        // on this MMU-500 (qcom_smmu_cfg_probe, RadxaQ8BUsbDma).
        for (unsigned i = 0; i < kGroups; ++i) {
            if (i == kGroup) continue;
            const uint32_t smr = read(0x800 + 4 * i);
            if (!(smr >> 31)) continue;
            // Compare the intersection of BOTH masks, including 0x1402.
            const uint32_t ignore = (smr | kSmr) >> 16;
            if (!((smr ^ kSmr) & 0x7fff & ~ignore)) return false;
            const uint32_t routeWord = read(0xc00 + 4 * i);
            const unsigned type = (routeWord >> 16) & 3, bank = routeWord & 255;
            if (type == 3) return false;
            if (type) continue;
            if (bank == kBank || bank >= kBanks) return false;
            routed[bank] = true;
        }
        for (unsigned b = 0; b < kBanks; ++b) {
            if (b == kBank) continue;
            const unsigned cb = (128 + b) * kPage;
            const uint32_t control = read(cb);
            if (control == UINT32_MAX) return false;
            if (!routed[b] && !(control & 1)) continue;
            used[(read(cb + 0x24) >> 16) & 255] = true;
            used[(read(cb + 0x2c) >> 16) & 255] = true;
            used[read(cb + 0x34) & 255] = true;
        }
        // USB allocates from 255 down. Use the low end and reserve ASID 0.
        if (!asid) {
            for (unsigned a = 1; a < 256; ++a)
                if (!used[a]) { asid = a; break; }
        }
        return asid && asid < 256 && !used[asid] && route();
    }

    bool idleTlb() { return check(kStatus, read(kStatus), 0, 1); }

    bool healthy() {
        lastFault |= read(kFsr) & kFaults;
        return !lastFault && check(0x48, read(0x48), 0) && idleTlb();
    }

    bool online() {
        return state == Live && pending == kSlots && route() && matches(current) && healthy();
    }

    int inspect() {
        mismatchOffset = mismatchActual = mismatchExpected = mismatchMask = lastFault = asid = 0;
        IODeviceMemory *range = IODeviceMemory::withRange(0x15000000, 0x100000);
        if (!range) return -2;
        mapping = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        if (!mapping || mapping->getLength() != 0x100000) return -2;
        regs = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
        if (!regs || !geometry()) return -2;
        if (!exclusive()) return -3;
        saved = {read(kControl), read(kTcr2), read(kTcr), read(kMair), readRoot()};
        if (!check(kControl, saved.control, 0xe0, kControlMask) ||
            !check(kTcr2, saved.tcr2, 0x60, kTcr2Mask) || !check(kTcr, saved.tcr, 0, kTcrMask) ||
            !check(kRoot, saved.root == 0, 1) || !check(kMair, saved.mair, 0) || !healthy()) return -4;
        return 0;
    }

    bool invalidate() {
        write(kTlbi, asid);
        write(kSync, ~0u);
        for (unsigned poll = 0; poll < 1000; ++poll) {
            if (!(read(kStatus) & 1)) return true;
            IODelay(10);
        }
        return idleTlb();
    }

    int rollback(int reason) { return restoreLocked() ? reason : -10; }

    bool restoreLocked() {
        if (state == Idle) return true;
        if (!exclusive() || !matches(current)) return false;
        state = Restoring;
        // Restore M=0 before withdrawing TTBR0. A blocked write keeps the
        // previous image available so a later retry can prove ownership.
        if (current.control != saved.control &&
            !set(kControl, saved.control, current.control, kControlMask)) return false;
        if (!idleTlb() || !invalidate() || !exclusive() || !matches(current)) return false;
        if (current.tcr2 != saved.tcr2 && !set(kTcr2, saved.tcr2, current.tcr2, kTcr2Mask)) return false;
        if (current.tcr != saved.tcr && !set(kTcr, saved.tcr, current.tcr, kTcrMask)) return false;
        if (current.root != saved.root && !setRoot(saved.root)) return false;
        if (current.mair != saved.mair && !set(kMair, saved.mair, current.mair)) return false;
        const uint32_t fault = read(kFsr) & kFaults;
        lastFault |= fault;
        if (fault & (1u << 30)) return false;
        if (fault) write(kFsr, fault);
        if ((read(kFsr) & kFaults) || !matches(saved) || !exclusive()) return false;
        state = Idle;
        release();
        return true;
    }

    void release() {
        for (bool &slot : occupied) slot = false;
        pending = kSlots;
        if (tables) tables->release();
        if (mapping) mapping->release();
        tables = nullptr;
        mapping = nullptr;
        regs = nullptr;
        data = nullptr;
    }

    static bool ram(uint64_t pa) {
        // Q8B's XNU pmap includes adopted low pages and excludes EFI holes.
        // Reject the full no-map splash reservation even if pmap changes.
        return pa >= 0x80000000ULL && !(pa & (kPage - 1)) &&
               pa <= gPhysBase + gPhysSize - kPage && (pa < kGop || pa >= kGop + 0x2400000) &&
               pmap_valid_page(ppnum_t(pa / kCpuPage));
    }

    bool surfacePage(uint64_t pa) const {
        if (!ram(pa)) return false;
        for (uint64_t base : tablePa)
            if ((pa & ~uint64_t(kCpuPage - 1)) == base) return false;
        return true;
    }

    uint64_t *slotTable(unsigned slot) { return data + (2 + slot) * kMaxPages; }

    bool linked(unsigned slot) const {
        if (data[0] != ((tablePa[0] + kPage) | 3)) return false;
        const uint64_t *l2 = data + 512 + (slotIova(slot) >> 21);
        for (unsigned i = 0; i < 4; ++i)
            if (l2[i] != ((tablePa[2 + slot] + i * kPage) | 3)) return false;
        return true;
    }

    bool buildTables() {
        constexpr uint64_t limit = 0x400000000ULL;
        if (PAGE_SIZE != kCpuPage || gPhysBase < 0x80000000 || gPhysBase >= limit ||
            gPhysSize < kCpuPage || gPhysSize > limit - gPhysBase) return false;
        tables = IOBufferMemoryDescriptor::withOptions(
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone), kBytes, kCpuPage);
        if (!tables || tables->getLength() != kBytes) return false;
        data = static_cast<uint64_t *>(tables->getBytesNoCopy());
        if (!data || (reinterpret_cast<uintptr_t>(data) & (kCpuPage - 1))) return false;
        for (unsigned i = 0; i < 2 + kSlots; ++i) {
            IOByteCount length = 0;
            const uint64_t pa = tables->getPhysicalSegment(i * kCpuPage, &length, kIOMemoryMapperNone);
            if (length < kCpuPage || (pa & (kCpuPage - 1)) || !ram(pa) ||
                pa > gPhysBase + gPhysSize - kCpuPage) return false;
            for (unsigned j = 0; j < i; ++j)
                if (pa == tablePa[j]) return false;
            tablePa[i] = pa;
        }
        // CPU page 0 holds L1 and L2[0,3]. Each other CPU page holds
        // four L3 tables covering exactly one 8 MiB window, GOP first.
        bzero(data, kBytes);
        uint64_t *low = data + 512, *high = data + 1024;
        data[0] = (tablePa[0] + kPage) | 3;
        data[3] = (tablePa[0] + 2 * kPage) | 3;
        for (unsigned i = 0; i < 4; ++i) {
            high[((kGop >> 21) & 511) + i] = (tablePa[1] + i * kPage) | 3;
            for (unsigned slot = 0; slot < kSlots; ++slot)
                low[(slotIova(slot) >> 21) + i] = (tablePa[2 + slot] + i * kPage) | 3;
        }
        for (unsigned i = 0; i < kFramePages; ++i)
            data[kMaxPages + i] = (kGop + i * kPage) | kLeaf;
        clean(data, kBytes);
        return true;
    }
};
