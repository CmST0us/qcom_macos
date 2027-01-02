// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Pure TLV parser for Intel AX210 .ucode and .pnvm firmware images.
#pragma once

#include "QcomMacosAx210Regs.h"

namespace QcomMacosAx210 {

struct FwSection {
    uint32_t devAddr;
    const uint8_t *data;
    uint32_t len;
};

struct FwImage {
    char version[32];
    uint32_t phyConfig;
    uint32_t capaFlags;
    uint32_t nScanChannels;
    uint32_t apiWords[4];
    uint32_t capaWords[4];
    Ax210FwCmdVersion cmdVersions[256];
    uint32_t nCmdVersions;
    const uint8_t *iml;
    uint32_t imlLen;
    FwSection lmac[kMaxDramEntry];
    uint32_t lmacCount;
    FwSection umac[kMaxDramEntry];
    uint32_t umacCount;
    FwSection paging[kMaxDramEntry];
    uint32_t pagingCount;

    bool hasApi(uint32_t bit) const {
        return bit < 128 && (apiWords[bit / 32] & (1u << (bit % 32))) != 0;
    }
    bool hasCapa(uint32_t bit) const {
        return bit < 128 && (capaWords[bit / 32] & (1u << (bit % 32))) != 0;
    }
    uint8_t cmdVer(uint8_t grp, uint8_t cmd) const;
    uint8_t notifVer(uint8_t grp, uint8_t cmd) const;
    uint8_t validTxAnt() const { return static_cast<uint8_t>((phyConfig >> 16) & 0xfu); }
    uint8_t validRxAnt() const { return static_cast<uint8_t>((phyConfig >> 20) & 0xfu); }
};

struct PnvmMatch {
    uint32_t version;
    const uint8_t *sections[kMaxDramEntry];
    uint32_t lengths[kMaxDramEntry];
    uint32_t count;
    uint32_t totalBytes;
};

bool parseUcode(const uint8_t *data, size_t len, FwImage &out);
bool parsePnvm(const uint8_t *data, size_t len, const uint32_t skuId[3],
               uint16_t hwRevType, uint16_t rfIdType, PnvmMatch &out);

// Pack an array of sections into a contiguous 4 KiB-aligned DMA buffer, writing
// each section's 64-bit physical address into dstAddrs[].
uint32_t packedAlignedSize(const FwSection *sections, uint32_t count, uint32_t align = 4096);
bool packSections(const FwSection *sections, uint32_t count, uint8_t *va, uint64_t pa,
                  uint32_t capacity, void *dstAddrs, uint32_t align = 4096);

} // namespace QcomMacosAx210
