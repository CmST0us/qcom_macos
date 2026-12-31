// Adapted from Ken-u/UniXNU-orangepi5, package/Rk3588Nvme/NvmeHost.h
// https://github.com/Ken-u/UniXNU-orangepi5/blob/729ba25f4d67225ff3853ba1e435b95af97e59e3/package/Rk3588Nvme/NvmeHost.h
// Q8B uses native LBA geometry, one active NSID, FUA and a single-use DMA window.
// Design reference for polled XNU I/O: geerlingguy/macos-on-ampere,
// eea0f1bf661bbf698394d8e1a6164842506cd547, malum/malum-kext/nvme_bcm2712.cpp.
/*
Copyright (c) 2026, Ken-u. All rights reserved.

SPDX-License-Identifier: BSD-2-Clause-Patent

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions are met:

1. Redistributions of source code must retain the above copyright notice,
   this list of conditions and the following disclaimer.

2. Redistributions in binary form must reproduce the above copyright notice,
   this list of conditions and the following disclaimer in the documentation
   and/or other materials provided with the distribution.

Subject to the terms and conditions of this license, each copyright holder
and contributor hereby grants to those receiving rights under this license
a perpetual, worldwide, non-exclusive, no-charge, royalty-free, irrevocable
(except for failure to satisfy the conditions of this license) patent
license to make, have made, use, offer to sell, sell, import, and otherwise
transfer this software, where such license applies only to those patent
claims, already acquired or hereafter acquired, licensable by such copyright
holder or contributor that are necessarily infringed by:

(a) their Contribution(s) (the licensed copyrights of copyright holders and
    non-copyrightable additions of contributors, in source or binary form)
    alone; or

(b) combination of their Contribution(s) with the work of authorship to
    which such Contribution(s) was added by such copyright holder or
    contributor, if, at the time the Contribution is added, such addition
    causes such combination to be necessarily infringed. The patent license
    shall not apply to any other combinations which include the
    Contribution.

Except as expressly stated above, no rights or licenses from any copyright
holder or contributor is granted under this license, whether expressly, by
implication, estoppel or otherwise.

DISCLAIMER

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDERS OR CONTRIBUTORS BE
LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.
*/
#pragma once

#include <stdint.h>

namespace q8b_nvme {
constexpr uint32_t kCap = 0x00;    // 64 bit
constexpr uint32_t kVs = 0x08;
constexpr uint32_t kIntms = 0x0c;
constexpr uint32_t kCc = 0x14;
constexpr uint32_t kCsts = 0x1c;
constexpr uint32_t kAqa = 0x24;
constexpr uint32_t kAsq = 0x28;    // 64 bit
constexpr uint32_t kAcq = 0x30;    // 64 bit
constexpr uint32_t kDoorbells = 0x1000;

constexpr uint32_t kCcEnable = 1u << 0;
constexpr uint32_t kCstsReady = 1u << 0;
constexpr uint32_t kCstsFatal = 1u << 1;

// Admin opcodes
constexpr uint8_t kAdminCreateSq = 0x01;
constexpr uint8_t kAdminCreateCq = 0x05;
constexpr uint8_t kAdminIdentify = 0x06;
constexpr uint8_t kAdminSetFeatures = 0x09;
// NVM opcodes
constexpr uint8_t kNvmFlush = 0x00;
constexpr uint8_t kNvmWrite = 0x01;
constexpr uint8_t kNvmRead = 0x02;
enum class IoPurpose { Required, PreviousLog };
// Completion status after removing phase, flags and retry delay (SCT:SC).
constexpr uint32_t kUnrecoveredRead = 0x281;
constexpr uint32_t kUnwrittenBlock = 0x287;
constexpr uint64_t kPreviousLogBudgetUs = 2000000;

// Every queue, PRP list and data buffer starts on a CPU page. The controller
// can select 4, 8 or 16 KiB pages independently of the CPU and namespace.
constexpr uint32_t kCpuPage = 16384;
constexpr uint32_t kUnit = 4096;
constexpr uint32_t kDmaBytes = 512 * 1024;
constexpr uint32_t kAdminSq = 0;
constexpr uint32_t kAdminCq = kCpuPage;
constexpr uint32_t kIoSq = 2 * kCpuPage;
constexpr uint32_t kIoCq = 3 * kCpuPage;
constexpr uint32_t kPrps = 4 * kCpuPage;
constexpr uint32_t kData = 5 * kCpuPage;
constexpr uint32_t kMaxUnits = (kDmaBytes - kData) / kUnit;
static_assert((kMaxUnits - 1) * sizeof(uint64_t) <= kUnit, "one PRP list page");
static_assert(kMaxUnits * (kUnit / 512) <= 65536, "NLB fits CDW12");

struct Geometry {
    uint32_t sectorBytes;
    uint64_t sectorCount;
    uint32_t nsid;
};

// The caller serializes whole requests, including the bounce copies and flush.
// Platform publishes CPU-owned lines and invalidates device-owned lines.
template <class Platform>
class Controller {
    struct Command {
        uint8_t opcode, flags;
        uint16_t cid;
        uint32_t nsid;
        uint64_t reserved[2];
        uint64_t prp1, prp2;
        uint32_t cdw10, cdw11, cdw12, cdw13, cdw14, cdw15;
    };
    static_assert(sizeof(Command) == 64, "NVMe submission entry");

    struct Queue {
        uint32_t tail = 0;
        uint32_t head = 0;
        uint32_t phase = 1;
        uint16_t nextId = 1;
    };

    Platform *io = nullptr;
    uint8_t *dma = nullptr;
    uint64_t pa = 0;
    Queue queues[2]{};
    Geometry disk{};
    uint32_t depth = 0;
    uint32_t stride = 0;
    uint32_t pageBytes = 0;
    uint32_t maxUnits = kMaxUnits;
    uint64_t previousLogDeadline = 0;
    bool online = false;

    static uint32_t get32(const uint8_t *at) {
        uint32_t value;
        __builtin_memcpy(&value, at, sizeof(value));
        return value;
    }

    static uint64_t get64(const uint8_t *at) {
        uint64_t value;
        __builtin_memcpy(&value, at, sizeof(value));
        return value;
    }

    void write64(uint32_t reg, uint64_t value) {
        io->write32(reg, uint32_t(value));
        io->write32(reg + 4, uint32_t(value >> 32));
    }

    bool waitReady(bool enabled, uint32_t timeoutUs) {
        const uint64_t start = io->nowUs();
        uint32_t status;
        for (uint32_t elapsed = 0; ; elapsed += 100) {
            status = io->read32(kCsts);
            if (status == UINT32_MAX || (enabled && (status & kCstsFatal))) break;
            if (bool(status & kCstsReady) == enabled) return true;
            if (elapsed >= timeoutUs || io->nowUs() - start >= timeoutUs) break;
            io->delayUs(100);
        }
        io->log("[q8b-nvme] ready=%u failed csts=%#x timeout_us=%u\n", unsigned(enabled), status, timeoutUs);
        return false;
    }

    bool commandFailed(const char *error, unsigned qid, const Command &cmd, uint32_t csts,
                       uint32_t result = 0, uint32_t source = 0) {
        // A late completion may still DMA into this window. Never issue a
        // retry, reset the queues, rebind the namespace or reuse the pages.
        online = false;
        io->log("[q8b-nvme] %s q=%u cid=%u op=%#x nsid=%u cdw10=%#x cdw11=%#x cdw12=%#x"
                " sq=%#x cqe=%#x csts=%#x\n", error, qid, unsigned(cmd.cid), unsigned(cmd.opcode), cmd.nsid,
                cmd.cdw10, cmd.cdw11, cmd.cdw12, source, result, csts);
        return false;
    }

    bool submit(unsigned qid, Command &cmd, IoPurpose purpose = IoPurpose::Required) {
        Queue &q = queues[qid];
        cmd.cid = q.nextId++;
        uint32_t csts = io->read32(kCsts);
        if ((csts & (kCstsReady | kCstsFatal)) != kCstsReady)
            return commandFailed("controller", qid, cmd, csts);

        const uint32_t sqDoorbell = kDoorbells + 2 * qid * stride;
        uint8_t *entry = dma + (qid ? kIoSq : kAdminSq) + q.tail * sizeof(Command);
        __builtin_memcpy(entry, &cmd, sizeof(cmd));
        io->publish(entry, sizeof(cmd));
        q.tail = (q.tail + 1) % depth;
        io->write32(sqDoorbell, q.tail);

        const uint32_t cqOffset = (qid ? kIoCq : kAdminCq) + q.head * 16;
        const auto *cq = reinterpret_cast<const volatile uint32_t *>(dma + cqOffset);
        const uint32_t timeoutUs = qid ? 10000000 : 5000000;
        const uint64_t start = io->nowUs();
        uint32_t result;
        for (uint32_t polls = 0; ; ++polls) {
            // Four CQEs share one cache line. Acquire the phase before SQHD/SQID.
            io->acquire(dma + (cqOffset & ~63u), 64);
            result = __atomic_load_n(cq + 3, __ATOMIC_ACQUIRE);
            if (((result >> 16) & 1) == q.phase) break;
            if (polls >= timeoutUs || io->nowUs() - start >= timeoutUs)
                return commandFailed("timeout", qid, cmd, io->read32(kCsts), result);
            if ((polls & 255) == 255) {
                csts = io->read32(kCsts);
                if ((csts & (kCstsReady | kCstsFatal)) != kCstsReady)
                    return commandFailed("controller", qid, cmd, csts, result);
            }
            io->delayUs(1);
        }

        const uint32_t source = cq[2];
        if ((result & 0xffff) != cmd.cid || (source >> 16) != qid || (source & 0xffff) != q.tail)
            return commandFailed("unexpected completion", qid, cmd, io->read32(kCsts), result, source);
        q.head = (q.head + 1) % depth;
        if (!q.head) q.phase ^= 1;
        io->write32(sqDoorbell + stride, q.head);
        if (result >> 17) {
            csts = io->read32(kCsts);
            const uint32_t status = (result >> 17) & 0x7ff;
            // The matching completion was consumed. A local media error in
            // the optional log discards that copy without retiring the disk.
            if (purpose == IoPurpose::PreviousLog && qid == 1 && cmd.opcode == kNvmRead &&
                (status == kUnrecoveredRead || status == kUnwrittenBlock) &&
                (csts & (kCstsReady | kCstsFatal)) == kCstsReady) {
                io->log("[q8b-nvme] previous log unavailable cid=%u status=%#x\n", unsigned(cmd.cid), status);
                return false;
            }
            return commandFailed("command status", qid, cmd, csts, result, source);
        }
        return true;
    }

    bool identify(uint32_t cns, uint32_t nsid) {
        Command cmd{};
        cmd.opcode = kAdminIdentify;
        cmd.prp1 = pa + kData;
        cmd.cdw10 = cns;
        cmd.nsid = nsid;
        __builtin_memset(dma + kData, 0, kUnit);
        io->publish(dma + kData, kUnit);
        if (!submit(0, cmd)) return false;
        io->acquire(dma + kData, kUnit);
        return true;
    }

    bool discover() {
        const uint8_t *page = dma + kData;
        if (!identify(1, 0)) return false;
        const uint32_t nn = get32(page + 516);
        const uint32_t mdts = page[77];
        // MDTS is a power of two in CAP.MPSMIN pages. Zero means unlimited.
        if (mdts && mdts < 16) {
            const uint32_t limit = (pageBytes / kUnit) << mdts;
            if (limit < maxUnits) maxUnits = limit;
        }

        // NN alone cannot prove that a single namespace is active. CNS 02
        // returns up to 1024 ascending IDs greater than zero, then zeros.
        if (!identify(2, 0)) return false;
        const uint32_t nsid = get32(page);
        if (!nsid || nsid == UINT32_MAX || nsid > nn) {
            io->log("[q8b-nvme] invalid active namespace nsid=%u nn=%u\n", nsid, nn);
            return false;
        }
        for (uint32_t offset = 4; offset < kUnit; offset += 4) {
            if (get32(page + offset)) {
                io->log("[q8b-nvme] multiple active namespaces %u %u\n", nsid, get32(page + offset));
                return false;
            }
        }

        if (!identify(0, nsid)) return false;
        const uint64_t size = get64(page);
        const uint64_t capacity = get64(page + 8);
        const uint32_t format = (page[26] & 15u) | ((page[26] & 0x60u) >> 1);
        const uint8_t *lbaf = page + 128 + 4 * format;
        const uint32_t metadata = lbaf[0] | (uint32_t(lbaf[1]) << 8);
        const uint32_t shift = lbaf[2];
        if (format > page[25] || metadata || (page[29] & 7) || (shift != 9 && shift != 12) ||
            !capacity || capacity > size || size > (UINT64_MAX >> shift) || size < (kUnit >> shift)) {
            io->log("[q8b-nvme] invalid namespace nsid=%u nsze=%llu ncap=%llu format=%u"
                    " lbads=%u metadata=%u dps=%u\n", nsid, static_cast<unsigned long long>(size),
                    static_cast<unsigned long long>(capacity), format, shift, metadata, unsigned(page[29]));
            return false;
        }
        disk = {1u << shift, size, nsid};
        return true;
    }

    bool createQueues() {
        Command features{};
        features.opcode = kAdminSetFeatures;
        features.cdw10 = 7; // Number of Queues, both requested counts zero-based.
        if (!submit(0, features)) return false;
        Command cq{};
        cq.opcode = kAdminCreateCq;
        cq.prp1 = pa + kIoCq;
        cq.cdw10 = ((depth - 1) << 16) | 1;
        cq.cdw11 = 1; // physically contiguous, interrupts disabled
        if (!submit(0, cq)) return false;
        Command sq{};
        sq.opcode = kAdminCreateSq;
        sq.prp1 = pa + kIoSq;
        sq.cdw10 = cq.cdw10;
        sq.cdw11 = (1u << 16) | 1; // CQ 1, physically contiguous
        return submit(0, sq);
    }

    void setPrps(Command &cmd, uint32_t bytes) {
        const uint32_t pages = (bytes + pageBytes - 1) / pageBytes;
        cmd.prp1 = pa + kData;
        if (pages == 2) {
            cmd.prp2 = cmd.prp1 + pageBytes;
        } else if (pages > 2) {
            auto *list = reinterpret_cast<uint64_t *>(dma + kPrps);
            for (uint32_t i = 1; i < pages; ++i) list[i - 1] = cmd.prp1 + i * pageBytes;
            io->publish(list, (pages - 1) * sizeof(uint64_t));
            cmd.prp2 = pa + kPrps;
        }
    }

public:
    bool start(Platform &platform, uint8_t *memory, uint64_t address) {
        if (io) return online;
        io = &platform;
        if (!memory || !address || ((reinterpret_cast<uintptr_t>(memory) | address) & (kCpuPage - 1)) ||
            address > UINT64_MAX - (kDmaBytes - 1)) {
            io->log("[q8b-nvme] invalid DMA window\n");
            return false;
        }
        dma = memory;
        pa = address;
        const uint32_t low = io->read32(kCap);
        const uint32_t high = io->read32(kCap + 4);
        const uint32_t version = io->read32(kVs);
        const uint32_t mps = (high >> 16) & 15;
        const uint32_t entries = (low & 0xffff) + 1;
        stride = 4u << (high & 15);
        depth = entries < 16 ? entries : 16;
        // Keep all four doorbells in the first two BAR pages.
        if (!version || version == UINT32_MAX || low == UINT32_MAX || !(high & (1u << 5)) ||
            depth < 2 || mps > 2 || mps > ((high >> 20) & 15) || 3 * stride + 4 > kUnit) {
            io->log("[q8b-nvme] unsupported vs=%#x cap=%08x%08x\n", version, high, low);
            return false;
        }
        pageBytes = kUnit << mps;
        const uint32_t units = low >> 24;
        const uint32_t timeoutUs = (units ? units : 1) * 500000u;
        // Discard firmware queue pointers only after controller disable.
        io->write32(kCc, 0);
        if (!waitReady(false, timeoutUs)) return false;
        io->write32(kIntms, UINT32_MAX);
        __builtin_memset(dma, 0, kDmaBytes);
        io->publish(dma, kDmaBytes);
        io->write32(kAqa, ((depth - 1) << 16) | (depth - 1));
        write64(kAsq, pa + kAdminSq);
        write64(kAcq, pa + kAdminCq);
        io->write32(kCc, kCcEnable | (mps << 7) | (6u << 16) | (4u << 20));
        if (!waitReady(true, timeoutUs) || !discover() || !createQueues()) return false;
        online = true;
        io->log("[q8b-nvme] ready nsid=%u sector=%u sectors=%llu page=%u depth=%u max4k=%u\n",
                disk.nsid, disk.sectorBytes, static_cast<unsigned long long>(disk.sectorCount),
                pageBytes, depth, maxUnits);
        return true;
    }

    bool ready() const { return online; }
    const Geometry &geometry() const { return disk; }
    uint32_t commandBlocks() const { return maxUnits; }

    bool transfer4k(uint64_t first4k, uint32_t count4k, void *dst, const void *src,
                    IoPurpose purpose = IoPurpose::Required) {
        if (!online) return false;
        const uint32_t ratio = kUnit / disk.sectorBytes;
        if (first4k > UINT64_MAX / ratio) {
            io->log("[q8b-nvme] overflowing first4k=%llu\n", static_cast<unsigned long long>(first4k));
            return false;
        }
        return transfer(first4k * ratio, uint64_t(count4k) * ratio, dst, src, purpose);
    }

    bool readSectors(uint64_t first, uint32_t sectors, void *dst) {
        return online && transfer(first, sectors, dst, nullptr, IoPurpose::Required);
    }

    bool flush() {
        if (!online) return false;
        Command cmd{};
        cmd.opcode = kNvmFlush;
        cmd.nsid = disk.nsid;
        return submit(1, cmd);
    }

private:
    bool transfer(uint64_t lba, uint64_t sectors, void *dst, const void *src, IoPurpose purpose) {
        if (bool(dst) == bool(src) || !sectors || lba >= disk.sectorCount || sectors > disk.sectorCount - lba) {
            io->log("[q8b-nvme] refused lba=%llu sectors=%llu\n", static_cast<unsigned long long>(lba),
                    static_cast<unsigned long long>(sectors));
            return false;
        }
        const uint32_t limit = maxUnits * (kUnit / disk.sectorBytes);
        uint64_t offset = 0;
        // BootLog copies the previous run only once. Share one deadline
        // across its header, messages and slots to leave time for the first
        // live round (30 s watchdog). Never abandon a command still in DMA.
        const bool previous = purpose == IoPurpose::PreviousLog;
        if (previous && !previousLogDeadline) previousLogDeadline = io->nowUs() + kPreviousLogBudgetUs;
        while (sectors) {
            if (previous && io->nowUs() >= previousLogDeadline) return false;
            const uint32_t run = sectors < limit ? uint32_t(sectors) : limit;
            const uint32_t bytes = run * disk.sectorBytes;
            Command cmd{};
            cmd.opcode = src ? kNvmWrite : kNvmRead;
            cmd.nsid = disk.nsid;
            cmd.cdw10 = uint32_t(lba);
            cmd.cdw11 = uint32_t(lba >> 32);
            cmd.cdw12 = (run - 1) | (src ? 1u << 30 : 0); // FUA on every write
            setPrps(cmd, bytes);
            if (src) __builtin_memcpy(dma + kData, static_cast<const uint8_t *>(src) + offset, bytes);
            io->publish(dma + kData, bytes);
            if (!submit(1, cmd, purpose)) return false;
            if (previous && io->nowUs() >= previousLogDeadline) return false;
            if (dst) {
                io->acquire(dma + kData, bytes);
                __builtin_memcpy(static_cast<uint8_t *>(dst) + offset, dma + kData, bytes);
            }
            sectors -= run;
            lba += run;
            offset += bytes;
        }
        return true;
    }
};
} // namespace q8b_nvme
