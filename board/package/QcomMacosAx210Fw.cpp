// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Pure TLV parser for Intel AX210 .ucode and .pnvm firmware images.
#include "QcomMacosAx210Fw.h"

#ifdef KERNEL
#include <libkern/libkern.h>
#include <string.h>
#else
#include <cstdio>
#include <cstring>
#endif

namespace QcomMacosAx210 {
namespace {

inline uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline size_t align4(size_t n) { return (n + 3u) & ~size_t(3); }

void formatFwVersion(char out[32], uint32_t major, uint32_t minor, uint32_t api) {
    if (major >= 35) {
        snprintf(out, 32, "%u.%08x.%u", major, minor, api);
    } else {
        snprintf(out, 32, "%u.%u.%u", major, minor, api);
    }
}

} // namespace

uint8_t FwImage::cmdVer(uint8_t grp, uint8_t cmd) const {
    for (uint32_t i = 0; i < nCmdVersions; ++i) {
        if (cmdVersions[i].group == grp && cmdVersions[i].cmd == cmd)
            return cmdVersions[i].cmd_ver;
    }
    return kFwCmdVerUnknown;
}

uint8_t FwImage::notifVer(uint8_t grp, uint8_t cmd) const {
    for (uint32_t i = 0; i < nCmdVersions; ++i) {
        if (cmdVersions[i].group == grp && cmdVersions[i].cmd == cmd)
            return cmdVersions[i].notif_ver;
    }
    return kFwCmdVerUnknown;
}

bool parseUcode(const uint8_t *data, size_t len, FwImage &out) {
    memset(&out, 0, sizeof(out));
    out.nScanChannels = 67;
    if (!data || len < sizeof(Ax210TlvUcodeHeader)) return false;

    const uint32_t zero = le32(data + 0);
    const uint32_t magic = le32(data + 4);
    if (zero != 0 || magic != kTlvUcodeMagic) return false;

    const uint32_t ver = le32(data + 72);
    formatFwVersion(out.version, (ver >> 24) & 0xffu, (ver >> 16) & 0xffu, ver & 0xffffu);

    size_t pos = sizeof(Ax210TlvUcodeHeader);
    unsigned rtStage = 0; // 0 = LMAC, 1 = UMAC, 2 = PAGING
    while (pos + sizeof(Ax210UcodeTlv) <= len) {
        const uint32_t tlvType = le32(data + pos);
        const uint32_t tlvLen = le32(data + pos + 4);
        pos += sizeof(Ax210UcodeTlv);
        if (tlvLen > len - pos) return false;
        const uint8_t *body = data + pos;

        switch (tlvType) {
        case kTlvFlags:
            if (tlvLen < 4) return false;
            out.capaFlags = le32(body);
            break;
        case kTlvPhySku:
            if (tlvLen != 4) return false;
            out.phyConfig = le32(body);
            break;
        case kTlvNScanChannels:
            if (tlvLen != 4) return false;
            out.nScanChannels = le32(body);
            if (!out.nScanChannels || out.nScanChannels > 67) return false;
            break;
        case kTlvFwVersion:
            if (tlvLen != 12) return false;
            formatFwVersion(out.version, le32(body), le32(body + 4), le32(body + 8));
            break;
        case kTlvApiChangesSet: {
            if (tlvLen != 8) return false;
            const uint32_t idx = le32(body);
            const uint32_t fl = le32(body + 4);
            if (idx >= 4) return false;
            out.apiWords[idx] |= fl;
            break;
        }
        case kTlvEnabledCapa: {
            if (tlvLen != 8) return false;
            const uint32_t idx = le32(body);
            const uint32_t fl = le32(body + 4);
            if (idx >= 4) return false;
            out.capaWords[idx] |= fl;
            break;
        }
        case kTlvCmdVersions: {
            const uint32_t count = tlvLen / sizeof(Ax210FwCmdVersion);
            if (out.nCmdVersions || count > sizeof(out.cmdVersions) / sizeof(out.cmdVersions[0]))
                return false;
            memcpy(out.cmdVersions, body, count * sizeof(Ax210FwCmdVersion));
            out.nCmdVersions = count;
            break;
        }
        case kTlvIml:
            if (!tlvLen) return false;
            out.iml = body;
            out.imlLen = tlvLen;
            break;
        case kTlvSecRt: {
            if (tlvLen < 4) return false;
            const uint32_t devAddr = le32(body);
            if (devAddr == kCpu1Cpu2Sep) {
                if (rtStage != 0) return false;
                rtStage = 1;
                break;
            }
            if (devAddr == kPagingSep) {
                if (rtStage != 1) return false;
                rtStage = 2;
                break;
            }
            const FwSection sec{devAddr, body + 4, tlvLen - 4};
            if (!sec.len) break;
            if (rtStage == 0) {
                if (out.lmacCount >= kMaxDramEntry) return false;
                out.lmac[out.lmacCount++] = sec;
            } else if (rtStage == 1) {
                if (out.umacCount >= kMaxDramEntry) return false;
                out.umac[out.umacCount++] = sec;
            } else {
                if (out.pagingCount >= kMaxDramEntry) return false;
                out.paging[out.pagingCount++] = sec;
            }
            break;
        }
        default:
            break;
        }

        const size_t step = align4(tlvLen);
        if (step > len - pos) break;
        pos += step;
    }

    return out.iml != nullptr && out.imlLen > 0 && out.lmacCount > 0 && out.umacCount > 0 &&
           out.phyConfig != 0;
}

bool parsePnvm(const uint8_t *data, size_t len, const uint32_t skuId[3],
               uint16_t hwRevType, uint16_t rfIdType, PnvmMatch &out) {
    memset(&out, 0, sizeof(out));
    if (!data || len < sizeof(Ax210UcodeTlv) || !skuId) return false;
    if (!skuId[0] && !skuId[1] && !skuId[2]) return false;

    size_t pos = 0;
    while (pos + sizeof(Ax210UcodeTlv) <= len) {
        const uint32_t tlvType = le32(data + pos);
        const uint32_t tlvLen = le32(data + pos + 4);
        pos += sizeof(Ax210UcodeTlv);
        if (tlvLen > len - pos) return false;
        const size_t step = align4(tlvLen);
        if (step > len - pos) return false;

        if (tlvType != kTlvPnvmSku) {
            pos += step;
            continue;
        }
        if (tlvLen < 12) return false;
        const bool skuMatches =
            le32(data + pos) == skuId[0] &&
            le32(data + pos + 4) == skuId[1] &&
            le32(data + pos + 8) == skuId[2];
        pos += step;
        if (!skuMatches) continue;

        PnvmMatch candidate{};
        bool hwMatch = false;
        size_t sub = pos;
        while (sub + sizeof(Ax210UcodeTlv) <= len) {
            const uint32_t st = le32(data + sub);
            const uint32_t sl = le32(data + sub + 4);
            if (st == kTlvPnvmSku) break;
            sub += sizeof(Ax210UcodeTlv);
            if (sl > len - sub) return false;
            const uint8_t *body = data + sub;

            if (st == kTlvPnvmVersion && sl >= 4) {
                candidate.version = le32(body);
            } else if (st == kTlvHwType && sl >= 4 && !hwMatch) {
                const uint16_t macType = le16(body);
                const uint16_t rfId = le16(body + 2);
                if (macType == hwRevType && rfId == rfIdType) hwMatch = true;
            } else if (st == kTlvSecRt && sl > 4) {
                if (le32(body) != kPnvmSep) {
                    if (candidate.count >= kMaxDramEntry) return false;
                    const uint32_t payloadLen = sl - 4;
                    if (payloadLen > UINT32_MAX - candidate.totalBytes) return false;
                    candidate.sections[candidate.count] = body + 4;
                    candidate.lengths[candidate.count] = payloadLen;
                    candidate.totalBytes += payloadLen;
                    ++candidate.count;
                }
            }
            const size_t sstep = align4(sl);
            if (sstep > len - sub) break;
            sub += sstep;
        }
        if (hwMatch && candidate.count > 0 && candidate.totalBytes > 0) {
            out = candidate;
            return true;
        }
    }
    return false;
}

uint32_t packedAlignedSize(const FwSection *sections, uint32_t count, uint32_t align) {
    if (!align || (align & (align - 1))) return 0;
    uint32_t total = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t padded = (sections[i].len + align - 1u) & ~(align - 1u);
        if (padded > UINT32_MAX - total) return 0;
        total += padded;
    }
    return total;
}

bool packSections(const FwSection *sections, uint32_t count, uint8_t *va, uint64_t pa,
                  uint32_t capacity, void *dstAddrs, uint32_t align) {
    if (!va || !dstAddrs || !align || (align & (align - 1))) return false;
    auto *dst = static_cast<uint8_t *>(dstAddrs);
    uint32_t off = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint32_t padded = (sections[i].len + align - 1u) & ~(align - 1u);
        if (padded > capacity - off) return false;
        memcpy(va + off, sections[i].data, sections[i].len);
        if (padded > sections[i].len) memset(va + off + sections[i].len, 0, padded - sections[i].len);
        const uint64_t addr = pa + off;
        memcpy(dst + static_cast<size_t>(i) * sizeof(uint64_t), &addr, sizeof(addr));
        off += padded;
    }
    return true;
}

} // namespace QcomMacosAx210
