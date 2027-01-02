// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

// Q8B Apps MMU-500, 1 MiB mapping. Serialize pick -> prepare/program
// -> route with the other Apps SMMU owners. Keep the client quiescent until
// all routes are live and throughout rollback. Only the caller programs
// and disables the bank. Keep the tables pinned until detach and disable
// both succeed. All MMIO requires the controller to still be powered.
struct RadxaQ8BVideoDomain {
    uint32_t bank = 0, asid = 0, id2 = 0;
    unsigned freeSlots = 0, idleBanks = 0, blankBanks = 0, reservedTypes = 0;

    RadxaQ8BVideoDomain() = default;
    RadxaQ8BVideoDomain(const RadxaQ8BVideoDomain &) = delete;
    RadxaQ8BVideoDomain &operator=(const RadxaQ8BVideoDomain &) = delete;

    enum class Streams { Iris, Audio };

    int pick(volatile uint8_t *smmu, Streams streams = Streams::Iris) {
        if (regs) return -EBUSY;
        if (!smmu || (reinterpret_cast<uintptr_t>(smmu) & 7)) return -EINVAL;
        regs = smmu;
        count = streams == Streams::Audio ? 1 : 2;
        freeSlots = idleBanks = blankBanks = reservedTypes = 0;
        Usage used = {};
        int rc = inspect(used, true);
        if (!rc) {
            // CB0..6 belong to firmware, CB100 is USB's first choice,
            // CB101..109 are the UFS/bypass candidates.
            // Like RadxaQ8BUsbDma, ownership follows routing, SCTLR.M, FSR and
            // TLB status. An unused bank can retain reset data in its TTBRs.
            // Prefer a blank one. ProgramDisabledContext replaces both roots
            // and synchronizes the TLB before the first stream is attached.
            for (unsigned b = 7; b < 100; ++b) {
                if (used.busy[b] || !idle(b)) continue;
                ++idleBanks;
                const unsigned cb = context(b);
                const bool blank = !(read(cb + 0x20) | read(cb + 0x24) | read(cb + 0x28) | read(cb + 0x2c));
                if (!bank || (blank && !blankBanks)) bank = b;
                if (blank) ++blankBanks;
            }
            // DPU starts at 1 and USB at 255. Use a shared 8-bit namespace.
            for (unsigned a = 2; a < 255; ++a) {
                if (!used.asid[a]) {
                    asid = a;
                    break;
                }
            }
            if (!bank || !asid) rc = -ENOSPC;
        }
        if (rc) {
            regs = nullptr;
            bank = asid = id2 = 0;
        } else {
            id2 = kId2;
        }
        return rc;
    }

    int route(volatile uint8_t *smmu) {
        if (!regs || smmu != regs || touched || !validSelection()) return -EINVAL;
        // Allocation may sleep. Recheck the saved pairs, all aliases and
        // the enabled TTBR0 before making any stream visible.
        root = readRoot();
        if (!exclusive(false)) return -EBUSY;
        for (unsigned i = 0; i < count; ++i) {
            const Slot &s = slots[i];
            if (!original(s)) return rollback();
            ++touched;
            if (!set(s.route(), bank) || !set(s.match(), pattern(i))) return rollback();
        }
        for (unsigned i = 0; i < count; ++i) {
            const Slot &s = slots[i];
            if (read(s.route()) != bank || read(s.match()) != pattern(i) ||
                !set(s.match(), kValid | pattern(i))) return rollback();
        }
        return exclusive(true) ? 0 : rollback();
    }

    // Retryable on a blocked store. Check detached() before disabling the bank.
    void unroute(volatile uint8_t *smmu) {
        if (!regs || smmu != regs || !geometry()) return;
        for (unsigned n = touched; n; --n) {
            const unsigned i = n - 1;
            const Slot &s = slots[i];
            if (original(s) || read(s.route()) != bank) continue;
            const uint32_t value = read(s.match());
            // A third image belongs to another owner. Invalidate our SMR
            // and verify it before restoring the original (inactive) S2CR.
            if (value != s.smr && value != pattern(i) && value != (kValid | pattern(i))) continue;
            if (value != s.smr && !set(s.match(), s.smr)) continue;
            if (read(s.route()) == bank) set(s.route(), s.s2cr);
        }
        for (unsigned i = 0; i < touched; ++i)
            if (!original(slots[i])) return;
        touched = 0;
        regs = nullptr;
        bank = asid = id2 = 0;
    }

    bool detached() const { return !regs; }

private:
    // IDR0.NUMSMRG reports 162. Only the first 128 pairs are reliable
    // under QHEE, as in RadxaQ8BUsbDma, RadxaQ8BDpuSmmu and qcom_smmu_cfg_probe.
    static constexpr unsigned kBanks = 110, kGroups = 128;
    static constexpr uint32_t kId2 = 0x5111, kValid = 1u << 31, kFaults = 0xc00001fe;
    static constexpr unsigned context(unsigned b) { return (128 + b) * 4096; }
    unsigned count = 0;
    uint32_t pattern(unsigned i) const {
        // SC8280XP q6apm-dais has a single exact stream, without Iris' mask.
        if (count == 1) return 0xc01u;
        return (0x400u << 16) | (i ? 0x2a07u : 0x2a00u);
    }
    static constexpr bool overlaps(uint32_t smr, uint32_t match) {
        return !((smr ^ match) & 0x7fffu & ~((smr | match) >> 16));
    }
    struct Slot {
        unsigned index;
        uint32_t smr, s2cr;
        unsigned match() const { return 0x800 + index * 4; }
        unsigned route() const { return 0xc00 + index * 4; }
    } slots[2] = {};
    struct Usage {
        bool busy[kBanks];
        bool asid[256];
    };
    volatile uint8_t *regs = nullptr;
    unsigned touched = 0;
    uint64_t root = 0;

#ifdef RADXA_Q8B_VIDEO_DOMAIN_TEST
    uint32_t read(unsigned at) const;
    void write(unsigned at, uint32_t value);
#else
    uint32_t read(unsigned at) const {
        return *reinterpret_cast<volatile uint32_t *>(regs + at);
    }
    void write(unsigned at, uint32_t value) {
        *reinterpret_cast<volatile uint32_t *>(regs + at) = value;
#if defined(__aarch64__)
        __asm__ volatile("dsb sy" ::: "memory");
#else
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
    }
#endif
    bool set(unsigned at, uint32_t value) {
        write(at, value);
        return read(at) == value;
    }
    bool original(const Slot &s) const {
        return read(s.match()) == s.smr && read(s.route()) == s.s2cr;
    }
    bool geometry() const {
        return read(0x20) == 0x4c017ea2 && read(0x24) == 0x6000006e &&
               read(0x28) == kId2 && (read(0) & 0x409) == 0x400;
    }
    bool healthy(unsigned b) const {
        return !(read(context(b) + 0x58) & kFaults) && !(read(context(b) + 0x7f4) & 1);
    }
    bool idle(unsigned b) const {
        const unsigned cb = context(b);
        return !(read(cb) & 1) && healthy(b);
    }
    bool validSelection() const {
        return bank >= 7 && bank < 100 && asid >= 2 && asid < 255 && id2 == kId2;
    }
    int inspect(Usage &used, bool selecting) {
        if (!geometry()) return -ENOTSUP;
        if (read(0x48)) return -EIO;
        unsigned found = 0;
        for (unsigned i = 0; i < kGroups; ++i) {
            const uint32_t smr = read(0x800 + 4 * i);
            const uint32_t s2cr = read(0xc00 + 4 * i);
            const unsigned type = (s2cr >> 16) & 3;
            if (!(smr & kValid)) {
                if (selecting && i >= 9) {
                    if (type == 3) ++reservedTypes;
                    else {
                        ++freeSlots;
                        if (found < count) slots[found++] = {i, smr, s2cr};
                    }
                }
                continue;
            }
            if (!selecting && touched && (i == slots[0].index || (count == 2 && i == slots[1].index))) continue;
            for (unsigned stream = 0; stream < count; ++stream)
                if (overlaps(smr, pattern(stream))) return -EBUSY;
            if (type == 3 || (!type && (s2cr & 255) >= kBanks)) return -EIO;
            if (!type) used.busy[s2cr & 255] = true;
        }
        if (selecting && found != count) return -ENOSPC;
        for (unsigned b = 0; b < kBanks; ++b) {
            if (!selecting && b == bank) continue;
            const unsigned cb = context(b);
            const uint32_t control = read(cb);
            if (control == UINT32_MAX) return -EIO;
            if (!used.busy[b] && !(control & 1)) continue;
            used.busy[b] = true;
            used.asid[(read(cb + 0x24) >> 16) & 255] = true;
            used.asid[(read(cb + 0x2c) >> 16) & 255] = true;
            used.asid[read(cb + 0x34) & 255] = true;
        }
        return 0;
    }
    uint64_t readRoot() const {
        const unsigned cb = context(bank);
        return read(cb + 0x20) | (uint64_t(read(cb + 0x24)) << 32);
    }
    bool programmed() const {
        const unsigned cb = context(bank);
        const uint32_t cbar = read(0x1000 + bank * 4) & 0x3f700;
        return (cbar == 0x1f300 || cbar == 0x1f000 || cbar == 0x10000) &&
               read(0x1800 + bank * 4) == 1 && (read(cb) & 0x1f1) == 0x161 &&
               (read(cb + 0x10) & 0x38017) == 0x38011 &&
               (read(cb + 0x30) & 0xc0ffbf) == 0x802020 &&
               read(cb + 0x38) == 0xff44 && readRoot() == root && root >> 48 == asid &&
               (root & 0x0000fff000000fffULL) == 0 && (root & 0xffffff000ULL) && healthy(bank);
    }
    bool exclusive(bool attached) {
        Usage used = {};
        if (inspect(used, false) || used.busy[bank] || used.asid[asid] || !programmed()) return false;
        for (unsigned i = 0; i < count; ++i) {
            const Slot &s = slots[i];
            if (attached) {
                if (read(s.match()) != (kValid | pattern(i)) || read(s.route()) != bank) return false;
            } else if (!original(s)) return false;
        }
        return true;
    }
    int rollback() {
        unroute(regs);
        return detached() ? -EIO : -EBUSY;
    }
};
