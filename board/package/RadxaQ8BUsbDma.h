// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026, UniXNU contributors. See ../UNIXNU-LICENSE.
// Stage 1 programming follows UniXNU/QcomDwc3 (7a21e1b4), QcomDwc3.cpp
// smmuIdentity(), and ../drivers/ShengUfs/SmmuTakeover.h. ARM IHI 0062D.c.
// Stream matching: IHI 0062D.c §§2.3.4, 2.3.7 and Linux v6.18
// drivers/iommu/arm/arm-smmu/arm-smmu.c (arm_smmu_find_sme, arm_smmu_write_sme)
// and arm-smmu-qcom.c (qcom_smmu_cfg_probe, qcom_smmu_write_s2cr).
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

// One instance per halted, drained xHCI. Serialize setup with other Apps SMMU
// users. restore() is for early rollback while powered. On shutdown keep the
// route, bank, MMIO mapping and wired tables until platform reset.
struct RadxaQ8BUsbDma {
    static constexpr unsigned kNoBank = 0xff; // No firmware route for this SID.
    unsigned slot = 0, bank = 0, previousBank = 0, previousSctlr = 0, previousCba2r = 0;
    unsigned mismatchOffset = 0, mismatchExpected = 0, mismatchActual = 0, mismatchMask = 0;

    RadxaQ8BUsbDma() = default;
    RadxaQ8BUsbDma(const RadxaQ8BUsbDma &) = delete;
    RadxaQ8BUsbDma &operator=(const RadxaQ8BUsbDma &) = delete;

    // Success keeps the SID claimed. -10 means rollback is incomplete:
    // retain this instance and retry restore() before leaving early setup.
    int prepare(unsigned sid = 0x800) {
        Guard guard;
        if (!guard.held || state != Idle) return -1;
        slot = bank = previousBank = previousSctlr = previousCba2r = 0;
        mismatchOffset = mismatchExpected = mismatchActual = mismatchMask = 0;
        mismatchRecorded = false;
        stream = nullptr;
        for (auto &candidate : streams)
            if (candidate.sid == sid) stream = &candidate;
        if (!stream) return -3;
        if (stream->held.bank) return -1;
        if (!regs) regs = reinterpret_cast<volatile uint32_t *>(ml_io_map(0x15000000, 0x100000));
        if (!regs || !geometry()) return -2;
        Usage used = {};
        if (!findRoute() || !inspect(used)) return -3;
        if (!selectBank(used)) return -5;
        if (!root && !buildTables()) return -4;

        const unsigned cb = context(bank);
        savedControl = read(cb);
        savedCbar = read(cbar(bank));
        savedCba2r = read(cba2r(bank));
        for (unsigned i = 0; i < kFields; ++i) saved[i] = read(cb + offsets[i]);
        // Building the table can sleep. Recheck ownership before the first write.
        point(4);
        if (!isolated() || !idle(bank) || !matches(cb, savedControl)) return -5;
        stream->held = {slot, bank, previousBank, asid};
        state = Configuring;
        if (!set(cb, 0, 1) || !set(cba2r(bank), 1, 1) || !installCbar() || !installTables())
            return rollback(-6);
        point(5);
        if (!invalidate()) return rollback(-7);
        point(6);
        state = Enabled;
        if (!set(cb, kControl, kControlMask) || !matches(cb + kFsr, 0, kFaults)) return rollback(-8);
        point(7);
        if (!isolated() || !matchesRoot()) return rollback(-8);
        if (!attach() || !isolated() || !matches(cb + kFsr, 0, kFaults))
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

    // Linux v6.18 arch/arm64/boot/dts/qcom/sc8280xp.dtsi, usb_{2,0,1}_dwc3.
    // Keep reservations across calls, including a partially detached route.
    // An unrouted firmware bank must remain available for its owner's rollback.
    struct Reservation {
        unsigned slot, bank, previousBank, asid;
    };
    struct Stream {
        unsigned sid;
        Reservation held;
    };
    inline static Stream streams[] = {{0x800, {}}, {0x820, {}}, {0x860, {}}};
    Stream *stream = nullptr;

    // qcom_smmu_cfg_probe and ShengUfs cap the firmware-visible SMR/S2CR
    // pairs at 128. IDR0.NUMSMRG includes unreliable extra groups.
    static constexpr unsigned kBanks = 110, kGroups = 128, kType = 3u << 16;
    static constexpr uint32_t kValid = 1u << 31, kBypass = 1u << 16, kFault = 2u << 16;
    static constexpr unsigned smr(unsigned i) { return 0x800 + 4 * i; }
    static constexpr unsigned s2cr(unsigned i) { return 0xc00 + 4 * i; }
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
    struct Route {
        uint32_t match, target;
    } original = {}, current = {};
    uint32_t asid = 0, savedControl = 0, savedCbar = 0, savedCba2r = 0;
    uint32_t saved[kFields] = {};

#ifdef QCOM_MACOS_USB_DMA_TEST
    static void point(unsigned) {}
    uint32_t read(unsigned offset) const;
    void write(unsigned offset, uint32_t value);
    static void clean(void *, unsigned);
#else
    void point(unsigned value) const {
        if (stream->sid == 0x800) radxa_q8b_usb_point(value);
    }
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

    bool covers(uint32_t match) const {
        const uint32_t mask = (match >> 16) & 0x7fff;
        return !((match ^ stream->sid) & 0x7fff & ~mask);
    }

    static bool reserved(unsigned index) {
        for (const auto &other : streams)
            if (other.held.bank && other.held.slot == index) return true;
        return false;
    }

    bool findRoute() {
        slot = kGroups;
        uint32_t vacantType = kType;
        for (unsigned i = 0; i < kGroups; ++i) {
            const uint32_t match = read(smr(i));
            if (match & kValid) {
                if (!covers(match)) continue;
                // A masked group may also carry non-USB traffic. inspect()
                // checks the rest of the table for duplicates and aliases.
                if (reserved(i) || !check(smr(i), kValid | stream->sid, match, ~0u)) return false;
                slot = i;
                original = {match, read(s2cr(i))};
                break;
            }
            // Prefer a vacant TRANS pair over one requiring firmware-specific
            // BYPASS/FAULT handling. Never allocate a reserved S2CR type.
            if (!vacantType || reserved(i)) continue;
            const uint32_t target = read(s2cr(i));
            if ((target & kType) >= vacantType) continue;
            vacantType = target & kType;
            slot = i;
            original = {match, target};
        }
        if (slot == kGroups) return false;
        current = original;
        previousBank = kNoBank;
        if (original.match & kValid) {
            if (!check(s2cr(slot), 0, original.target, kType)) return false;
            previousBank = original.target & 255;
            if (previousBank >= kBanks) return false;
            previousSctlr = read(context(previousBank));
            previousCba2r = read(cba2r(previousBank));
        }
        return true;
    }

    bool sameRoute() {
        return matches(smr(slot), current.match) && matches(s2cr(slot), current.target);
    }

    bool inspect(Usage &used) {
        if (!geometry() || !sameRoute()) return false;
        if (previousBank != kNoBank) {
            if (!matches(context(previousBank), previousSctlr) ||
                !matches(cba2r(previousBank), previousCba2r)) return false;
            used.bank[previousBank] = true;
        }
        for (const auto &other : streams) {
            const Reservation &held = other.held;
            if (&other == stream || !held.bank) continue;
            if (previousBank == held.bank) return false;
            used.bank[held.bank] = true;
            if (held.previousBank != kNoBank) used.bank[held.previousBank] = true;
            used.asid[held.asid] = true;
        }
        for (unsigned i = 0; i < kGroups; ++i) {
            if (i == slot) continue;
            const uint32_t match = read(smr(i));
            if (!(match & kValid)) continue;
            if (covers(match)) return false;
            const uint32_t target = read(s2cr(i));
            if ((target & kType) == kType) return false;
            if (target & kType) continue;
            if ((target & 255) >= kBanks) return false;
            used.bank[target & 255] = true;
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

    bool isolated() {
        Usage used = {};
        return bank && bank < kBanks && inspect(used) &&
               !used.bank[bank] && !used.asid[asid];
    }

    bool idle(unsigned b) const {
        const unsigned cb = context(b);
        return !(read(cb) & 1) && !(read(cb + kFsr) & kFaults) && !(read(cb + kStatus) & 1);
    }

    bool selectBank(const Usage &used) {
        for (asid = 255; asid && used.asid[asid]; --asid) {}
        if (!asid) return false;
        // Leave CB0 and the top nine UFS/bypass candidates out of the pool.
        for (bank = kBanks - 10; bank; --bank)
            if (!used.bank[bank] && idle(bank)) return true;
        return false;
    }

    // Advance the image only on confirmed stores. A dropped write can be
    // retried, but a third image is never ours to overwrite.
    bool changeMatch(uint32_t value) {
        if (!sameRoute() || !set(smr(slot), value)) return false;
        current.match = value;
        return true;
    }

    bool changeTarget(uint32_t value) {
        if (!sameRoute()) return false;
        const unsigned offset = s2cr(slot);
        write(offset, value);
        uint32_t actual = read(offset);
        // Some Qualcomm firmware ignores FAULT stores and substitutes FAULT
        // for BYPASS. Only restore this way on our verified, invalid SMR.
        if ((value & kType) == kFault && actual == current.target && !(current.match & kValid)) {
            if (!sameRoute()) return false;
            const uint32_t request = (value & ~kType) | kBypass;
            write(offset, request);
            actual = read(offset);
            if (actual == request) current.target = request;
        }
        if (!check(offset, value, actual, ~0u)) return false;
        current.target = value;
        return true;
    }

    bool attach() {
        // An existing exact translation retains all attributes except CBNDX.
        if (original.match & kValid) return changeTarget((original.target & ~255u) | bank);
        // Inactive pairs can contain stale attributes. Install TRANS with
        // default attributes, check the unmasked ID, then publish VALID last.
        return changeTarget(bank) && changeMatch(stream->sid) && isolated() &&
               changeMatch(kValid | stream->sid);
    }

    bool detach() {
        if (current.match != original.match && !changeMatch(original.match)) return false;
        if (current.target != original.target && !changeTarget(original.target)) return false;
        return sameRoute();
    }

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

    bool matchesRoot() {
        return matches(context(bank) + 0x20, uint32_t(root)) &&
               matches(context(bank) + 0x24, uint32_t(root >> 32) | (asid << 16));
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
        if (!isolated()) return false;
        if (state == Attached && !matches(cb, kControl, kControlMask)) return false;
        if (state == Configuring) {
            if (!matches(cb, 0, 1)) return false;
        } else if (!matchesRoot()) return false;
        // Detach first. Never disable or reclaim a bank still visible to a stream.
        if (!detach()) return false;
        if (state == Attached) state = Enabled;
        if (!isolated() || !set(cb, 0, 1)) return false;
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
        stream->held = {};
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
