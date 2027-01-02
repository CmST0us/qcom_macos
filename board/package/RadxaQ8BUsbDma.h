// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
// Stage 1 programming follows UniXNU/QcomDwc3 (7a21e1b4), QcomDwc3.cpp
// smmuIdentity(), and ../drivers/ShengUfs/SmmuTakeover.h. ARM IHI 0062D.c.
#pragma once

#ifndef QCOM_MACOS_USB_DMA_TEST
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <mach/vm_param.h>
extern "C" uintptr_t ml_io_map(uintptr_t, size_t);
extern "C" boolean_t pmap_valid_page(ppnum_t);
extern "C" unsigned long gPhysBase, gPhysSize;
extern "C" void radxa_q8b_usb_point(unsigned);
#endif

// USB MP must be halted throughout prepare() and restore(). The caller owns
// the controller. Keep the register mapping and wired tables until reboot.
struct RadxaQ8BUsbDma {
    unsigned slot = 0, bank = 0, previousBank = 0, previousSctlr = 0, previousCba2r = 0;
    unsigned mismatchOffset = 0, mismatchExpected = 0, mismatchActual = 0, mismatchMask = 0;

    RadxaQ8BUsbDma() = default;
    RadxaQ8BUsbDma(const RadxaQ8BUsbDma &) = delete;
    RadxaQ8BUsbDma &operator=(const RadxaQ8BUsbDma &) = delete;

    int prepare() {
        Guard guard;
        if (!guard.held || state != Idle) return -1;
        mismatchOffset = mismatchExpected = mismatchActual = mismatchMask = 0;
        mismatchRecorded = false;
        if (!regs) regs = reinterpret_cast<volatile uint32_t *>(ml_io_map(0x15000000, 0x100000));
        if (!regs || !geometry()) return -2;
        slot = kSlot;
        oldRoute = read(kRoute);
        previousBank = oldRoute & 255;
        if (!check(kRoute, kShared, oldRoute, kType | 255)) return -3;
        previousSctlr = read(context(kShared));
        previousCba2r = read(cba2r(kShared));
        Usage used = {};
        if (!inspect(oldRoute, used)) return -3;
        if (!selectBank(used)) return -5;
        if (!root && !buildTables()) return -4;

        const unsigned cb = context(bank);
        savedControl = read(cb);
        savedCbar = read(cbar(bank));
        savedCba2r = read(cba2r(bank));
        for (unsigned i = 0; i < kFields; ++i) saved[i] = read(cb + offsets[i]);
        // Building the table can sleep. Recheck ownership before the first write.
        point(4);
        if (!isolated(oldRoute) || !idle(bank) || !matches(cb, savedControl)) return -5;
        state = Configuring;
        if (!set(cb, 0, 1) || !set(cba2r(bank), 1, 1) || !installCbar() || !installTables())
            return rollback(-6);
        point(5);
        if (!invalidate()) return rollback(-7);
        point(6);
        state = Enabled;
        if (!set(cb, kControl, kControlMask) || !matches(cb + kFsr, 0, kFaults)) return rollback(-8);
        point(7);
        if (!isolated(oldRoute)) return rollback(-8);
        // SMR[8] stays valid. Change only its translation context index.
        if (!set(kRoute, route()) || !isolated(route()) || !matches(cb + kFsr, 0, kFaults))
            return rollback(-9);
        state = Attached;
        return 0;
    }

    unsigned faults() {
        Guard guard;
        return guard.held && state == Attached ? (read(context(bank) + kFsr) & kFaults) : 0;
    }

    bool restore() {
        Guard guard;
        return guard.held && restoreLocked();
    }

private:
    struct Guard {
        inline static bool busy = false;
        bool held = !__atomic_test_and_set(&busy, __ATOMIC_ACQUIRE);
        ~Guard() { if (held) __atomic_clear(&busy, __ATOMIC_RELEASE); }
    };

    static constexpr unsigned kSlot = 8, kShared = 6, kSid = 0x800;
    // qcom_smmu_cfg_probe and ShengUfs cap the firmware-visible SMR/S2CR
    // pairs at 128. IDR0.NUMSMRG includes unreliable extra groups.
    static constexpr unsigned kBanks = 110, kGroups = 128, kType = 3u << 16;
    static constexpr unsigned kRoute = 0xc00 + 4 * kSlot;
    static constexpr unsigned kFsr = 0x58, kTlbiAsid = 0x610, kSync = 0x7f0, kStatus = 0x7f4;
    static constexpr uint32_t kFaults = 0xc00001fe; // exclude FORMAT and reserved bits
    static constexpr unsigned context(unsigned b) { return (128 + b) * 4096; }
    static constexpr unsigned cbar(unsigned b) { return 0x1000 + 4 * b; }
    static constexpr unsigned cba2r(unsigned b) { return 0x1800 + 4 * b; }
    // ASIDPNE, fault reporting without stalling or interrupting, AFE, TRE, M.
    static constexpr unsigned kControl = (1u << 12) | (1u << 5) | 7u;
    // AFE/TRE are implicit. ASIDPNE can read as zero on Qualcomm MMU-500.
    // As in ArmSmmu4KContext.c, the ASID is unique across the controller.
    static constexpr unsigned kControlMask = 0xf1;
    // TCR2, TCR, TTBR0, TTBR1, MAIR0, MAIR1. TCR selects the TTBR format.
    static constexpr unsigned offsets[] = {0x10, 0x30, 0x20, 0x24, 0x28, 0x2c, 0x38, 0x3c};
    static constexpr unsigned kFields = sizeof(offsets) / sizeof(offsets[0]);
    // TCR2.SEP/AS/PASize and TCR.EPD1/A1/TG0/SH0/ORGN0/IRGN0/EPD0/T0SZ.
    static constexpr uint32_t masks[kFields] = {0x38017, 0xc0ffbf, ~0u, ~0u, ~0u, ~0u, ~0u, ~0u};
    enum State { Idle, Configuring, Enabled, Attached } state = Idle;
    bool mismatchRecorded = false;
    volatile uint32_t *regs = nullptr;
    IOBufferMemoryDescriptor *tables = nullptr;
    uint64_t root = 0;
    uint32_t oldRoute = 0, asid = 0, savedControl = 0, savedCbar = 0, savedCba2r = 0;
    uint32_t saved[kFields] = {};

#ifdef QCOM_MACOS_USB_DMA_TEST
    static void point(unsigned) {}
    uint32_t read(unsigned offset) const;
    void write(unsigned offset, uint32_t value);
    static void clean(void *, unsigned);
#else
    static void point(unsigned value) { radxa_q8b_usb_point(value); }
    uint32_t read(unsigned offset) const { return regs[offset / 4]; }
    void write(unsigned offset, uint32_t value) {
        regs[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    static void clean(void *base, unsigned bytes) {
        const uintptr_t start = reinterpret_cast<uintptr_t>(base);
        for (uintptr_t p = start; p < start + bytes; p += 64)
            __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
#endif

    bool check(unsigned offset, uint32_t expected, uint32_t actual, uint32_t mask) {
        if (!((expected ^ actual) & mask)) return true;
        if (mismatchRecorded) return false;
        mismatchRecorded = true;
        mismatchOffset = offset;
        // TTBR halves contain physical addresses. Only identify the failing register.
        if (offset >= context(bank) + 0x20 && offset < context(bank) + 0x30) {
            IOLog("[Q8B] USB DMA TTBR mismatch off=%x\n", offset);
        } else {
            mismatchExpected = expected;
            mismatchActual = actual;
            mismatchMask = mask;
            IOLog("[Q8B] USB DMA off=%x expected=%x actual=%x mask=%x\n", offset, expected, actual, mask);
        }
        return false;
    }

    bool matches(unsigned offset, uint32_t expected, uint32_t mask = ~0u) {
        return check(offset, expected, read(offset), mask);
    }

    bool set(unsigned offset, uint32_t value, uint32_t mask = ~0u) {
        write(offset, value);
        return matches(offset, value, mask);
    }

    bool geometry() {
        // MMU-500, 4 KiB registers, S1, 36-bit UBS/IAS/OAS, standard SMR.VALID.
        return matches(0x20, 0x4c017ea2) && matches(0x24, 0x6000006e) &&
               matches(0x28, 0x5111) && matches(0, 0, 9); // CLIENTPD, EXIDENABLE
    }

    struct Usage {
        bool bank[kBanks];
        bool asid[256];
    };

    bool inspect(uint32_t expected, Usage &used) {
        if (!geometry() || !matches(0x800 + 4 * kSlot, 0x80000000u | kSid) ||
            !matches(kRoute, expected) || !matches(context(kShared), previousSctlr) ||
            !matches(cba2r(kShared), previousCba2r)) return false;
        // A masked alias also owns MP.
        for (unsigned i = 0; i < kGroups; ++i) {
            if (i == kSlot) continue;
            const uint32_t smr = read(0x800 + 4 * i);
            if (!(smr & 0x80000000u)) continue;
            if (!((smr ^ kSid) & 0x7fff & ~(smr >> 16))) return false;
            const uint32_t s2cr = read(0xc00 + 4 * i);
            if (s2cr & kType) continue;
            if ((s2cr & 255) >= kBanks) return false;
            used.bank[s2cr & 255] = true;
        }
        // Reserve both possible TTBR ASIDs and short-descriptor CONTEXTIDR.
        for (unsigned b = 0; b < kBanks; ++b) {
            if (state != Idle && b == bank) continue;
            const unsigned cb = context(b);
            if (!(read(cb) & 1) && !used.bank[b]) continue;
            used.asid[(read(cb + 0x24) >> 16) & 255] = true;
            used.asid[(read(cb + 0x2c) >> 16) & 255] = true;
            used.asid[read(cb + 0x34) & 255] = true;
        }
        return true;
    }

    bool isolated(uint32_t expected) {
        Usage used = {};
        return bank && bank != kShared && bank < kBanks && inspect(expected, used) &&
               !used.bank[bank] && !used.asid[asid];
    }

    bool idle(unsigned b) const {
        const unsigned cb = context(b);
        return !(read(cb) & 1) && !(read(cb + kFsr) & kFaults) && !(read(cb + kStatus) & 1);
    }

    bool selectBank(const Usage &used) {
        for (asid = 255; asid && used.asid[asid]; --asid) {}
        if (!asid) return false;
        // Leave CB0, the shared USB context and the top nine UFS/bypass
        // candidates out of the allocation, even if a stream is temporarily idle.
        for (bank = kBanks - 10; bank; --bank)
            if (bank != kShared && !used.bank[bank] && idle(bank)) return true;
        return false;
    }

    uint32_t route() const { return (oldRoute & ~255u) | bank; }

    bool installCbar() {
        // S1_TRANS_S2_BYPASS, WB-RWA. SC8280XP has no S2TS. Permit the
        // TYPE-only form used by ShengUfs and RAZ/WI BPSHCFG, but reject
        // conflicting memory attributes, a hypervisor context or another TYPE.
        constexpr uint32_t value = 0x1f300;
        write(cbar(bank), value);
        const uint32_t actual = read(cbar(bank));
        const uint32_t attrs = actual & 0xf300;
        const uint32_t mask = (attrs == 0 || attrs == 0xf000) ? 0x30400 : 0x3f700;
        return check(cbar(bank), value, actual, mask);
    }

    bool installTables() {
        // T0SZ=28, TG0=4K, WB-RWA inner shareable walks, EPD1, 36-bit PA.
        constexpr uint32_t tcr2 = (7u << 15) | 1u;
        constexpr uint32_t tcr = (1u << 23) | (3u << 12) | (1u << 10) | (1u << 8) | 28u;
        const uint32_t values[kFields] = {
            tcr2, tcr, uint32_t(root), uint32_t(root >> 32) | (asid << 16), 0, 0, 0xff, 0
        };
        for (unsigned i = 0; i < kFields; ++i)
            if (!set(context(bank) + offsets[i], values[i], masks[i])) return false;
        return true;
    }

    bool invalidate() {
        const unsigned cb = context(bank);
        write(cb + kTlbiAsid, asid);
        write(cb + kSync, 0);
        for (unsigned i = 0; i < 1000; ++i) {
            if (!(read(cb + kStatus) & 1)) return true;
            IODelay(10);
        }
        return matches(cb + kStatus, 0, 1);
    }

    int rollback(int reason) { return restoreLocked() ? reason : -10; }

    bool restoreLocked() {
        if (state == Idle) return true;
        const unsigned cb = context(bank);
        const uint32_t current = read(kRoute);
        if ((current != route() && current != oldRoute) || !isolated(current)) return false;
        if (state == Attached && (!matches(cb, kControl, kControlMask) ||
            !matches(cb + 0x20, uint32_t(root)) ||
            !matches(cb + 0x24, uint32_t(root >> 32) | (asid << 16)))) return false;
        // Detach first. Never disable or reclaim a bank still visible to a stream.
        if (current != oldRoute && !set(kRoute, oldRoute)) return false;
        if (state == Attached) state = Enabled;
        if (!isolated(oldRoute) || !set(cb, 0, 1)) return false;
        if (state == Enabled && !invalidate()) return false;
        if (!matches(cb + kStatus, 0, 1)) return false;
        state = Configuring;
        const uint32_t fsr = read(cb + kFsr) & kFaults;
        if (fsr) write(cb + kFsr, fsr);
        if (!matches(cb + kFsr, 0, kFaults) || !set(cba2r(bank), savedCba2r, 1) ||
            !set(cbar(bank), savedCbar, 0x00ffffff))
            return false;
        for (unsigned i = 0; i < kFields; ++i)
            if (!set(cb + offsets[i], saved[i], masks[i])) return false;
        if (!set(cb, savedControl, kControlMask)) return false;
        state = Idle;
        return true;
    }

    // Q8B DT low DRAM starts at 2 GiB. The 6 GiB and 12256 MiB DarwinBoot
    // windows end below 16 GiB (../../docs/desktop-graphics-session.md). XNU's pmap_valid_page()
    // also covers adopted low pages and rejects EFI holes and refused pages.
    static constexpr uint64_t kFirst = 0x80000000ULL, kLimit = 0x400000000ULL;
    static constexpr unsigned kPage = 4096, kCpuPage = 16384, kBlock = 1u << 21, kGiB = 1u << 30;
    // nG, AF, SH=IS, AP=RW at both privilege levels, AttrIndx 0 (MAIR 0xff).
    static constexpr uint64_t kLeaf = (1u << 11) | (1u << 10) | (3u << 8) | (1u << 6) | 1u;

    static bool ram(uint64_t pa) {
        return pa >= kFirst && pa < gPhysBase + gPhysSize && pmap_valid_page(ppnum_t(pa / kCpuPage));
    }

    static unsigned population(uint64_t base) {
        unsigned count = 0;
        for (unsigned i = 0; i < kBlock; i += kCpuPage) count += ram(base + i);
        return count;
    }

    bool buildTables() {
        if (PAGE_SIZE != kCpuPage || gPhysBase < kFirst || gPhysBase >= kLimit ||
            !gPhysSize || gPhysSize > kLimit - gPhysBase) return false;
        const uint64_t end = gPhysBase + gPhysSize;
        const unsigned last = unsigned((end + kGiB - 1) / kGiB);
        constexpr unsigned full = kBlock / kCpuPage;
        unsigned pages = 1 + last - unsigned(kFirst / kGiB);
        for (uint64_t pa = kFirst; pa < end; pa += kBlock) {
            const unsigned count = population(pa);
            if (count && count < full) ++pages;
        }
        const unsigned bytes = (pages * kPage + kCpuPage - 1) & ~(kCpuPage - 1);
        // Wired by IOBufferMemoryDescriptor. Each 4 KiB page may live in a
        // different physical segment. Never put an IOVM address into a PTE.
        auto *buffer = IOBufferMemoryDescriptor::withOptions(
            IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone), bytes, kCpuPage);
        if (!buffer) return false;
        auto *data = static_cast<uint64_t *>(buffer->getBytesNoCopy());
        if (!data) { buffer->release(); return false; }
        bzero(data, bytes);
        unsigned next = 0;
        auto table = [&](uint64_t &entry) -> uint64_t * {
            if (next >= pages) return nullptr;
            const unsigned offset = next++ * kPage;
            IOByteCount length = 0;
            const uint64_t pa = buffer->getPhysicalSegment(offset, &length, kIOMemoryMapperNone);
            if (length < kPage || (pa & (kPage - 1)) || !ram(pa)) return nullptr;
            entry = pa | 3;
            return data + offset / sizeof(uint64_t);
        };
        uint64_t rootEntry = 0;
        uint64_t *l1 = table(rootEntry);
        if (!l1) { buffer->release(); return false; }
        for (unsigned g = kFirst / kGiB; g < last; ++g) {
            uint64_t *l2 = table(l1[g]);
            if (!l2) { buffer->release(); return false; }
            const uint64_t base = uint64_t(g) * kGiB;
            unsigned blocks = 0;
            for (unsigned i = 0; i < 512; ++i) {
                const uint64_t pa = base + i * kBlock;
                const unsigned count = population(pa);
                if (!count) continue;
                if (count == full) {
                    l2[i] = pa | kLeaf;
                    ++blocks;
                    continue;
                }
                uint64_t *l3 = table(l2[i]);
                if (!l3) { buffer->release(); return false; }
                for (unsigned j = 0; j < 512; ++j) {
                    const uint64_t page = pa + j * kPage;
                    if (ram(page)) l3[j] = page | kLeaf | 2;
                }
            }
            if (blocks == 512) l1[g] = base | kLeaf;
        }
        clean(data, bytes);
        tables = buffer;
        root = rootEntry & ~3ULL;
        return true;
    }
};
