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

#include "QcomMacosNvmeHost.h"

namespace qcom_macos_nvme {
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
constexpr uint32_t kCcShutdownNormal = 1u << 14;
constexpr uint32_t kCcShutdownMask = 3u << 14;
constexpr uint32_t kCstsReady = 1u << 0;
constexpr uint32_t kCstsFatal = 1u << 1;
constexpr uint32_t kCstsShutdownMask = 3u << 2;
constexpr uint32_t kCstsShutdownComplete = 2u << 2;

// Admin opcodes
constexpr uint8_t kAdminDeleteSq = 0x00;
constexpr uint8_t kAdminCreateSq = 0x01;
constexpr uint8_t kAdminGetLog = 0x02;
constexpr uint8_t kAdminDeleteCq = 0x04;
constexpr uint8_t kAdminCreateCq = 0x05;
constexpr uint8_t kAdminIdentify = 0x06;
constexpr uint8_t kAdminSetFeatures = 0x09;
constexpr uint8_t kAdminGetFeatures = 0x0a;
constexpr uint32_t kPowerManagement = 0x02;
constexpr uint32_t kAutonomousPower = 0x0c;
constexpr uint32_t kThermalManagement = 0x10;
// NVM opcodes
constexpr uint8_t kNvmFlush = 0x00;
constexpr uint8_t kNvmWrite = 0x01;
constexpr uint8_t kNvmRead = 0x02;
enum class IoPurpose { Required, PreviousLog, OptionalAdmin };
// Completion status after removing phase, flags and retry delay (SCT:SC).
constexpr uint32_t kUnrecoveredRead = 0x281;
constexpr uint32_t kUnwrittenBlock = 0x287;
constexpr uint64_t kPreviousLogBudgetUs = 2000000;
constexpr uint64_t kShutdownBudgetUs = 5000000;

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

// Identify Controller and SMART / Health Information, NVM Express 1.4.
// Kelvin throughout. Diagnostics omit the serial, model string and namespace data.
struct Health {
    uint16_t warningK, criticalK, minimumK, maximumK;
    int powerState = -1, apst = -1;
    uint32_t thermal;
    uint32_t sequence, seconds;
    uint16_t temperature, peak, sensor1, sensor2, hottest;
    uint8_t warning;
    uint32_t warningMinutes, criticalMinutes;
    uint32_t transitions1, transitions2, seconds1, seconds2;
    uint64_t mediaErrors, errors, unsafe;
    uint64_t readBytes, writtenBytes;
    uint32_t slowestReadUs, slowestWriteUs;
    uint32_t entryUs, exitUs, idleMs, pauses;
};

// The PC SN530 in the Q8B J3 slot reports 354/356 K out of reset. The
// second trip occurs at the drive's own SMART warning temperature. Use
// its two autonomous thermal stages before the 70 C operating limit.
// HCTM CDW11 is TMT1 in the high half, TMT2 in the low half (Kelvin).
inline uint32_t sn530ThermalTarget(const Health &h) {
    constexpr unsigned mild = 338, strong = 343;
    const unsigned first = h.thermal >> 16, second = h.thermal & 0xffff;
    if (!h.minimumK || h.minimumK > mild || h.maximumK < strong ||
        !h.warningK || h.warningK <= strong || h.criticalK <= h.warningK ||
        (first && (first < h.minimumK || first > h.maximumK)) ||
        (second && (second < h.minimumK || second > h.maximumK)) ||
        (first && second && first >= second)) return h.thermal;
    // Preserve lower limits set by firmware. Never raise either threshold.
    const unsigned t1 = first && first < mild ? first : mild;
    const unsigned t2 = second && second < strong ? second : strong;
    return t1 < t2 ? (t1 << 16) | t2 : h.thermal;
}

// Leave room for PS3 residency, not just its transition time. Charging the
// previous command's wall time also charged every wake and HCTM stall,
// producing many short, ineffective sleeps even for a handful of pages.
struct Cooling {
    static constexpr unsigned idleMs = 50;
    uint64_t bytes = 0, finished = 0;

    unsigned waitMs(uint64_t now, unsigned kelvin) {
        const uint64_t gap = (now - finished) / 1000;
        if (kelvin < 343 || kelvin == UINT16_MAX || !finished) {
            bytes = 0;
            return 0;
        }
        unsigned burstMiB = 48, rest = 200;
        if (kelvin >= 354) {
            burstMiB = 4;
            rest = 400;
        } else if (kelvin >= 352) {
            burstMiB = 12;
            rest = 300;
        } else if (kelvin >= 349) {
            burstMiB = 16;
            rest = 260;
        } else if (kelvin >= 346) {
            burstMiB = 24;
            rest = 220;
        }
        if (gap >= rest) {
            bytes = 0;
            return 0;
        }
        if (bytes < (burstMiB << 20)) return 0;
        bytes = 0;
        return rest - unsigned(gap);
    }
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
#ifdef QCOM_MACOS_NVME_RECOVERY
    uint8_t recoverySn[20]{};
#endif
    uint32_t depth = 0;
    uint32_t stride = 0;
    uint32_t pageBytes = 0;
    uint32_t maxUnits = kMaxUnits;
    uint64_t previousLogDeadline = 0;
    uint64_t shutdownDeadline = 0;
    bool online = false;
    Health health{};
    bool hasApst = false, hasThermal = false;
    bool sn530 = false, shallowIdle = false, lowPowerIo = false;
    Cooling cooling{};
    uint64_t nextSample = 0;

    static uint16_t get16(const uint8_t *at) {
        return uint16_t(at[0] | (uint16_t(at[1]) << 8));
    }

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

    void retire() {
        online = false;
#ifdef QCOM_MACOS_NVME_RECOVERY
        __builtin_memset(recoverySn, 0, sizeof(recoverySn));
#endif
    }

    bool commandFailed(const char *error, unsigned qid, const Command &cmd, uint32_t csts,
                       const char *stage, uint64_t elapsed, uint32_t result = 0, uint32_t source = 0) {
        // A late completion may still DMA into this window. Never issue a
        // retry, reset the queues, rebind the namespace or reuse the pages.
        retire();
#ifdef QCOM_MACOS_BOOT_BENCH
        io->captureLink(csts, true);
#endif
        io->log("[q8b-nvme] %s q=%u cid=%u op=%#x nsid=%u cdw10=%#x cdw11=%#x cdw12=%#x"
                " sq=%#x cqe=%#x csts=%#x phase=%s up=%u us=%llu\n", error, qid, unsigned(cmd.cid),
                unsigned(cmd.opcode), cmd.nsid, cmd.cdw10, cmd.cdw11, cmd.cdw12, source, result, csts,
                stage, unsigned(io->nowUs() / 1000000), static_cast<unsigned long long>(elapsed));
        return false;
    }

    bool submit(unsigned qid, Command &cmd, IoPurpose purpose = IoPurpose::Required,
                uint32_t *value = nullptr) {
        Queue &q = queues[qid];
        cmd.cid = q.nextId++;
        uint32_t csts = io->read32(kCsts);
        if ((csts & (kCstsReady | kCstsFatal)) != kCstsReady)
            return commandFailed("controller", qid, cmd, csts, "before", 0);

        uint32_t timeoutUs = qid ? 10000000 : 5000000;
        if (shutdownDeadline) {
            const uint64_t now = io->nowUs();
            if (now >= shutdownDeadline)
                return commandFailed("timeout", qid, cmd, csts, "before", 0);
            timeoutUs = uint32_t(shutdownDeadline - now);
        }
        const uint32_t sqDoorbell = kDoorbells + 2 * qid * stride;
        uint8_t *entry = dma + (qid ? kIoSq : kAdminSq) + q.tail * sizeof(Command);
        __builtin_memcpy(entry, &cmd, sizeof(cmd));
        io->publish(entry, sizeof(cmd));
        q.tail = (q.tail + 1) % depth;
        io->write32(sqDoorbell, q.tail);

        const uint32_t cqOffset = (qid ? kIoCq : kAdminCq) + q.head * 16;
        const auto *cq = reinterpret_cast<const volatile uint32_t *>(dma + cqOffset);
        const uint64_t start = io->nowUs();
        uint32_t result;
        for (uint32_t polls = 0; ; ++polls) {
            // Four CQEs share one cache line. Acquire the phase before SQHD/SQID.
            io->acquire(dma + (cqOffset & ~63u), 64);
            result = __atomic_load_n(cq + 3, __ATOMIC_ACQUIRE);
            if (((result >> 16) & 1) == q.phase) break;
            if (polls >= timeoutUs || io->nowUs() - start >= timeoutUs)
                return commandFailed("timeout", qid, cmd, io->read32(kCsts), "wait", io->nowUs() - start, result);
            if ((polls & 255) == 255) {
                csts = io->read32(kCsts);
                if ((csts & (kCstsReady | kCstsFatal)) != kCstsReady)
                    return commandFailed("controller", qid, cmd, csts, "wait", io->nowUs() - start, result);
            }
            io->delayUs(1);
        }

        const uint32_t source = cq[2];
        if ((result & 0xffff) != cmd.cid || (source >> 16) != qid || (source & 0xffff) != q.tail)
            return commandFailed("unexpected completion", qid, cmd, io->read32(kCsts),
                                 "complete", io->nowUs() - start, result, source);
        // DW0 belongs to this completion only until the CQ head doorbell.
        const uint32_t response = value ? cq[0] : 0;
        q.head = (q.head + 1) % depth;
        if (!q.head) q.phase ^= 1;
        io->write32(sqDoorbell + stride, q.head);
        if (result >> 17) {
            csts = io->read32(kCsts);
            const uint32_t status = (result >> 17) & 0x7ff;
            // Unsupported optional features/logs have a valid, consumed CQE.
            // A failed transport, bad CID or fatal controller still retires the disk.
            if (purpose == IoPurpose::OptionalAdmin && qid == 0 &&
                (status == 1 || status == 2 || status == 0x109 || status == 0x10e) &&
                (csts & (kCstsReady | kCstsFatal)) == kCstsReady) {
                io->log("[q8b-nvme] optional op=%#x cdw10=%#x status=%#x\n", cmd.opcode, cmd.cdw10, status);
                return false;
            }
            // The matching completion was consumed. A local media error in
            // the optional log discards that copy without retiring the disk.
            if (purpose == IoPurpose::PreviousLog && qid == 1 && cmd.opcode == kNvmRead &&
                (status == kUnrecoveredRead || status == kUnwrittenBlock) &&
                (csts & (kCstsReady | kCstsFatal)) == kCstsReady) {
                io->log("[q8b-nvme] previous log unavailable cid=%u status=%#x\n", unsigned(cmd.cid), status);
                return false;
            }
            return commandFailed("command status", qid, cmd, csts, "complete", io->nowUs() - start, result, source);
        }
        if (value) *value = response;
#ifdef QCOM_MACOS_BOOT_BENCH
        if (qid == 1 && (cmd.opcode == kNvmRead || cmd.opcode == kNvmWrite)) {
            const bool write = cmd.opcode == kNvmWrite;
            uint32_t &maxUs = write ? health.slowestWriteUs : health.slowestReadUs;
            const uint64_t elapsed = io->nowUs() - start;
            if (elapsed > maxUs) maxUs = uint32_t(elapsed);
            (write ? health.writtenBytes : health.readBytes) += uint64_t((cmd.cdw12 & 65535) + 1) * disk.sectorBytes;
        }
#endif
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
#ifdef QCOM_MACOS_NVME_RECOVERY
        // The next Identify reuses this page. EFI hashes bytes 4..23 verbatim.
        __builtin_memcpy(recoverySn, page + 4, sizeof(recoverySn));
#endif
        const uint32_t nn = get32(page + 516);
        const uint32_t mdts = page[77];
        health.warningK = get16(page + 266);
        health.criticalK = get16(page + 268);
        hasApst = page[265] & 1;
        hasThermal = get16(page + 322) & 1;
        // MN is a space-padded 40-byte field. Restrict tuning to this
        // family, including the WDC and Western Digital model prefixes.
        if (get16(page) == 0x15b7) {
            for (unsigned i = 24; i + 5 < 64; ++i) {
                if ((i == 24 || page[i - 1] == ' ') && !__builtin_memcmp(page + i, "SN530", 5) &&
                    (page[i + 5] == ' ' || page[i + 5] == 0)) sn530 = true;
            }
        }
        // PSD0..2 must be operational and PSD3 non-operational. Never
        // request the deepest sleep state or assume a fixed wake latency.
        if (sn530 && hasApst && page[263] >= 3 && page[263] < 32) {
            const auto *states = page + 2048;
            const auto *ps3 = states + 3 * 32;
            health.entryUs = get32(ps3 + 4);
            health.exitUs = get32(ps3 + 8);
            shallowIdle = !((states[3] | states[35] | states[67]) & 2) && (ps3[3] & 2) &&
                          health.entryUs && health.exitUs && health.entryUs <= 5000 && health.exitUs <= 15000;
            // Only select an operational PS2 that actually reduces the
            // sustained power ceiling. The MP scale flag selects 0.0001 W.
            const auto power = [](const uint8_t *ps) {
                return unsigned(get16(ps)) * (ps[3] & 1 ? 1u : 100u);
            };
            const unsigned limit = power(states + 64);
            lowPowerIo = shallowIdle && limit && limit <= 20000 && limit < power(states);
        }
        if (hasThermal) {
            health.minimumK = get16(page + 324);
            health.maximumK = get16(page + 326);
        }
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

    // The admin queue shares the data bounce buffer with normal I/O. Only
    // issue these commands at request boundaries while holding the host gate.
    bool readFeature(uint32_t id, uint32_t &value) {
        if (!online) return false;
        Command cmd{};
        cmd.opcode = kAdminGetFeatures;
        cmd.cdw10 = id;
        if (id == kAutonomousPower) {
            cmd.prp1 = pa + kData;
            __builtin_memset(dma + kData, 0, 512);
            io->publish(dma + kData, 512);
        }
        if (!submit(0, cmd, IoPurpose::OptionalAdmin, &value)) return false;
        if (id == kAutonomousPower) io->acquire(dma + kData, 256);
        return true;
    }

    void configureThermal() {
        if (!hasThermal) return;
#ifndef QCOM_MACOS_BOOT_BENCH
        if (!sn530) return;
#endif
        if (!readFeature(kThermalManagement, health.thermal) || !sn530) return;
        const uint32_t target = sn530ThermalTarget(health);
        if (target == health.thermal) return;
        Command cmd{};
        cmd.opcode = kAdminSetFeatures;
        cmd.cdw10 = kThermalManagement; // SV=0: scoped to this controller session
        cmd.cdw11 = target;
        if (!submit(0, cmd, IoPurpose::OptionalAdmin)) return;
        health.thermal = 0;
        if (!readFeature(kThermalManagement, health.thermal) || health.thermal != target)
            io->log("[q8b-nvme] thermal readback expected=%x actual=%x\n", target, health.thermal);
    }

    void configurePower() {
        uint32_t value;
        if (readFeature(kPowerManagement, value)) {
            health.powerState = int(value & 31);
            if (lowPowerIo && health.powerState < 2) {
                Command cmd{};
                cmd.opcode = kAdminSetFeatures;
                cmd.cdw10 = kPowerManagement;
                cmd.cdw11 = (value & 0xe0u) | 2;
                if (submit(0, cmd, IoPurpose::OptionalAdmin)) {
                    health.powerState = -1;
                    if (readFeature(kPowerManagement, value)) health.powerState = int(value & 31);
                }
            }
        }
        if (!hasApst || !readFeature(kAutonomousPower, value)) return;
        health.apst = int(value & 1);
        if (!shallowIdle) return;

        // NVMe APST is a 256-byte table indexed by current power state.
        // ITPT is in ms, ITPS in bits 7:3. Leave PS3 and PS4 entries zero.
        constexpr uint64_t transition = (Cooling::idleMs << 8) | (3u << 3);
        auto *table = reinterpret_cast<uint64_t *>(dma + kData);
        if (!health.apst) {
            __builtin_memset(table, 0, 256);
            for (unsigned i = 0; i < 3; ++i) table[i] = transition;
            io->publish(table, 256);
            Command cmd{};
            cmd.opcode = kAdminSetFeatures;
            cmd.prp1 = pa + kData;
            cmd.cdw10 = kAutonomousPower;
            cmd.cdw11 = 1;
            if (!submit(0, cmd, IoPurpose::OptionalAdmin)) return;
            health.apst = -1;
            if (!readFeature(kAutonomousPower, value)) return;
            health.apst = int(value & 1);
            if (!health.apst) return;
        }
        // Reuse an identical preconfigured table. Do not silently replace
        // another controller policy or claim its idle time as ours.
        for (unsigned i = 0; i < 32; ++i) {
            if (table[i] != (i < 3 ? transition : 0)) return;
        }
        health.idleMs = Cooling::idleMs;
    }

    bool sampleHealth() {
        Command cmd{};
        cmd.opcode = kAdminGetLog;
        cmd.nsid = UINT32_MAX;
        cmd.prp1 = pa + kData;
        cmd.cdw10 = (127u << 16) | (1u << 15) | 2; // 512 B, retain async events, SMART
        auto *page = dma + kData;
        __builtin_memset(page, 0, 512);
        io->publish(page, 512);
        if (!submit(0, cmd, IoPurpose::OptionalAdmin)) return false;
        io->acquire(page, 512);
        ++health.sequence;
        health.seconds = uint32_t(io->nowUs() / 1000000);
        health.warning = page[0];
        health.temperature = get16(page + 1);
        if (health.temperature > health.peak) health.peak = health.temperature;
        health.unsafe = get64(page + 144);
        health.mediaErrors = get64(page + 160);
        health.errors = get64(page + 176);
        health.warningMinutes = get32(page + 192);
        health.criticalMinutes = get32(page + 196);
        health.sensor1 = get16(page + 200);
        health.sensor2 = get16(page + 202);
        health.hottest = 0;
        for (unsigned offset = 200; offset < 216; offset += 2) {
            const uint16_t kelvin = get16(page + offset);
            if (kelvin > health.hottest) health.hottest = kelvin;
        }
        health.transitions1 = get32(page + 216);
        health.transitions2 = get32(page + 220);
        health.seconds1 = get32(page + 224);
        health.seconds2 = get32(page + 228);
        return true;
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
        if (!waitReady(true, timeoutUs) || !discover() || !createQueues()) {
            retire();
            return false;
        }
        online = true;
        configureThermal();
#ifdef QCOM_MACOS_BOOT_BENCH
        configurePower();
#else
        if (shallowIdle) configurePower();
#endif
        if (!online) return false;
#ifdef QCOM_MACOS_BOOT_BENCH
        io->captureLink(io->read32(kCsts), false);
#endif
        observe();
        if (!online) return false;
        io->log("[q8b-nvme] ready nsid=%u sector=%u sectors=%llu page=%u depth=%u max4k=%u\n",
                disk.nsid, disk.sectorBytes, static_cast<unsigned long long>(disk.sectorCount),
                pageBytes, depth, maxUnits);
        return true;
    }

    bool ready() const { return online; }
    const Geometry &geometry() const { return disk; }
    uint32_t commandBlocks() const { return maxUnits; }

#ifdef QCOM_MACOS_NVME_RECOVERY
    bool recoverySerial(uint8_t serial[20]) const {
        if (!online || !serial) return false;
        // Match nvme_probe_controller: require one printable non-space byte.
        for (uint8_t byte : recoverySn) {
            if (byte > ' ' && byte < 0x7f) {
                __builtin_memcpy(serial, recoverySn, sizeof(recoverySn));
                return true;
            }
        }
        return false;
    }
#endif

    void observe() {
#ifndef QCOM_MACOS_BOOT_BENCH
        if (!health.idleMs) return;
#endif
        if (!online || io->nowUs() < nextSample) return;
        const bool sampled = sampleHealth();
        nextSample = sampled ? io->nowUs() + 2000000 : UINT64_MAX;
#ifdef QCOM_MACOS_BOOT_BENCH
        io->publishHealth(health);
#endif
    }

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

    // Final orderly shutdown only, after admission has closed and the last
    // request returned. Flush and FUA alone do not signal power removal.
    bool shutdown(uint64_t deadline) {
        shutdownDeadline = deadline;
        if (!flush()) return false;
        retire();
        Command sq{};
        sq.opcode = kAdminDeleteSq;
        sq.cdw10 = 1;
        if (!submit(0, sq)) return false;
        Command cq{};
        cq.opcode = kAdminDeleteCq;
        cq.cdw10 = 1;
        if (!submit(0, cq)) return false;

        const uint32_t cc = io->read32(kCc);
        if ((cc & (kCcEnable | kCcShutdownMask)) != kCcEnable) {
            io->log("[q8b-nvme] shutdown invalid cc=%#x\n", cc);
            return false;
        }
        uint32_t status = io->read32(kCsts);
        if ((status & (kCstsReady | kCstsFatal | kCstsShutdownMask)) != kCstsReady ||
            io->nowUs() >= deadline) {
            io->log("[q8b-nvme] shutdown before SHN csts=%#x\n", status);
            return false;
        }
        io->write32(kCc, cc | kCcShutdownNormal);
        for (unsigned tick = 0; tick < 5000; ++tick) {
            status = io->read32(kCsts);
            if (status == UINT32_MAX || (status & kCstsFatal)) break;
            if ((status & kCstsShutdownMask) == kCstsShutdownComplete) return true;
            if (io->nowUs() >= deadline) break;
            io->sleepMs(1);
        }
        io->log("[q8b-nvme] shutdown awaiting SHST csts=%#x\n", status);
        return false;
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
            if (!previous) observe();
            if (!online) return false;
            if (!previous && health.idleMs) {
                const unsigned wait = cooling.waitMs(io->nowUs(), health.temperature);
                if (wait) {
                    io->sleepMs(wait);
                    ++health.pauses;
                }
            }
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
            if (health.idleMs && !previous) {
                cooling.finished = io->nowUs();
                cooling.bytes += bytes;
            }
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
} // namespace qcom_macos_nvme
