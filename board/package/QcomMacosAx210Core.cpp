// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Intel AX210 (8086:2725) Gen3 Wi-Fi core implementing the Q8B/WTL v6 station
// interface. Hardware programming and MVM sequences derived from OpenBSD
// sys/dev/pci/if_iwx.c (ISC, Intel Corporation & OpenBSD) and WTLWireless
// MtkScan.cpp / MtkSec.cpp (ISC, watchthelight).
#ifdef KERNEL
#include <libkern/libkern.h>
#include <stdarg.h>
#include <string.h>
#else
#include <cstdarg>
#include <cstdio>
#include <cstring>
#endif
#include "QcomMacosAx210Core.h"
#include "MtkCrypto.h"

namespace QcomMacosAx210 {
namespace {

constexpr uint32_t kScanSettleTicks = 250;
constexpr uint32_t kScanTimeoutTicks = 20000;
constexpr uint32_t kBssAgeTicks = 60000;
constexpr uint32_t kAuthTimeoutTicks = 2000;
constexpr uint32_t kAuthRetryTicks = 500;
constexpr uint32_t kAssocTimeoutTicks = 2000;
constexpr uint32_t kAssocRetryTicks = 500;
constexpr uint32_t kHandshakeTimeoutTicks = 10000;
constexpr uint32_t kM4FreeWaitTicks = 100;
constexpr uint32_t kCmRescanTicks = 5000;
constexpr uint32_t kCmRescanSlowTicks = 15000;
constexpr uint32_t kCmSurveyTicks = 20000;
constexpr uint32_t kCmdDeadAfter = 3;

constexpr uint8_t kSnap[6] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00};
constexpr uint8_t kBroadcastMac[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
constexpr uint8_t kZeroMac[6] = {0, 0, 0, 0, 0, 0};

// Standard 11b/g/a rates in 500 kbps units.
constexpr uint8_t kRates2gBasic[] = {0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
constexpr uint8_t kRates2gExt[] = {0x30, 0x48, 0x60, 0x6c};
constexpr uint8_t kRates5g[] = {0x8c, 0x12, 0x98, 0x24, 0xb0, 0x48, 0x60, 0x6c};
constexpr uint8_t kWmmInfoIe[] = {0xdd, 7, 0x00, 0x50, 0xf2, 0x02, 0x00, 0x01, 0x00};

inline uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t le32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t le64(const uint8_t *p) {
    return static_cast<uint64_t>(le32(p)) | (static_cast<uint64_t>(le32(p + 4)) << 32);
}

inline void put16(uint8_t *p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>(v >> 8);
}

inline void put32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline bool validMac(const uint8_t m[6]) {
    constexpr uint8_t reserved[6] = {0x02, 0xcc, 0xaa, 0xff, 0xee, 0x00};
    return memcmp(m, reserved, 6) != 0 && memcmp(m, kBroadcastMac, 6) != 0 &&
           memcmp(m, kZeroMac, 6) != 0 && !(m[0] & 1u);
}

inline void flipHwAddr(uint32_t mac0, uint32_t mac1, uint8_t out[6]) {
    out[0] = static_cast<uint8_t>((mac0 >> 24) & 0xffu);
    out[1] = static_cast<uint8_t>((mac0 >> 16) & 0xffu);
    out[2] = static_cast<uint8_t>((mac0 >> 8) & 0xffu);
    out[3] = static_cast<uint8_t>(mac0 & 0xffu);
    out[4] = static_cast<uint8_t>((mac1 >> 8) & 0xffu);
    out[5] = static_cast<uint8_t>(mac1 & 0xffu);
}

inline bool validApple5gChan(uint8_t ch) {
    const bool lower = (ch % 4 == 0) && ((ch >= 36 && ch <= 64) || (ch >= 100 && ch <= 144));
    const bool upper = (ch % 4 == 1) && (ch >= 149 && ch <= 165);
    return lower || upper;
}

inline uint32_t frameHdrLen(const uint8_t *f) {
    const uint8_t type = f[0] & 0x0cu;
    const uint8_t subtype = (f[0] >> 4) & 0x0fu;
    if (type == 0x04) { // Control
        if (subtype == 0x0c || subtype == 0x0d) return 10; // CTS / ACK
        return 16;
    }
    uint32_t len = 24;
    if ((f[1] & 0x03u) == 0x03u) len += 6; // Addr4
    if (type == 0x08 && (subtype & 0x08u)) len += 2; // QoS
    if (f[1] & 0x80u) len += 4; // HT Control
    return len;
}

uint32_t estimateKbps(uint8_t phy, uint8_t mcs, uint8_t nss, uint16_t bwMhz, bool sgi) {
    if (!nss) nss = 1;
    if (phy == MTK_PHY_LEGACY) {
        static const uint32_t legacy[] = {6000, 9000, 12000, 18000, 24000, 36000, 48000, 54000};
        return mcs < 8 ? legacy[mcs] : 54000;
    }
    // Single-stream 20 MHz base rates (long GI, kbps) for MCS 0..9
    static const uint32_t base20[] = {
        6500, 13000, 19500, 26000, 39000, 52000, 58500, 65000, 78000, 86700
    };
    const uint32_t idx = mcs < 10 ? mcs : 9;
    uint32_t kbps = base20[idx] * nss;
    if (bwMhz >= 80) kbps = (kbps * 9) / 2;
    else if (bwMhz >= 40) kbps = (kbps * 21) / 10;
    if (sgi) kbps = (kbps * 10) / 9;
    return kbps;
}

uint8_t vhtCtrlPos(uint8_t primary, uint8_t center) {
    const int diff = static_cast<int>(primary) - static_cast<int>(center);
    switch (diff) {
    case -14: return kPhyCtrl4Below;
    case -10: return kPhyCtrl3Below;
    case -6:  return kPhyCtrl2Below;
    case -2:  return kPhyCtrl1Below;
    case 2:   return kPhyCtrl1Above;
    case 6:   return kPhyCtrl2Above;
    case 10:  return kPhyCtrl3Above;
    case 14:  return kPhyCtrl4Above;
    default:  return kPhyCtrl1Below;
    }
}

uint8_t *appendHtCapsIe(uint8_t *p, bool allow40, bool mimo2) {
    uint16_t cap = 0x016cu; // LDPC=0, RX STBC 1ss, SMPS disabled, SGI20
    if (allow40) cap |= 0x0042u; // 40 MHz + SGI40
    p[0] = 45; // HT Capabilities
    p[1] = 26;
    memset(p + 2, 0, 26);
    put16(p + 2, cap);
    p[4] = 0x17; // max A-MPDU 64K, density 4 us
    p[5] = 0xff; // MCS 0..7
    if (mimo2) p[6] = 0xff; // MCS 8..15
    return p + 28;
}

uint8_t *appendVhtCapsIe(uint8_t *p, bool mimo2) {
    // Max MPDU 3895, SGI80, RX STBC 1ss, max A-MPDU exp 7
    const uint32_t vhtCap = 0x03800120u;
    const uint16_t mcsMap = mimo2 ? 0xfffaU : 0xfffeU; // MCS 0-9 for 1ss/2ss
    p[0] = 191; // VHT Capabilities
    p[1] = 12;
    put32(p + 2, vhtCap);
    put16(p + 6, mcsMap);
    put16(p + 8, 0);
    put16(p + 10, mcsMap);
    put16(p + 12, 0);
    return p + 14;
}

} // namespace

// ---- Low-level CSR / PRPH / NIC lock ----------------------------------------------------

uint32_t Core::read32(uint32_t off) {
    const uint32_t v = bus_.read32(bus_.ctx, off);
    if (v == 0xffffffffu) ++badAccess_;
    return v;
}

void Core::write32(uint32_t off, uint32_t val) { bus_.write32(bus_.ctx, off, val); }
void Core::write8(uint32_t off, uint8_t val) { bus_.write8(bus_.ctx, off, val); }
void Core::setBits(uint32_t off, uint32_t bits) { write32(off, read32(off) | bits); }
void Core::clrBits(uint32_t off, uint32_t bits) { write32(off, read32(off) & ~bits); }

bool Core::pollBit(uint32_t off, uint32_t bits, uint32_t mask, uint32_t timeoutUs) {
    uint32_t left = timeoutUs;
    for (;;) {
        const uint32_t v = read32(off);
        if (v == 0xffffffffu) return false;
        if ((v & mask) == (bits & mask)) return true;
        if (left < 10) return false;
        left -= 10;
        bus_.delayUs(bus_.ctx, 10);
    }
}

bool Core::nicLock() {
    if (nicLocks_ > 0) {
        ++nicLocks_;
        return true;
    }
    setBits(kCsrGpCntrl, kCsrGpMacAccessReq);
    bus_.delayUs(bus_.ctx, 2);
    if (pollBit(kCsrGpCntrl, kCsrGpMacClockReady, kCsrGpMacClockReady | kCsrGpGoingToSleep, 150000)) {
        nicLocks_ = 1;
        return true;
    }
    logf("[q8b-ax210] nicLock timeout gp=0x%08x\n", read32(kCsrGpCntrl));
    return false;
}

void Core::nicUnlock() {
    if (nicLocks_ > 0 && --nicLocks_ == 0) clrBits(kCsrGpCntrl, kCsrGpMacAccessReq);
}

uint32_t Core::readPrphUnlocked(uint32_t addr) {
    write32(kHbusTargPrphRaddr, (addr & kPrphAddrMask) | (3u << 24));
    return read32(kHbusTargPrphRdat);
}

void Core::writePrphUnlocked(uint32_t addr, uint32_t val) {
    write32(kHbusTargPrphWaddr, (addr & kPrphAddrMask) | (3u << 24));
    write32(kHbusTargPrphWdat, val);
}

uint32_t Core::readUmacPrph(uint32_t addr) { return readPrphUnlocked(addr + kUmacPrphOffset); }
void Core::writeUmacPrph(uint32_t addr, uint32_t val) { writePrphUnlocked(addr + kUmacPrphOffset, val); }

void Core::logf(const char *fmt, ...) const {
    if (!bus_.log) return;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    bus_.log(bus_.ctx, buf);
}

// ---- Lifecycle & Initialization ---------------------------------------------------------

void Core::init(const BusOps &bus, BssEntry *bssStorage, Scratch *scratch,
                const uint8_t *ucode, size_t ucodeLen,
                const uint8_t *pnvm, size_t pnvmLen, const uint8_t *overrideMac) {
    bus_ = bus;
    bss_ = bssStorage;
    scratch_ = scratch;
    ucodeData_ = ucode;
    ucodeLen_ = ucodeLen;
    pnvmData_ = pnvm;
    pnvmLen_ = pnvmLen;
    hasOverrideMac_ = overrideMac != nullptr && validMac(overrideMac);
    if (hasOverrideMac_) memcpy(overrideMac_, overrideMac, 6);
    memcpy(country_, "00", 3);
    memcpy(countryWanted_, "00", 3);
}

bool Core::setHwReady() {
    setBits(kCsrHwIfConfigReg, kCsrHwIfNicReady);
    const bool ready = pollBit(kCsrHwIfConfigReg, kCsrHwIfNicReady, kCsrHwIfNicReady, 25000);
    if (ready) setBits(kCsrMboxSetReg, kCsrMboxOsAlive);
    return ready;
}

int Core::prepareCardHw() {
    if (setHwReady()) return 0;
    setBits(kCsrDbgLinkPwrMgmtReg, kCsrDbgLinkPwrMgmtDisabled);
    bus_.delayUs(bus_.ctx, 1000);
    for (int tries = 0; tries < 10; ++tries) {
        setBits(kCsrHwIfConfigReg, kCsrHwIfPrepare);
        for (uint32_t t = 0; t < 150000; t += 200) {
            if (setHwReady()) return 0;
            bus_.delayUs(bus_.ctx, 200);
        }
        bus_.sleepMs(bus_.ctx, 25);
    }
    return -1;
}

void Core::swReset() {
    setBits(kCsrReset, kCsrResetSwReset);
    bus_.sleepMs(bus_.ctx, 5);
}

int Core::apmInit() {
    setBits(kCsrGioChickenBits, kCsrGioChickenL1aNoL0sRx);
    setBits(kCsrDbgHpetMemReg, kCsrDbgHpetMemVal);
    setBits(kCsrHwIfConfigReg, kCsrHwIfHapWakeL1a);
    setBits(kCsrGioReg, kCsrGioL0sDisabled);
    setBits(kCsrGpCntrl, kCsrGpInitDone);
    if (!pollBit(kCsrGpCntrl, kCsrGpMacClockReady, kCsrGpMacClockReady, 25000)) {
        logf("[q8b-ax210] apmInit clock timeout gp=0x%08x\n", read32(kCsrGpCntrl));
        return -2;
    }
    return 0;
}

void Core::apmStop() {
    setBits(kCsrDbgLinkPwrMgmtReg, kCsrDbgLinkPwrMgmtDisabled);
    setBits(kCsrHwIfConfigReg, kCsrHwIfPrepare | kCsrHwIfEnablePme);
    bus_.delayUs(bus_.ctx, 1000);
    clrBits(kCsrDbgLinkPwrMgmtReg, kCsrDbgLinkPwrMgmtDisabled);
    bus_.sleepMs(bus_.ctx, 5);
    setBits(kCsrReset, kCsrResetStopMaster);
    pollBit(kCsrReset, kCsrResetMasterDisabled, kCsrResetMasterDisabled, 1000);
    clrBits(kCsrGpCntrl, kCsrGpInitDone);
}

void Core::confLegacyInt(bool stopped) {
    if (!stopped && nicLock()) {
        writeUmacPrph(kUregChick, kUregChickMsiEnable);
        nicUnlock();
    }
}

void Core::disableInterrupts() {
    intMask_ = 0;
    write32(kCsrIntMask, 0);
    write32(kCsrInt, ~0u);
    write32(kCsrFhIntStatus, ~0u);
}

void Core::enableFwloadInterrupt() {
    intMask_ = kCsrIntBitAlive | kCsrIntBitFhRx;
    write32(kCsrIntMask, intMask_);
}

void Core::enableInterrupts() {
    intMask_ = kCsrIniSetMask;
    write32(kCsrIntMask, intMask_);
}

void Core::setLtr() {
    write32(kCsrLtrLongValAd, kCsrLtrLong250Us);
}

void Core::disableRxDma() {
    if (!nicLock()) return;
    writeUmacPrph(kRfhRxfDmaCfgGen3, 0);
    for (int i = 0; i < 1000; ++i) {
        if (readUmacPrph(kRfhGenStatusGen3) & kRxfDmaIdle) break;
        bus_.delayUs(bus_.ctx, 10);
    }
    nicUnlock();
}

// ---- DMA Ring Setup & Management --------------------------------------------------------

bool Core::allocSteadyDma() {
    const uint32_t cmdRingBytes = kTxRingCount * sizeof(Ax210TfhTfd) + kTxRingCount * kCmdStride;
    const uint32_t dataRingBytes = cmdRingBytes + kTxRingCount * kTxBufStride;
    const uint32_t rxBufBytes = kRxRingCount * kRxBufSize;
    const uint32_t pagingBytes = fw_.pagingCount ? packedAlignedSize(fw_.paging, fw_.pagingCount, 4096) : 0;

    if (!bus_.allocDma(bus_.ctx, kCtrlSize, 16384, &ctrlDma_)) return false;
    if (!bus_.allocDma(bus_.ctx, cmdRingBytes, 16384, &cmdRingDma_)) return false;
    if (!bus_.allocDma(bus_.ctx, dataRingBytes, 16384, &dataRingDma_)) return false;
    if (!bus_.allocDma(bus_.ctx, rxBufBytes, 16384, &rxBufsDma_)) return false;
    if (pagingBytes && !bus_.allocDma(bus_.ctx, pagingBytes, 16384, &pagingDma_)) return false;
    return true;
}

void Core::freeTempBootDma() {
    if (imlDma_.va) { bus_.freeDma(bus_.ctx, &imlDma_); imlDma_ = {}; }
    if (lmacDma_.va) { bus_.freeDma(bus_.ctx, &lmacDma_); lmacDma_ = {}; }
    if (umacDma_.va) { bus_.freeDma(bus_.ctx, &umacDma_); umacDma_ = {}; }
}

void Core::freeAllDma() {
    freeTempBootDma();
    if (pnvmDma_.va) { bus_.freeDma(bus_.ctx, &pnvmDma_); pnvmDma_ = {}; }
    if (pagingDma_.va) { bus_.freeDma(bus_.ctx, &pagingDma_); pagingDma_ = {}; }
    if (rxBufsDma_.va) { bus_.freeDma(bus_.ctx, &rxBufsDma_); rxBufsDma_ = {}; }
    if (dataRingDma_.va) { bus_.freeDma(bus_.ctx, &dataRingDma_); dataRingDma_ = {}; }
    if (cmdRingDma_.va) { bus_.freeDma(bus_.ctx, &cmdRingDma_); cmdRingDma_ = {}; }
    if (ctrlDma_.va) { bus_.freeDma(bus_.ctx, &ctrlDma_); ctrlDma_ = {}; }
}

void Core::resetRings() {
    rxCur_ = 0;
    if (ctrlDma_.va) {
        memset(ctrlDma_.va + kOffRxStat, 0, sizeof(uint16_t));
        memset(ctrlDma_.va + kOffRxUsed, 0, kRxRingCount * sizeof(Ax210RxCompletionDesc));
        memset(ctrlDma_.va + kOffBcTbl0, 0, 2 * kBcTblEntriesGen3 * sizeof(Ax210BcTblEntry));
    }
    memset(txq_, 0, sizeof(txq_));
    if (cmdRingDma_.va) memset(cmdRingDma_.va, 0, kTxRingCount * sizeof(Ax210TfhTfd));
    if (dataRingDma_.va) memset(dataRingDma_.va, 0, kTxRingCount * sizeof(Ax210TfhTfd));
    activeRespSlot_ = -1;
}

void Core::updateRxDesc(uint32_t idx) {
    auto *desc = reinterpret_cast<Ax210RxTransferDesc *>(ctrlDma_.va + kOffRxFree);
    desc[idx].rbid = static_cast<uint16_t>(idx & 0xffffu);
    desc[idx].reserved[0] = desc[idx].reserved[1] = desc[idx].reserved[2] = 0;
    desc[idx].addr = rxBufsDma_.pa + static_cast<uint64_t>(idx) * kRxBufSize;
}

void Core::armAllRxDescs() {
    for (uint32_t i = 0; i < kRxRingCount; ++i) updateRxDesc(i);
    bus_.syncToDevice(bus_.ctx, &ctrlDma_);
}

void Core::updateByteTbl(uint8_t qid, uint16_t slot, uint16_t byteCnt, uint16_t numTbs) {
    const uint32_t filled = static_cast<uint32_t>(offsetof(Ax210TfhTfd, tbs)) +
                            static_cast<uint32_t>(numTbs) * sizeof(Ax210TfhTb);
    const uint16_t chunks = static_cast<uint16_t>(((filled + 63u) / 64u) - 1u);
    auto *tbl = reinterpret_cast<Ax210BcTblEntry *>(
        ctrlDma_.va + (qid == kDqaCmdQueue ? kOffBcTbl0 : kOffBcTbl1));
    tbl[slot].tfd_offset = static_cast<uint16_t>((byteCnt & 0x3fffu) | (static_cast<uint32_t>(chunks) << 14));
    bus_.syncToDevice(bus_.ctx, &ctrlDma_);
}

void Core::clearTxDesc(uint8_t qid, uint16_t slot) {
    DmaBuf &ringDma = (qid == kDqaCmdQueue) ? cmdRingDma_ : dataRingDma_;
    auto *descs = reinterpret_cast<Ax210TfhTfd *>(ringDma.va);
    memset(&descs[slot], 0, sizeof(Ax210TfhTfd));
    descs[slot].num_tbs = 1;
    bus_.syncToDevice(bus_.ctx, &ringDma);
}

// ---- Firmware Boot, PNVM, NVM & MVM Init ------------------------------------------------

int Core::startFwAndWaitAlive() {
    write32(kCsrInt, ~0u);
    disableInterrupts();
    write32(kCsrUcodeDrvGp1Clr, kCsrUcodeSwBitRfkill);
    write32(kCsrUcodeDrvGp1Clr, kCsrUcodeCmdBlocked);
    write32(kCsrInt, ~0u);

    if (apmInit() != 0) return -10;
    write8(kCsrIntCoalescing, kHostIntTimeoutDef);
    setBits(kCsrMacShadowRegCtrl, 0x800fffffu);
    enableFwloadInterrupt();

    const uint32_t lmacBytes = packedAlignedSize(fw_.lmac, fw_.lmacCount, 4096);
    const uint32_t umacBytes = packedAlignedSize(fw_.umac, fw_.umacCount, 4096);
    if (!fw_.imlLen || !lmacBytes || !umacBytes) return -11;

    if (!bus_.allocDma(bus_.ctx, fw_.imlLen, 16384, &imlDma_) ||
        !bus_.allocDma(bus_.ctx, lmacBytes, 16384, &lmacDma_) ||
        !bus_.allocDma(bus_.ctx, umacBytes, 16384, &umacDma_)) {
        freeTempBootDma();
        return -12;
    }
    memcpy(imlDma_.va, fw_.iml, fw_.imlLen);

    auto *scratch = reinterpret_cast<Ax210PrphScratch *>(ctrlDma_.va + kOffPrphScratch);
    memset(scratch, 0, sizeof(*scratch));
    scratch->ctrl_cfg.mac_id = static_cast<uint16_t>(read32(kCsrHwRev));
    scratch->ctrl_cfg.version = 0;
    scratch->ctrl_cfg.size = static_cast<uint16_t>(sizeof(Ax210PrphScratch) / 4);
    scratch->ctrl_cfg.control_flags =
        kPrphScratchRbSize4k | kPrphScratchMtrMode | kPrphScratchMtrFormat256B;
    scratch->ctrl_cfg.free_rbd_addr = ctrlDma_.pa + kOffRxFree;

    if (!packSections(fw_.lmac, fw_.lmacCount, lmacDma_.va, lmacDma_.pa, lmacDma_.len,
                      scratch->dram.lmac_img, 4096) ||
        !packSections(fw_.umac, fw_.umacCount, umacDma_.va, umacDma_.pa, umacDma_.len,
                      scratch->dram.umac_img, 4096)) {
        freeTempBootDma();
        return -13;
    }
    if (fw_.pagingCount &&
        !packSections(fw_.paging, fw_.pagingCount, pagingDma_.va, pagingDma_.pa, pagingDma_.len,
                      scratch->dram.virtual_img, 4096)) {
        freeTempBootDma();
        return -14;
    }

    auto *ctxt = reinterpret_cast<Ax210ContextInfoGen3 *>(ctrlDma_.va + kOffCtxtInfo);
    memset(ctxt, 0, sizeof(*ctxt));
    ctxt->prph_info_base_addr = ctrlDma_.pa + kOffPrphInfo;
    ctxt->prph_scratch_base_addr = ctrlDma_.pa + kOffPrphScratch;
    ctxt->prph_scratch_size = sizeof(Ax210PrphScratch);
    ctxt->cr_head_idx_arr_base_addr = ctrlDma_.pa + kOffRxStat;
    ctxt->tr_tail_idx_arr_base_addr = ctrlDma_.pa + kOffTrTail;
    ctxt->cr_tail_idx_arr_base_addr = ctrlDma_.pa + kOffCrTail;
    ctxt->mtr_base_addr = cmdRingDma_.pa;
    ctxt->mcr_base_addr = ctrlDma_.pa + kOffRxUsed;
    ctxt->mtr_size = kMtrSize128;
    ctxt->mcr_size = kMcrSize256;

    armAllRxDescs();
    bus_.syncToDevice(bus_.ctx, &imlDma_);
    bus_.syncToDevice(bus_.ctx, &lmacDma_);
    bus_.syncToDevice(bus_.ctx, &umacDma_);
    if (pagingDma_.va) bus_.syncToDevice(bus_.ctx, &pagingDma_);
    bus_.syncToDevice(bus_.ctx, &cmdRingDma_);
    bus_.syncToDevice(bus_.ctx, &ctrlDma_);

    if (!bus_.busMaster(bus_.ctx, true)) {
        freeTempBootDma();
        return -15;
    }

    aliveReceived_ = false;
    aliveOk_ = false;
    pnvmComplete_ = false;
    initComplete_ = false;

    const uint64_t ctxtPa = ctrlDma_.pa + kOffCtxtInfo;
    write32(kCsrCtxtInfoAddr, static_cast<uint32_t>(ctxtPa & 0xffffffffu));
    write32(kCsrCtxtInfoAddr + 4, static_cast<uint32_t>(ctxtPa >> 32));
    write32(kCsrImlDataAddr, static_cast<uint32_t>(imlDma_.pa & 0xffffffffu));
    write32(kCsrImlDataAddr + 4, static_cast<uint32_t>(imlDma_.pa >> 32));
    write32(kCsrImlSizeAddr, fw_.imlLen);
    setBits(kCsrCtxtInfoBootCtrl, kCsrAutoFuncBootEna);

    if (!nicLock()) {
        freeTempBootDma();
        return -16;
    }
    setLtr();
    writeUmacPrph(kUregCpuInitRun, 1);
    nicUnlock();

    for (uint32_t ms = 0; ms < 2000 && !aliveReceived_ && !fwDead_; ++ms) {
        pollHardware();
        if (aliveReceived_) break;
        bus_.sleepMs(bus_.ctx, 1);
    }

    freeTempBootDma();
    if (!aliveReceived_ || !aliveOk_) {
        logf("[q8b-ax210] ALIVE failed rx=%u ok=%u int=0x%08x\n",
             unsigned(aliveReceived_), unsigned(aliveOk_), read32(kCsrInt));
        return -17;
    }
    return 0;
}

int Core::loadPnvm() {
    if (!skuId_[0] && !skuId_[1] && !skuId_[2]) return 0;

    if (pnvmData_ && pnvmLen_) {
        PnvmMatch match{};
        if (parsePnvm(pnvmData_, pnvmLen_, skuId_, hwRevType(hwRev_), hwRfIdType(hwRfId_), match)) {
            if (!bus_.allocDma(bus_.ctx, match.totalBytes, 16384, &pnvmDma_)) return -20;
            uint32_t off = 0;
            for (uint32_t i = 0; i < match.count; ++i) {
                memcpy(pnvmDma_.va + off, match.sections[i], match.lengths[i]);
                off += match.lengths[i];
            }
            bus_.syncToDevice(bus_.ctx, &pnvmDma_);
            auto *scratch = reinterpret_cast<Ax210PrphScratch *>(ctrlDma_.va + kOffPrphScratch);
            scratch->ctrl_cfg.pnvm_base_addr = pnvmDma_.pa;
            scratch->ctrl_cfg.pnvm_size = match.totalBytes;
            bus_.syncToDevice(bus_.ctx, &ctrlDma_);
            pnvmVer_ = match.version;
            logf("[q8b-ax210] pnvm match ver=0x%08x bytes=%u\n", pnvmVer_, match.totalBytes);
        } else {
            logf("[q8b-ax210] pnvm no SKU match (%08x:%08x:%08x rev=0x%x rf=0x%x), proceeding without\n",
                 skuId_[0], skuId_[1], skuId_[2], hwRevType(hwRev_), hwRfIdType(hwRfId_));
        }
    }

    if (!nicLock()) return -21;
    writeUmacPrph(kUregDoorbellToIsr6, kUregDoorbellToIsr6Pnvm);
    nicUnlock();

    for (uint32_t ms = 0; ms < 2000 && !pnvmComplete_ && !fwDead_; ++ms) {
        pollHardware();
        if (pnvmComplete_) break;
        bus_.sleepMs(bus_.ctx, 1);
    }
    if (!pnvmComplete_) {
        logf("[q8b-ax210] PNVM_INIT_COMPLETE timeout\n");
        return -22;
    }
    return 0;
}

int Core::runInitUcode() {
    Ax210InitExtendedCfgCmd initCfg{kInitNvm};
    int rc = sendCmdPdu(cmdId(kCmdInitExtendedCfg, kGrpSystem), &initCfg, sizeof(initCfg));
    if (rc) return -25;

    Ax210NvmAccessCompleteCmd nvmDone{0};
    rc = sendCmdPdu(cmdId(kCmdNvmAccessComplete, kGrpRegNvm), &nvmDone, sizeof(nvmDone));
    if (rc) return -26;

    for (uint32_t ms = 0; ms < 2000 && !initComplete_ && !fwDead_; ++ms) {
        pollHardware();
        if (initComplete_) break;
        bus_.sleepMs(bus_.ctx, 1);
    }
    if (!initComplete_) {
        logf("[q8b-ax210] INIT_COMPLETE timeout\n");
        return -27;
    }
    return 0;
}

void Core::readMacFromCsr(uint8_t out[6]) {
    memset(out, 0, 6);
    if (!nicLock()) return;
    uint32_t m0 = read32(kCsrMacAddr0Strap);
    uint32_t m1 = read32(kCsrMacAddr1Strap);
    flipHwAddr(m0, m1, out);
    if (!validMac(out)) {
        m0 = read32(kCsrMacAddr0Otp);
        m1 = read32(kCsrMacAddr1Otp);
        flipHwAddr(m0, m1, out);
    }
    nicUnlock();
}

void Core::initChannelMap(const uint32_t *profile, uint32_t count) {
    nRegChans_ = 0;
    nReg2g_ = 0;
    const uint32_t limit = count < (kNum2gChannels + kNum5gChannels) ? count : (kNum2gChannels + kNum5gChannels);
    for (uint32_t i = 0; i < limit && nRegChans_ < 64; ++i) {
        const uint32_t fl = profile[i];
        if (!(fl & kNvmChanValid)) continue;
        const bool is2g = i < kNum2gChannels;
        if (is2g && !sku2g_) continue;
        if (!is2g && !sku5g_) continue;
        const uint8_t ch = kNvmChannelsUhb[i];
        if (is2g) {
            if (ch < 1 || ch > 13) continue; // Keep Apple80211-safe channels 1..13
        } else {
            if (!validApple5gChan(ch)) continue;
        }
        RegChan rc{};
        rc.band = is2g ? MTK_CHAN_2G : MTK_CHAN_5G;
        rc.ch = ch;
        rc.flags = 0;
        if (!(fl & kNvmChanActive) || (fl & kNvmChanRadar) || (fl & kNvmChanDfs))
            rc.flags |= MTK_CHAN_F_PASSIVE;
        if (!is2g && ((fl & kNvmChanRadar) || (fl & kNvmChanDfs)))
            rc.flags |= MTK_CHAN_F_DFS;
        rc.allow40 = (fl & kNvmChan40Mhz) != 0;
        rc.allow80 = !is2g && (fl & kNvmChan80Mhz) != 0;
        regChans_[nRegChans_++] = rc;
        if (is2g) ++nReg2g_;
    }
}

int Core::nvmGet() {
    Ax210NvmGetInfoCmd req{0};
    uint32_t rlen = 0;
    int rc = sendCmd(cmdId(kCmdNvmGetInfo, kGrpRegNvm), &req, sizeof(req), true,
                     scratch_->cmdRespBuf, sizeof(scratch_->cmdRespBuf), &rlen);
    if (rc) return -30;
    if (rlen < sizeof(Ax210RxPacket) + sizeof(Ax210NvmGetInfoRsp)) return -31;

    readMacFromCsr(hwMac_);
    if (!validMac(hwMac_)) {
        logf("[q8b-ax210] invalid CSR MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
             hwMac_[0], hwMac_[1], hwMac_[2], hwMac_[3], hwMac_[4], hwMac_[5]);
        return -32;
    }
    memcpy(mac_, hasOverrideMac_ ? overrideMac_ : hwMac_, 6);

    Ax210NvmGetInfoRsp rsp{};
    memcpy(&rsp, scratch_->cmdRespBuf + sizeof(Ax210RxPacket), sizeof(rsp));
    sku2g_ = (rsp.mac_sku_flags & kNvmSkuBand24) != 0;
    sku5g_ = (rsp.mac_sku_flags & kNvmSkuBand52) != 0;
    sku11n_ = (rsp.mac_sku_flags & kNvmSku11n) != 0;
    sku11ac_ = (rsp.mac_sku_flags & kNvmSku11ac) != 0;
    sku11ax_ = (rsp.mac_sku_flags & kNvmSku11ax) != 0;
    skuMimoDisable_ = (rsp.mac_sku_flags & kNvmSkuMimoDisable) != 0;
    validTxAnt_ = static_cast<uint8_t>(rsp.tx_chains ? rsp.tx_chains : fw_.validTxAnt());
    validRxAnt_ = static_cast<uint8_t>(rsp.rx_chains ? rsp.rx_chains : fw_.validRxAnt());
    if (!validTxAnt_) validTxAnt_ = 0x3;
    if (!validRxAnt_) validRxAnt_ = 0x3;
    larEnabled_ = rsp.lar_enabled != 0 && fw_.hasCapa(kCapaLarSupport);
    initChannelMap(rsp.channel_profile, kNumChannels);

    logf("[q8b-ax210] nvm mac=%02x:%02x:%02x:%02x:%02x:%02x chans=%u(2g=%u) lar=%u ant=%x/%x\n",
         hwMac_[0], hwMac_[1], hwMac_[2], hwMac_[3], hwMac_[4], hwMac_[5],
         nRegChans_, nReg2g_, unsigned(larEnabled_), validTxAnt_, validRxAnt_);
    return nRegChans_ > 0 ? 0 : -33;
}

int Core::sendMccUpdate(const char alpha2[2]) {
    Ax210MccUpdateCmd cmd{};
    cmd.mcc = static_cast<uint16_t>((static_cast<uint16_t>(static_cast<uint8_t>(alpha2[0])) << 8) |
                                    static_cast<uint8_t>(alpha2[1]));
    cmd.source_id = (fw_.hasApi(kApiWifiMccUpdate) || fw_.hasCapa(kCapaLarMultiMcc))
                        ? kMccSourceGetCurrent
                        : kMccSourceOldFw;
    uint32_t rlen = 0;
    int rc = sendCmd(cmdId(kCmdMccUpdate, kGrpLegacy), &cmd, sizeof(cmd), true,
                     scratch_->cmdRespBuf, sizeof(scratch_->cmdRespBuf), &rlen);
    if (rc) return rc;
    const uint32_t payLen = rlen > sizeof(Ax210RxPacket) ? (rlen - sizeof(Ax210RxPacket)) : 0;
    if (payLen < sizeof(Ax210MccUpdateRespV4)) return -34;
    Ax210MccUpdateRespV4 hdr{};
    memcpy(&hdr, scratch_->cmdRespBuf + sizeof(Ax210RxPacket), sizeof(hdr));
    if (hdr.n_channels > 0 &&
        payLen >= sizeof(Ax210MccUpdateRespV4) + hdr.n_channels * sizeof(uint32_t)) {
        uint32_t chans[kNumChannels]{};
        const uint32_t n = hdr.n_channels < kNumChannels ? hdr.n_channels : kNumChannels;
        memcpy(chans, scratch_->cmdRespBuf + sizeof(Ax210RxPacket) + sizeof(Ax210MccUpdateRespV4),
               n * sizeof(uint32_t));
        initChannelMap(chans, n);
        if (hdr.mcc) {
            const char c0 = static_cast<char>((hdr.mcc >> 8) & 0xffu);
            const char c1 = static_cast<char>(hdr.mcc & 0xffu);
            if (c0 >= 'A' && c0 <= 'Z' && c1 >= 'A' && c1 <= 'Z') {
                country_[0] = c0;
                country_[1] = c1;
                country_[2] = 0;
            }
        }
    }
    return 0;
}

int Core::initMvm() {
    if (!nicLock()) return -40;
    int rc = 0;
    do {
        Ax210TxAntCfgCmd ant{validTxAnt_};
        if ((rc = sendCmdPdu(cmdId(kCmdTxAntCfg, kGrpLegacy), &ant, sizeof(ant)))) { rc = -41; break; }

        Ax210BtCoexCmd bt{kBtCoexWifi, 0};
        if ((rc = sendCmdPdu(cmdId(kCmdBtConfig, kGrpLegacy), &bt, sizeof(bt)))) { rc = -42; break; }

        Ax210SocConfigCmd soc{kSocConfigDiscrete, 0};
        if ((rc = sendCmdPdu(cmdId(kCmdSocConfig, kGrpSystem), &soc, sizeof(soc)))) { rc = -43; break; }

        if (fw_.hasCapa(kCapaCtKillByFw)) {
            Ax210TempReportThsCmd ths{};
            if ((rc = sendCmdPdu(cmdId(kCmdTempReportThs, kGrpPhyOps), &ths, sizeof(ths)))) { rc = -44; break; }
        }

        if ((rc = sendPowerTables(false))) { rc = -45; break; }

        if (larEnabled_) {
            if ((rc = sendMccUpdate("ZZ"))) { rc = -46; break; }
        }

        Ax210ScanConfig scfg{};
        const uint8_t sver = fw_.cmdVer(kGrpLong, kCmdScanCfg);
        if (sver == kFwCmdVerUnknown || sver < 5) scfg.bcast_sta_id = 0xff;
        scfg.tx_chains = validTxAnt_;
        scfg.rx_chains = validRxAnt_;
        if ((rc = sendCmdPdu(cmdId(kCmdScanCfg, kGrpLong), &scfg, sizeof(scfg)))) { rc = -47; break; }

        Ax210BeaconFilterCmd bf{};
        if ((rc = sendCmdPdu(cmdId(kCmdBeaconFilter, kGrpLegacy), &bf, sizeof(bf)))) { rc = -48; break; }
    } while (false);
    nicUnlock();
    return rc;
}

int Core::bringUp() {
    if (!bss_ || !scratch_) return -1;
    if (!parseUcode(ucodeData_, ucodeLen_, fw_)) {
        logf("[q8b-ax210] ucode parse failed len=%zu\n", ucodeLen_);
        return -1;
    }
    if (prepareCardHw() != 0) {
        logf("[q8b-ax210] prepareCardHw timeout\n");
        return -2;
    }
    hwRevRaw_ = read32(kCsrHwRev);
    hwRfId_ = read32(kCsrHwRfId);
    hwRev_ = (hwRevRaw_ & 0xfff0u) | (static_cast<uint32_t>(hwRevStep(hwRevRaw_ << 2)) << 2);
    logf("[q8b-ax210] hw_rev=0x%08x(raw=0x%08x) rf_id=0x%08x fw=%s\n",
         hwRev_, hwRevRaw_, hwRfId_, fw_.version);
    if (hwRevRaw_ == 0xffffffffu || hwRevType(hwRev_) != kHwRevTypeTy) {
        logf("[q8b-ax210] unexpected hw_rev type 0x%04x\n", hwRevType(hwRev_));
        return -3;
    }

    swReset();
    if (apmInit() != 0) return -4;
    confLegacyInt(false);

    if (!allocSteadyDma()) {
        freeAllDma();
        return -5;
    }
    resetRings();

    int rc = startFwAndWaitAlive();
    if (rc) { stop("alive fail"); return rc; }

    rc = loadPnvm();
    if (rc) { stop("pnvm fail"); return rc; }

    enableInterrupts();
    const uint8_t txNotifVer = fw_.notifVer(kGrpLong, kCmdTx);
    rateV2_ = (txNotifVer == kFwCmdVerUnknown || txNotifVer > 6);

    rc = runInitUcode();
    if (rc) { stop("init ucode fail"); return rc; }

    rc = nvmGet();
    if (rc) { stop("nvm fail"); return rc; }

    rc = initMvm();
    if (rc) { stop("mvm init fail"); return rc; }

    ready_ = true;
    quiesced_ = false;
    fwDead_ = false;
    scanWanted_ = true;
    logf("[q8b-ax210] ready fw=%s chans=%u\n", fw_.version, nRegChans_);
    return 0;
}

bool Core::stop(const char *why) {
    if (quiesced_) return true;
    logf("[q8b-ax210] stop: %s\n", why ? why : "shutdown");
    ready_ = false;

    if (joinState_ && !fwDead_) joinTeardown(linkUp_, 3);
    secReset();
    mtk_zero(wantPmk_, sizeof(wantPmk_));
    mtk_zero(eapolQ_, sizeof(eapolQ_));

    fwDead_ = true;
    disableInterrupts();
    disableRxDma();
    resetRings();
    clrBits(kCsrGpCntrl, kCsrGpMacAccessReq);
    nicLocks_ = 0;
    apmStop();
    swReset();
    confLegacyInt(true);
    disableInterrupts();
    const bool masterOff = bus_.busMaster(bus_.ctx, false);
    if (!masterOff) {
        logf("[q8b-ax210] busMaster(false) failed, retaining DMA\n");
        return false;
    }
    freeAllDma();
    quiesced_ = true;
    return true;
}

// ---- Host Command Transport -------------------------------------------------------------

int Core::sendCmd(uint32_t id, const void *payload, uint16_t len, bool wantResp,
                  uint8_t *respOut, uint32_t respCap, uint32_t *respLen, uint32_t timeoutMs) {
    if (respLen) *respLen = 0;
    if (inRxDispatch_ || fwDead_) { ++cmdFails_; return -1; }
    if (len > kMaxCmdPayloadSize) { ++cmdFails_; return -2; }

    TxRingState &ring = txq_[kDqaCmdQueue];
    if (ring.queued >= kTxRingCount - 2) { ++cmdFails_; return -3; }

    const uint16_t idx = ring.cur;
    uint8_t op = static_cast<uint8_t>(id & 0xffu);
    uint8_t grp = static_cast<uint8_t>((id >> 8) & 0xffu);
    uint8_t ver = static_cast<uint8_t>((id >> 16) & 0xffu);

    const bool isNarrow = (grp == kGrpLegacy);
    if (isNarrow) grp = kGrpLong;

    const uint32_t hdrLen = sizeof(Ax210CmdHdrWide);
    const uint32_t totLen = hdrLen + len;
    const bool useLarge = (len > sizeof(Ax210DeviceCmd::data_wide));

    uint8_t *cmdVa = nullptr;
    uint64_t cmdPa = 0;
    if (useLarge) {
        cmdVa = ctrlDma_.va + kOffCmdLarge;
        cmdPa = ctrlDma_.pa + kOffCmdLarge;
    } else {
        const uint32_t off = kTxRingCount * sizeof(Ax210TfhTfd) + idx * kCmdStride;
        cmdVa = cmdRingDma_.va + off;
        cmdPa = cmdRingDma_.pa + off;
    }

    memset(cmdVa, 0, totLen);
    auto *hdr = reinterpret_cast<Ax210CmdHdrWide *>(cmdVa);
    hdr->opcode = op;
    hdr->group_id = grp;
    hdr->idx = static_cast<uint8_t>(idx);
    hdr->qid = kDqaCmdQueue;
    hdr->length = len;
    hdr->reserved = 0;
    hdr->version = ver;
    if (len && payload) memcpy(cmdVa + hdrLen, payload, len);

    auto *desc = reinterpret_cast<Ax210TfhTfd *>(cmdRingDma_.va) + idx;
    memset(desc, 0, sizeof(*desc));
    const uint16_t firstLen = static_cast<uint16_t>(totLen < kFirstTbSize ? totLen : kFirstTbSize);
    desc->tbs[0].tb_len = firstLen;
    desc->tbs[0].addr = cmdPa;
    if (totLen > kFirstTbSize) {
        desc->tbs[1].tb_len = static_cast<uint16_t>(totLen - kFirstTbSize);
        desc->tbs[1].addr = cmdPa + kFirstTbSize;
        desc->num_tbs = 2;
    } else {
        desc->num_tbs = 1;
    }

    ring.cmdPending[idx] = true;
    ring.cmdDone[idx] = false;
    ring.cmdFailed[idx] = false;
    ring.cmdIsNarrow[idx] = isNarrow;
    activeRespSlot_ = wantResp ? static_cast<int32_t>(idx) : -1;
    cmdRespLen_ = 0;

    if (useLarge) bus_.syncToDevice(bus_.ctx, &ctrlDma_);
    bus_.syncToDevice(bus_.ctx, &cmdRingDma_);

    ++ring.queued;
    ring.cur = static_cast<uint16_t>((ring.cur + 1) % kTxRingCount);
    ring.curHw = static_cast<uint16_t>((ring.curHw + 1) % kMaxTfdQueueSizeGen3);
    write32(kHbusTargWrptr, (static_cast<uint32_t>(kDqaCmdQueue) << 16) | ring.curHw);

    for (uint32_t ms = 0; ms < timeoutMs; ++ms) {
        pollHardware();
        if (ring.cmdDone[idx] || fwDead_) break;
        bus_.sleepMs(bus_.ctx, 1);
    }

    const bool done = ring.cmdDone[idx];
    const bool failed = ring.cmdFailed[idx];
    ring.cmdPending[idx] = false;
    activeRespSlot_ = -1;

    if (!done) {
        ++cmdFails_;
        if (++cmdTimeouts_ >= kCmdDeadAfter) {
            fwDead_ = true;
            logf("[q8b-ax210] fw unresponsive after cmd %02x:%02x\n", grp, op);
        }
        return -4;
    }
    cmdTimeouts_ = 0;
    if (failed) {
        ++cmdFails_;
        logf("[q8b-ax210] cmd %02x:%02x failed flag\n", grp, op);
        return -5;
    }
    if (wantResp) {
        if (!cmdRespLen_) { ++cmdFails_; return -6; }
        if (respOut && respCap) {
            const uint32_t n = cmdRespLen_ < respCap ? cmdRespLen_ : respCap;
            if (respOut != scratch_->cmdRespBuf) memcpy(respOut, scratch_->cmdRespBuf, n);
            if (respLen) *respLen = n;
        }
    }
    return 0;
}

int Core::sendCmdPdu(uint32_t id, const void *payload, uint16_t len) {
    return sendCmd(id, payload, len, false, nullptr, 0, nullptr);
}

int Core::sendCmdStatus(uint32_t id, const void *payload, uint16_t len, uint32_t *statusOut) {
    uint32_t rlen = 0;
    int rc = sendCmd(id, payload, len, true, scratch_->cmdRespBuf, sizeof(scratch_->cmdRespBuf), &rlen);
    if (rc) return rc;
    if (rlen < sizeof(Ax210RxPacket) + sizeof(Ax210CmdResponse)) return -6;
    if (statusOut) *statusOut = le32(scratch_->cmdRespBuf + sizeof(Ax210RxPacket));
    return 0;
}

// ---- Hardware Polling & RX Dispatch -----------------------------------------------------

void Core::pollHardware() {
    if (quiesced_ || !ctrlDma_.va) return;
    const uint32_t r1 = read32(kCsrInt);
    if (r1 == 0xffffffffu || (r1 & 0xfffffff0u) == 0xa5a5a5a0u) return;
    const uint32_t r2 = read32(kCsrFhIntStatus);

    if (r1) write32(kCsrInt, r1 | ~intMask_);
    if (r1 & kCsrIntBitAlive) {
        armAllRxDescs();
        write32(kRfhQ0FrbdcbWidxTrg, 8);
    }
    if (r1 & (kCsrIntBitSwErr | kCsrIntBitHwErr)) {
        logf("[q8b-ax210] fatal hw/sw irq=0x%08x fh=0x%08x\n", r1, r2);
        fwDead_ = true;
        return;
    }
    if (r1 & kCsrIntBitFhTx) write32(kCsrFhIntStatus, kCsrFhIntTxMask);
    if ((r1 & (kCsrIntBitFhRx | kCsrIntBitSwRx | kCsrIntBitRxPeriodic)) || (r2 & kCsrFhIntRxMask)) {
        write32(kCsrFhIntStatus, kCsrFhIntRxMask);
        write8(kCsrIntPeriodicReg, kCsrIntPeriodicDis);
    }
    drainRxRing();
}

void Core::drainRxRing() {
    bus_.syncFromDevice(bus_.ctx, &ctrlDma_);
    const uint16_t rawStat = *reinterpret_cast<const volatile uint16_t *>(ctrlDma_.va + kOffRxStat);
    const uint16_t hw = static_cast<uint16_t>((rawStat & 0xfffu) & (kRxRingCount - 1));
    if (rxCur_ == hw) return;

    bus_.syncFromDevice(bus_.ctx, &rxBufsDma_);
    const bool wasIn = inRxDispatch_;
    inRxDispatch_ = true;
    uint32_t processed = 0;
    while (rxCur_ != hw && processed < kRxRingCount) {
        const uint16_t slot = rxCur_;
        const uint8_t *buf = rxBufsDma_.va + static_cast<uint32_t>(slot) * kRxBufSize;
        handleRxPacket(buf, kRxBufSize);
        updateRxDesc(slot);
        rxCur_ = static_cast<uint16_t>((rxCur_ + 1) % kRxRingCount);
        ++processed;
    }
    inRxDispatch_ = wasIn;

    bus_.syncToDevice(bus_.ctx, &ctrlDma_);
    const uint16_t widx = (hw == 0) ? static_cast<uint16_t>(kRxRingCount - 1) : static_cast<uint16_t>(hw - 1);
    write32(kRfhQ0FrbdcbWidxTrg, widx & ~7u);
}

void Core::handleRxPacket(const uint8_t *buf, uint32_t bufLen) {
    if (bufLen < sizeof(Ax210RxPacket)) return;
    const auto *pkt = reinterpret_cast<const Ax210RxPacket *>(buf);
    if (pkt->len_n_flags == kFhRscsrFrameInvalid) return;

    const uint8_t rawQid = pkt->hdr.qid;
    const uint8_t qid = rawQid & 0x7fu;
    const uint8_t idx = pkt->hdr.idx;
    const bool isNotif = (rawQid & 0x80u) != 0;
    const uint8_t flags = pkt->hdr.flags;
    const uint8_t grp = flags & static_cast<uint8_t>(~kCmdFailedMsk);
    const uint8_t op = pkt->hdr.code;
    if (qid == 0 && idx == 0 && grp == 0 && op == 0) return;

    const uint32_t pktFieldLen = pkt->len_n_flags & kFhRscsrFrameSizeMsk;
    const uint32_t totalLen = sizeof(pkt->len_n_flags) + pktFieldLen;
    if (totalLen < sizeof(Ax210RxPacket) || totalLen > bufLen) return;
    const uint32_t payLen = pktFieldLen - sizeof(Ax210CmdHdr);
    const uint8_t *pay = pkt->data;

    ++rxEvents_;

    // Direct response to a synchronous host command on queue 0.
    if (!isNotif && qid == kDqaCmdQueue && idx < kTxRingCount) {
        TxRingState &cmdRing = txq_[kDqaCmdQueue];
        if (cmdRing.cmdPending[idx]) {
            const bool failed = (flags & kCmdFailedMsk) != 0;
            if (!failed && activeRespSlot_ == idx && totalLen <= sizeof(scratch_->cmdRespBuf)) {
                memcpy(scratch_->cmdRespBuf, buf, totalLen);
                cmdRespLen_ = totalLen;
            }
            cmdRing.cmdFailed[idx] = failed;
            cmdRing.cmdDone[idx] = true;
            if (cmdRing.queued) --cmdRing.queued;
            return;
        }
    }

    const uint16_t code = wideId(grp, op);
    switch (code) {
    case wideId(kGrpLegacy, kCmdAlive):
    case wideId(kGrpLong, kCmdAlive):
        handleAlive(pay, payLen);
        break;
    case wideId(kGrpRegNvm, kCmdPnvmInitComplete):
        pnvmComplete_ = true;
        break;
    case wideId(kGrpLegacy, kCmdInitCompleteNotif):
    case wideId(kGrpLong, kCmdInitCompleteNotif):
        initComplete_ = true;
        break;
    case wideId(kGrpLegacy, kCmdReplyRxMpdu):
    case wideId(kGrpLong, kCmdReplyRxMpdu):
        handleRxMpdu(pay, payLen);
        break;
    case wideId(kGrpLegacy, kCmdTx):
    case wideId(kGrpLong, kCmdTx):
        handleTxResp(pkt, totalLen);
        break;
    case wideId(kGrpLegacy, kCmdScanCompleteUmac):
    case wideId(kGrpLong, kCmdScanCompleteUmac):
    case wideId(kGrpLegacy, kCmdScanIterCompleteUmac):
    case wideId(kGrpLong, kCmdScanIterCompleteUmac):
        scanDoneFlag_ = true;
        break;
    case wideId(kGrpDataPath, kCmdTlcMngUpdateNotif):
        handleTlcUpdate(pay, payLen);
        break;
    case wideId(kGrpMacConf, kCmdSessionProtectionNotif):
        if (payLen >= sizeof(Ax210SessionProtNotif)) {
            Ax210SessionProtNotif n{};
            memcpy(&n, pay, sizeof(n));
            if (n.status == 1 && n.start == 0 && n.conf_id == kSessionProtectConfAssoc)
                teActive_ = false;
        }
        break;
    case wideId(kGrpLegacy, kCmdMissedBeaconsNotif):
    case wideId(kGrpLong, kCmdMissedBeaconsNotif):
        if (linkUp_ && payLen >= sizeof(Ax210MissedBeaconsNotif)) {
            Ax210MissedBeaconsNotif n{};
            memcpy(&n, pay, sizeof(n));
            if (n.consec_missed_beacons_since_last_rx > 20) deauthPending_ = true;
        }
        break;
    case wideId(kGrpLegacy, kCmdReplyError):
    case wideId(kGrpLong, kCmdReplyError):
        if (payLen >= sizeof(Ax210ErrorResp)) {
            Ax210ErrorResp e{};
            memcpy(&e, pay, sizeof(e));
            logf("[q8b-ax210] fw REPLY_ERROR type=0x%x cmd=0x%02x\n", e.error_type, e.cmd_id);
        }
        break;
    default:
        break;
    }
}

void Core::handleAlive(const uint8_t *payload, uint32_t len) {
    aliveOk_ = false;
    if (len >= sizeof(Ax210AliveRespV6)) {
        Ax210AliveRespV6 r{};
        memcpy(&r, payload, sizeof(r));
        skuId_[0] = r.sku_id[0];
        skuId_[1] = r.sku_id[1];
        skuId_[2] = r.sku_id[2];
        aliveOk_ = (r.status == kAliveStatusOk);
        logf("[q8b-ax210] ALIVE status=0x%04x sku=%08x:%08x:%08x\n",
             r.status, skuId_[0], skuId_[1], skuId_[2]);
    } else if (len >= 4) {
        const uint16_t st = le16(payload);
        aliveOk_ = (st == kAliveStatusOk);
        logf("[q8b-ax210] ALIVE short len=%u status=0x%04x\n", len, st);
    }
    aliveReceived_ = true;
}

void Core::handleTxResp(const Ax210RxPacket *pkt, uint32_t pktLen) {
    const uint8_t qid = pkt->hdr.qid & 0x7fu;
    if (qid != kDqaDataQueue) return;
    if (pktLen < sizeof(Ax210RxPacket) + sizeof(Ax210TxResp) + sizeof(uint32_t)) return;
    Ax210TxResp resp{};
    memcpy(&resp, pkt->data, sizeof(resp));
    if (resp.frame_count != 1) return;

    const uint16_t st = resp.status.status & kTxStatusMsk;
    if (st != kTxStatusSuccess && st != kTxStatusDirectDone) ++txFailed_;

    const uint32_t ssnOff = sizeof(Ax210TxResp);
    const uint32_t ssn = le32(pkt->data + ssnOff);
    if (ssn >= kMaxTfdQueueSizeGen3) return;

    TxRingState &ring = txq_[kDqaDataQueue];
    uint32_t guard = 0;
    while (ring.tailHw != static_cast<uint16_t>(ssn) && guard++ < kTxRingCount) {
        const uint16_t slot = ring.tail;
        if (ring.busy[slot]) {
            clearTxDesc(kDqaDataQueue, slot);
            updateByteTbl(kDqaDataQueue, slot, 0, 0);
            ring.busy[slot] = false;
            if (ring.queued) --ring.queued;
            ++txFreed_;
            if (eapolSlot_ == slot) eapolSlot_ = -1;
        }
        ring.tail = static_cast<uint16_t>((ring.tail + 1) % kTxRingCount);
        ring.tailHw = static_cast<uint16_t>((ring.tailHw + 1) % kMaxTfdQueueSizeGen3);
    }
}

void Core::handleTlcUpdate(const uint8_t *payload, uint32_t len) {
    if (len < sizeof(Ax210TlcUpdateNotif)) return;
    Ax210TlcUpdateNotif n{};
    memcpy(&n, payload, sizeof(n));
    if (n.sta_id != kStationId || !(n.flags & kTlcNotifFlagRate)) return;
    const uint32_t r = n.rate;
    const uint32_t mod = r & kRateModTypeMsk;
    uint16_t bwMhz = 20;
    switch ((r & kRateBwMsk) >> kRateBwPos) {
    case 1: bwMhz = 40; break;
    case 2: bwMhz = 80; break;
    case 3: bwMhz = 160; break;
    default: bwMhz = 20; break;
    }
    const bool sgi = (r & kRateSgiMsk) != 0;
    if (mod == kRateVhtMsk) {
        rateInfo_.phy = MTK_PHY_VHT;
        rateInfo_.mcs = static_cast<uint8_t>(r & 0x0fu);
        rateInfo_.nss = static_cast<uint8_t>(((r & kRateNssMsk) >> kRateNssPos) + 1);
    } else if (mod == kRateHtMsk) {
        rateInfo_.phy = MTK_PHY_HT;
        rateInfo_.mcs = static_cast<uint8_t>(r & 0x07u);
        rateInfo_.nss = static_cast<uint8_t>(((r & kRateNssMsk) >> kRateNssPos) + 1);
    } else {
        rateInfo_.phy = MTK_PHY_LEGACY;
        rateInfo_.mcs = static_cast<uint8_t>(r & 0x07u);
        rateInfo_.nss = 1;
    }
    rateInfo_.bw_mhz = bwMhz;
    rateInfo_.short_gi = sgi ? 1 : 0;
    rateInfo_.from_txs = 1;
    rateInfo_.tx_kbps = estimateKbps(rateInfo_.phy, rateInfo_.mcs, rateInfo_.nss, bwMhz, sgi);
    if (rateInfo_.tx_kbps > rateInfo_.max_kbps) rateInfo_.max_kbps = rateInfo_.tx_kbps;
}

void Core::handleRxMpdu(const uint8_t *payload, uint32_t payloadLen) {
    if (payloadLen < sizeof(Ax210RxMpduDesc)) return;
    Ax210RxMpduDesc desc{};
    memcpy(&desc, payload, sizeof(desc));

    if (!(desc.status & kRxStatusCrcOk) || !(desc.status & kRxStatusOverrunOk)) return;
    uint32_t mpduLen = desc.mpdu_len;
    if (mpduLen < 16 || mpduLen > payloadLen - sizeof(desc) || mpduLen > sizeof(scratch_->rxWorkBuf)) return;

    uint8_t *rxBuf = scratch_->rxWorkBuf;
    memcpy(rxBuf, payload + sizeof(desc), mpduLen);

    // Strip hardware 2-byte alignment padding after MAC header (+ 8-byte CCMP IV if CCM).
    if (desc.mac_flags2 & kRxMflg2Pad) {
        uint32_t padOff = frameHdrLen(rxBuf);
        if ((desc.status & kRxStatusSecMsk) == kRxStatusSecCcm) padOff += 8;
        if (padOff + 2 > mpduLen) return;
        memmove(rxBuf + padOff, rxBuf + padOff + 2, mpduLen - padOff - 2);
        mpduLen -= 2;
    }
    if (mpduLen < 24) return;

    // Clear A-MSDU present bit on hardware-deaggregated subframes.
    const uint8_t type = rxBuf[0] & 0x0cu;
    const uint8_t subtype = (rxBuf[0] >> 4) & 0x0fu;
    if ((desc.mac_flags2 & kRxMflg2Amsdu) && type == 0x08 && (subtype & 0x08u)) {
        const uint32_t qosOff = ((rxBuf[1] & 0x03u) == 0x03u) ? 30 : 24;
        if (qosOff + 2 <= mpduLen) rxBuf[qosOff] &= static_cast<uint8_t>(~0x80u);
    }

    int eA = desc.v3.energy_a ? -static_cast<int>(desc.v3.energy_a) : -256;
    int eB = desc.v3.energy_b ? -static_cast<int>(desc.v3.energy_b) : -256;
    int best = eA > eB ? eA : eB;
    int8_t rssi = (best < -127) ? -127 : (best > 0 ? 0 : static_cast<int8_t>(best));

    if (type == 0x00) { // Management
        if (subtype == 0x08 || subtype == 0x05) { // Beacon or Probe Response
            const uint64_t tsf = static_cast<uint64_t>(desc.v3.tsf_on_air_rise0) |
                                 (static_cast<uint64_t>(desc.v3.tsf_on_air_rise1) << 32);
            handleBeaconOrProbe(rxBuf, mpduLen, rssi, desc.v3.channel,
                                desc.v3.gp2_on_air_rise, tsf);
        } else {
            handleMgmtFrame(rxBuf, mpduLen);
        }
    } else if (type == 0x08) { // Data
        if (!(subtype & 0x04u)) handleDataFrame(rxBuf, mpduLen, desc);
    }
}

void Core::handleBeaconOrProbe(const uint8_t *f, uint32_t flen, int8_t rssi, uint8_t rxChan,
                               uint32_t gp2, uint64_t tsf) {
    if (flen < 36) return;
    if ((f[10] & 1u) || memcmp(f + 10, f + 16, 6) != 0) return;

    constexpr uint8_t hiddenSsid[32] = {};
    char ssid[33] = {};
    uint8_t ssidLen = 0;
    uint8_t ch = 0;
    uint8_t dtimCount = 0, dtimPeriod = 1;
    const uint8_t *ie = f + 36, *end = f + flen;
    while (ie + 2 <= end && ie + 2 + ie[1] <= end) {
        if (ie[0] == 0 && ie[1] <= sizeof(hiddenSsid) && memcmp(ie + 2, hiddenSsid, ie[1]) != 0) {
            memcpy(ssid, ie + 2, ie[1]);
            ssidLen = ie[1];
            ssid[ssidLen] = 0;
        } else if (ie[0] == 3 && ie[1] >= 1) {
            ch = ie[2];
        } else if (ie[0] == 61 && ie[1] >= 1 && !ch) {
            ch = ie[2];
        } else if (ie[0] == 5 && ie[1] >= 2) {
            dtimCount = ie[2];
            dtimPeriod = ie[3] ? ie[3] : 1;
        }
        ie += 2 + ie[1];
    }
    if (!ch) ch = rxChan;
    ++rxBeacons_;
    bssNote(f, flen, ssid, ssidLen, ch, rssi, gp2, tsf);

    if (joinState_ && memcmp(f + 16, tgtBssid_, 6) == 0) {
        if (rssi != -127) tgtRssi_ = rssi;
        tgtGp2_ = gp2;
        tgtTsf_ = tsf ? tsf : le64(f + 24);
        tgtDtimCount_ = dtimCount;
        tgtDtimPeriod_ = dtimPeriod;
    }
}

void Core::handleMgmtFrame(const uint8_t *f, uint32_t flen) {
    if (!joinState_ || flen < 26) return;
    if (memcmp(f + 4, mac_, 6) != 0 && memcmp(f + 4, kBroadcastMac, 6) != 0) return;
    if (memcmp(f + 16, tgtBssid_, 6) != 0) return;

    const uint8_t subtype = (f[0] >> 4) & 0x0fu;
    if (subtype == 0x0b && joinState_ == 2 && flen >= 30) { // Auth
        const uint16_t seq = le16(f + 26);
        const uint16_t status = le16(f + 28);
        if (seq == 2) {
            if (status == 0) authAccepted_ = true;
            else authRejected_ = true;
        }
    } else if (subtype == 0x01 && joinState_ == 3 && flen >= 30) { // Assoc Resp
        const uint16_t status = le16(f + 26);
        const uint16_t rawAid = le16(f + 28);
        if (status == 0) {
            aid_ = rawAid & 0x3fffu;
            assocAccepted_ = true;
        } else {
            assocRejected_ = true;
        }
    } else if (subtype == 0x0c || subtype == 0x0a) { // Deauth or Disassoc
        deauthPending_ = true;
    }
}

void Core::handleDataFrame(const uint8_t *f, uint32_t flen, const Ax210RxMpduDesc &desc) {
    if (!linkUp_ && joinState_ < 3) return;
    // Infrastructure FromDS=1, ToDS=0: Addr1=DA, Addr2=BSSID, Addr3=SA
    if ((f[1] & 0x03u) != 0x02u) return;
    if (memcmp(f + 10, tgtBssid_, 6) != 0) return;
    const bool mcast = (f[4] & 1u) != 0;
    if (!mcast && memcmp(f + 4, mac_, 6) != 0) return;
    if (mcast && memcmp(f + 16, mac_, 6) == 0) return; // Own multicast echo

    const uint32_t hdrLen = frameHdrLen(f);
    if (hdrLen > flen) return;
    const bool hasQos = ((f[0] >> 4) & 0x08u) != 0;
    const uint8_t tid = hasQos ? (f[24] & 0x07u) : 0;

    uint32_t payOff = hdrLen;
    uint32_t payEnd = flen;
    const bool protectedBit = (f[1] & 0x40u) != 0;

    if (protectedBit) {
        if (!ptkInstalled_) return;
        const bool isCcm = (desc.status & kRxStatusSecMsk) == kRxStatusSecCcm;
        if (!isCcm) return;
        if ((desc.status & (kRxStatusDecDone | kRxStatusMicOk)) !=
            (kRxStatusDecDone | kRxStatusMicOk)) return;
        if (payOff + 8 > payEnd) return;
        const uint8_t *iv = f + payOff;
        if (!(iv[3] & 0x20u)) { ++rxNoPn_; return; } // ExtIV required for CCMP
        const uint64_t pn =
            static_cast<uint64_t>(iv[0]) | (static_cast<uint64_t>(iv[1]) << 8) |
            (static_cast<uint64_t>(iv[4]) << 16) | (static_cast<uint64_t>(iv[5]) << 24) |
            (static_cast<uint64_t>(iv[6]) << 32) | (static_cast<uint64_t>(iv[7]) << 40);
        const int pnSlot = (mcast ? 8 : 0) + static_cast<int>(tid);
        const bool samePn = (desc.mac_flags2 & kRxMflg2Amsdu) && ((desc.amsdu_info & 0x7fu) > 0);
        if (!pnAccept(pnSlot, pn, samePn)) return;
        payOff += 8;
        // Strip trailing 8-byte CCMP MIC only when hardware reports 4-byte CRC stripped only.
        const uint32_t micCrcLen = (desc.mac_flags1 & kRxMflg1MicCrcLenMsk) >> kRxMflg1MicCrcLenShift;
        if (micCrcLen == 4 && payEnd >= payOff + 8) payEnd -= 8;
    }

    if (payEnd < payOff + 8) return;
    const uint8_t *llc = f + payOff;
    if (memcmp(llc, kSnap, 6) != 0) return;

    const uint16_t ethType = static_cast<uint16_t>((static_cast<uint16_t>(llc[6]) << 8) | llc[7]);
    const uint8_t *body = llc + 8;
    const uint32_t bodyLen = payEnd - payOff - 8;

    if (ethType == 0x888eu) {
        if (!protectedBit && ptkInstalled_ && supp_.state == MTK_SUPP_DONE) return;
        secQueueEapol(body, bodyLen);
        return;
    }
    if (!portOpen_) return;
    if (tgtRsn_ && !protectedBit) return;
    if (14 + bodyLen > 1514) return;

    uint8_t eth[1514];
    memcpy(eth, f + 4, 6);        // DA
    memcpy(eth + 6, f + 16, 6);   // SA
    eth[12] = llc[6];
    eth[13] = llc[7];
    if (bodyLen) memcpy(eth + 14, body, bodyLen);
    ++rxPackets_;
    if (bus_.deliverRx) bus_.deliverRx(bus_.ctx, eth, 14 + bodyLen);
}

// ---- BSS Cache & Scan Machine -----------------------------------------------------------

uint32_t Core::domainChannels(uint8_t *ch, uint32_t *flags, uint32_t *n2) const {
    if (n2) *n2 = nReg2g_;
    for (uint32_t i = 0; i < nRegChans_; ++i) {
        if (ch) ch[i] = regChans_[i].ch;
        if (flags) flags[i] = regChans_[i].flags;
    }
    return nRegChans_;
}

void Core::bssParseSec(BssEntry &b) {
    b.sec = (b.cap & 0x10u) ? MTK_SEC_WEP : MTK_SEC_OPEN;
    b.akm = b.pairwise = b.group = 0;
    b.rsnCaps = 0;
    b.flags &= static_cast<uint8_t>(~(MTK_BSS_MFPC | MTK_BSS_MFPR));
    const uint8_t *wpa = nullptr;
    size_t wpaLen = 0;
    for (const uint8_t *ie = b.ie, *end = b.ie + b.ieLen;
         ie + 2 <= end && ie + 2 + ie[1] <= end; ie += 2 + ie[1]) {
        mtk_rsn_info r{};
        if (ie[0] == 48) {
            if (mtk_rsn_parse(ie, static_cast<size_t>(end - ie), &r) == 0) {
                b.sec = MTK_SEC_RSN;
                b.akm = r.akm;
                b.pairwise = r.pairwise;
                b.group = r.group;
                b.rsnCaps = r.caps;
                if (r.caps & MTK_RSN_CAP_MFPC) b.flags |= MTK_BSS_MFPC;
                if (r.caps & MTK_RSN_CAP_MFPR) b.flags |= MTK_BSS_MFPR;
                return;
            }
        } else if (ie[0] == 0xdd && ie[1] >= 4 && ie[2] == 0x00 && ie[3] == 0x50 &&
                   ie[4] == 0xf2 && ie[5] == 0x01) {
            wpa = ie;
            wpaLen = static_cast<size_t>(end - ie);
        }
    }
    if (wpa) {
        mtk_rsn_info r{};
        if (mtk_rsn_parse(wpa, wpaLen, &r) == 0) {
            b.sec = MTK_SEC_WPA1;
            b.akm = r.akm;
            b.pairwise = r.pairwise;
            b.group = r.group;
        }
    }
}

bool Core::bssJoinable(const BssEntry &b, bool withKey) {
    if (!b.ssidLen) return false;
    if (!withKey) return b.sec == MTK_SEC_OPEN;
    if (b.sec != MTK_SEC_RSN) return false;
    if (!(b.akm & MTK_AKM_PSK) || !(b.pairwise & MTK_CIPHER_CCMP)) return false;
    if (b.group != 4 && b.group != 2) return false;
    if (b.flags & MTK_BSS_MFPR) return false;
    return true;
}

int Core::bssScore(const BssEntry &b) {
    int s = b.rssi;
    if (b.ch > 14) s += 10;
    if (!(b.flags & MTK_BSS_JOINABLE)) s -= 100;
    return s;
}

void Core::bssNote(const uint8_t *f, uint32_t flen, const char *ssid, uint8_t ssidLen,
                   uint8_t ch, int8_t rssi, uint32_t gp2, uint64_t tsf) {
    if (flen < 36) return;
    const uint8_t *bssid = f + 16;
    int idx = -1;
    for (int i = 0; i < nBss_; ++i) {
        if (memcmp(bss_[i].bssid, bssid, 6) == 0) { idx = i; break; }
    }
    if (idx < 0) {
        if (nBss_ < static_cast<int>(kBssCache)) {
            idx = nBss_++;
        } else {
            uint32_t oldest = 0;
            bool stale = false;
            for (int i = 0; i < nBss_; ++i) {
                if (joinState_ && memcmp(bss_[i].bssid, tgtBssid_, 6) == 0) continue;
                const bool s = bss_[i].seenGen != bssGen_;
                if (idx < 0 || (s != stale ? s : ticks_ - bss_[i].lastSeen > oldest)) {
                    idx = i;
                    oldest = ticks_ - bss_[i].lastSeen;
                    stale = s;
                }
            }
            if (idx < 0) return;
        }
        memset(&bss_[idx], 0, sizeof(bss_[idx]));
        memcpy(bss_[idx].bssid, bssid, 6);
        bss_[idx].rssi = -127;
    }
    BssEntry &b = bss_[idx];
    if (ssidLen || !b.ssidLen) {
        memcpy(b.ssid, ssid, 33);
        b.ssidLen = ssidLen;
    }
    if (ch) b.ch = ch;
    if (rssi != -127) b.rssi = rssi;
    b.bcnInt = le16(f + 32);
    b.cap = le16(f + 34);
    b.probe = (f[0] & 0xf0u) == 0x50u ? 1 : 0;
    uint32_t n = flen - 36;
    if (n > sizeof(b.ie)) n = sizeof(b.ie);
    memcpy(b.ie, f + 36, n);
    b.ieLen = static_cast<uint16_t>(n);
    b.lastSeen = ticks_;
    b.seenGen = bssGen_;
    b.rxGp2 = gp2;
    b.rxTsf = tsf ? tsf : le64(f + 24);
    ++b.seen;
    bssParseSec(b);
    b.flags &= static_cast<uint8_t>(~(MTK_BSS_JOINABLE | MTK_BSS_CURRENT));
    if (bssJoinable(b, false) || bssJoinable(b, true)) b.flags |= MTK_BSS_JOINABLE;
    if (joinState_ && memcmp(b.bssid, tgtBssid_, 6) == 0) b.flags |= MTK_BSS_CURRENT;
}

void Core::bssAge() {
    for (int i = 0; i < nBss_;) {
        if (ticks_ - bss_[i].lastSeen > kBssAgeTicks &&
            !(joinState_ && memcmp(bss_[i].bssid, tgtBssid_, 6) == 0)) {
            if (i != nBss_ - 1) bss_[i] = bss_[nBss_ - 1];
            --nBss_;
            continue;
        }
        ++i;
    }
}

int Core::fillProbeReq(Ax210ScanProbeReq &preq) {
    memset(&preq, 0, sizeof(preq));
    uint8_t *p = preq.buf;
    // 802.11 Probe Request MAC header (24 B) + empty SSID IE (2 B)
    p[0] = 0x40;
    p[1] = 0x00;
    memcpy(p + 4, kBroadcastMac, 6);
    memcpy(p + 10, mac_, 6);
    memcpy(p + 16, kBroadcastMac, 6);
    p[24] = 0;
    p[25] = 0;
    p += 26;
    preq.mac_header.offset = 0;
    preq.mac_header.len = 26;

    // 2.4 GHz band IEs
    uint8_t *start = p;
    preq.band_data[0].offset = static_cast<uint16_t>(p - preq.buf);
    *p++ = 1;
    *p++ = sizeof(kRates2gBasic);
    memcpy(p, kRates2gBasic, sizeof(kRates2gBasic));
    p += sizeof(kRates2gBasic);
    *p++ = 50;
    *p++ = sizeof(kRates2gExt);
    memcpy(p, kRates2gExt, sizeof(kRates2gExt));
    p += sizeof(kRates2gExt);
    if (fw_.hasCapa(kCapaDsParamSetIe)) {
        *p++ = 3;
        *p++ = 1;
        *p++ = 0;
    }
    preq.band_data[0].len = static_cast<uint16_t>(p - start);

    // 5 GHz band IEs
    if (sku5g_) {
        start = p;
        preq.band_data[1].offset = static_cast<uint16_t>(p - preq.buf);
        *p++ = 1;
        *p++ = sizeof(kRates5g);
        memcpy(p, kRates5g, sizeof(kRates5g));
        p += sizeof(kRates5g);
        if (sku11ac_) p = appendVhtCapsIe(p, !skuMimoDisable_);
        preq.band_data[1].len = static_cast<uint16_t>(p - start);
    }

    // Common IEs
    start = p;
    preq.common_data.offset = static_cast<uint16_t>(p - preq.buf);
    if (sku11n_) p = appendHtCapsIe(p, true, !skuMimoDisable_);
    preq.common_data.len = static_cast<uint16_t>(p - start);
    return 0;
}

int Core::scanStart() {
    if (!nRegChans_) return -1;
    auto &req = scratch_->scanReqBuf;
    memset(&req, 0, sizeof(req));
    ++bssGen_;

    const bool bgscan = linkUp_;
    req.uid = 0;
    req.ooc_priority = kScanPriorityExt6;

    auto &gp = req.general_params;
    gp.flags = kScanGenV2PassAll | kScanGenV2NtfyIterComplete | kScanGenV2AdaptiveDwell;
    gp.scan_start_mac_id = 0;
    gp.active_dwell[0] = gp.active_dwell[1] = 10;
    gp.passive_dwell[0] = gp.passive_dwell[1] = 110;
    gp.adwell_default_2g = 2;
    gp.adwell_default_5g = 8;
    gp.adwell_default_social_chn = 10;
    gp.adwell_max_budget = bgscan ? 100 : 300;
    gp.max_out_of_time[0] = gp.max_out_of_time[1] = bgscan ? 120 : 0;
    gp.suspend_time[0] = gp.suspend_time[1] = bgscan ? 120 : 0;
    gp.scan_priority = kScanPriorityExt6;

    req.periodic_params.schedule[0].interval = 0;
    req.periodic_params.schedule[0].iter_count = 1;

    fillProbeReq(req.probe_params.preq);

    auto &cp = req.channel_params;
    cp.flags = kScanChannelFlagOrder;
    cp.n_aps_override[0] = 10;
    cp.n_aps_override[1] = 2;

    if (!scanEverDone_) scanNext_ = {};
    // The saved target stays active after association. Probe only while
    // looking for a missing candidate, and only on unrestricted channels.
    const bool seekTarget = wantActive_ && !bgscan && wantMissingSince_ &&
                            wantSsidLen_ && wantSsidLen_ <= sizeof(wantSsid_);
    bool directed = false;
    const uint32_t maxCh = fw_.nScanChannels < 67 ? fw_.nScanChannels : 67;
    const auto fillChannels = [&] {
        for (uint32_t i = 0; i < nRegChans_ && cp.count < maxCh; ++i) {
            const RegChan &rc = regChans_[i];
            if (scanNext_.count && !scanNext_.contains(rc.ch)) continue;
            auto &dst = cp.channel_config[cp.count++];
            if (seekTarget && !(rc.flags & (MTK_CHAN_F_PASSIVE | MTK_CHAN_F_DFS))) {
                dst.flags = 1u; // Select direct_scan[0].
                directed = true;
            }
            dst.channel_num = rc.ch;
            dst.band = (rc.band == MTK_CHAN_2G) ? kPhyBand24 : kPhyBand5;
            dst.iter_count = 1;
            dst.iter_interval = 0;
        }
    };
    fillChannels();
    if (!cp.count) {
        scanNext_ = {};
        fillChannels();
    }
    if (directed) {
        auto &target = req.probe_params.direct_scan[0];
        target.len = wantSsidLen_;
        memcpy(target.ssid, wantSsid_, wantSsidLen_);
    } else {
        gp.flags |= kScanGenV2ForcePassive;
    }

    if (scanCovered_.count) scanCovered_.merge(scanNext_);
    else scanCovered_ = scanNext_;
    scanNext_ = {};

    scanDoneFlag_ = false;
    scanDoneAt_ = 0;
    scanStartedAt_ = ticks_;
    if (!scanCovered_.count || !wantActive_) cmLastScanAt_ = ticks_;

    const int rc = sendCmdPdu(cmdId(kCmdScanReqUmac, kGrpLong), &req, sizeof(req));
    if (rc) {
        scanCovered_ = {};
        ++scanFails_;
        userScanPending_ = false;
        return rc;
    }
    scanRunning_ = true;
    ++scans_;
    return 0;
}

void Core::scanService() {
    if (scanRunning_) {
        if (scanDoneFlag_ && !scanDoneAt_) scanDoneAt_ = ticks_;
        const bool finished = (scanDoneAt_ && ticks_ - scanDoneAt_ >= kScanSettleTicks) ||
                              (ticks_ - scanStartedAt_ >= kScanTimeoutTicks);
        if (!finished) return;
        scanRunning_ = false;
        if (scanDoneAt_) {
            scanEverDone_ = true;
        } else {
            ++scanFails_;
            if (scanWanted_) scanNext_.merge(scanCovered_);
            scanCovered_ = {};
        }
        if (!scanWanted_) {
            scanCovered_ = {};
            userScanPending_ = false;
            if (bus_.onScanDone) bus_.onScanDone(bus_.ctx, scanDoneAt_ ? 0 : -1, static_cast<uint32_t>(nBss_));
        }
        cmKick_ = true;
        return;
    }
    if (scanWanted_ && !fwDead_ && (joinState_ == 0 || joinState_ == 5)) {
        scanWanted_ = false;
        scanStart();
    }
}

// ---- Firmware Context & Security Commands -----------------------------------------------

int Core::sendPhyCtxt(uint32_t action, uint8_t ch, uint8_t bw, uint8_t sco, uint8_t center,
                      uint8_t chainsStatic, uint8_t chainsDynamic) {
    Ax210PhyContextCmdUhb cmd{};
    cmd.id_and_color = fwIdAndColor(0, 0);
    cmd.action = action;
    cmd.channel = ch;
    cmd.band = (ch <= 14) ? kPhyBand24 : kPhyBand5;
    cmd.lmac_id = (ch <= 14 || !fw_.hasCapa(kCapaCdbSupport)) ? kLmac24gIndex : kLmac5gIndex;
    if (bw == MTK_BW_80) {
        cmd.width = kPhyWidth80;
        cmd.ctrl_pos = vhtCtrlPos(ch, center);
    } else if (bw == MTK_BW_40 && (sco == 1 || sco == 3)) {
        cmd.width = kPhyWidth40;
        cmd.ctrl_pos = (sco == 1) ? kPhyCtrl1Below : kPhyCtrl1Above;
    } else {
        cmd.width = kPhyWidth20;
        cmd.ctrl_pos = kPhyCtrl1Below;
    }
    if (fw_.cmdVer(kGrpDataPath, kCmdRlcConfig) != 2) {
        cmd.rxchain_info = (static_cast<uint32_t>(validRxAnt_) << kPhyRxChainValidPos) |
                           (static_cast<uint32_t>(chainsStatic) << kPhyRxChainCntPos) |
                           (static_cast<uint32_t>(chainsDynamic) << kPhyRxChainMimoCntPos);
    }
    int rc = sendCmdPdu(cmdId(kCmdPhyContext, kGrpLegacy), &cmd, sizeof(cmd));
    if (!rc && action != kCtxtActionRemove && fw_.cmdVer(kGrpDataPath, kCmdRlcConfig) == 2)
        rc = sendRlcConfig(chainsStatic, chainsDynamic);
    if (!rc) {
        phyChan_ = ch;
        phyBand_ = cmd.band;
    }
    return rc;
}

int Core::sendRlcConfig(uint8_t chainsStatic, uint8_t chainsDynamic) {
    Ax210RlcConfigCmd cmd{};
    cmd.phy_id = 0;
    cmd.rx_chain_info = (static_cast<uint32_t>(validRxAnt_) << kPhyRxChainValidPos) |
                        (static_cast<uint32_t>(chainsStatic) << kPhyRxChainCntPos) |
                        (static_cast<uint32_t>(chainsDynamic) << kPhyRxChainMimoCntPos);
    return sendCmdPdu(cmdId(kCmdRlcConfig, kGrpDataPath, 2), &cmd, sizeof(cmd));
}

int Core::sendMacCtxt(uint32_t action, bool assoc) {
    Ax210MacCtxCmd cmd{};
    cmd.id_and_color = fwIdAndColor(0, 0);
    cmd.action = action;
    if (action == kCtxtActionRemove)
        return sendCmdPdu(cmdId(kCmdMacContext, kGrpLegacy), &cmd, sizeof(cmd));

    cmd.mac_type = kMacTypeBssSta;
    cmd.tsf_id = kTsfIdA;
    memcpy(cmd.node_addr, mac_, 6);
    memcpy(cmd.bssid_addr, tgtBssid_, 6);
    cmd.cck_rates = (tgtCh_ <= 14) ? 0x0fu : 0u;
    cmd.ofdm_rates = 0x15u; // 6, 12, 24 Mbps mandatory ACK rates
    cmd.cck_short_preamble = (tgtCap_ & 0x0020u) ? kMacFlgShortPreamble : 0;
    cmd.short_slot = (tgtCap_ & 0x0400u) ? kMacFlgShortSlot : 0;

    // Default WMM EDCA parameters mapped to Gen2 TX FIFOs (BK=1, BE=2, VI=3, VO=4).
    const struct { uint8_t fifo; uint16_t cwMin, cwMax, txop; uint8_t aifsn; } edca[] = {
        {kGen2EdcaFifoBe, 15, 1023, 0, 3},
        {kGen2EdcaFifoBk, 15, 1023, 0, 7},
        {kGen2EdcaFifoVi, 7, 15, 3008, 2},
        {kGen2EdcaFifoVo, 3, 7, 1504, 2},
    };
    for (const auto &e : edca) {
        cmd.ac[e.fifo].cw_min = e.cwMin;
        cmd.ac[e.fifo].cw_max = e.cwMax;
        cmd.ac[e.fifo].aifsn = e.aifsn;
        cmd.ac[e.fifo].fifos_mask = static_cast<uint8_t>(1u << e.fifo);
        cmd.ac[e.fifo].edca_txop = e.txop;
    }
    if (qosActive_) cmd.qos_flags |= kMacQosUpdateEdca;
    if (htActive_) cmd.qos_flags |= kMacQosTgn;

    cmd.filter_flags = kMacFilterAcceptGrp;
    if (!assoc || !aid_) cmd.filter_flags |= kMacFilterInBeacon;

    const uint32_t bi = tgtBcnInt_ ? tgtBcnInt_ : 100;
    const uint32_t dtimPer = tgtDtimPeriod_ ? tgtDtimPeriod_ : 1;
    const uint32_t dtimOff = static_cast<uint32_t>(tgtDtimCount_) * bi * 1024u;
    cmd.sta.is_assoc = assoc ? 1 : 0;
    if (assoc) {
        cmd.sta.dtim_time = tgtGp2_ + dtimOff;
        cmd.sta.dtim_tsf = tgtTsf_ + dtimOff;
        cmd.sta.assoc_beacon_arrive_time = tgtGp2_;
    }
    cmd.sta.bi = bi;
    cmd.sta.dtim_interval = bi * dtimPer;
    cmd.sta.data_policy = 0;
    cmd.sta.listen_interval = 10;
    cmd.sta.assoc_id = aid_;
    return sendCmdPdu(cmdId(kCmdMacContext, kGrpLegacy), &cmd, sizeof(cmd));
}

int Core::sendBindingCtxt(uint32_t action) {
    Ax210BindingCmd cmd{};
    cmd.id_and_color = fwIdAndColor(0, 0);
    cmd.action = action;
    cmd.macs[0] = fwIdAndColor(0, 0);
    cmd.macs[1] = kCtxtInvalid;
    cmd.macs[2] = kCtxtInvalid;
    cmd.phy = fwIdAndColor(0, 0);
    cmd.lmac_id = (phyBand_ == kPhyBand24 || !fw_.hasCapa(kCapaCdbSupport)) ? kLmac24gIndex : kLmac5gIndex;
    uint32_t st = 0;
    int rc = sendCmdStatus(cmdId(kCmdBindingContext, kGrpLegacy), &cmd, sizeof(cmd), &st);
    return (!rc && st == 0) ? 0 : -1;
}

int Core::sendAddSta(bool modify) {
    Ax210AddStaCmd cmd{};
    cmd.add_modify = modify ? 1 : 0;
    cmd.mac_id_n_color = fwIdAndColor(0, 0);
    if (!modify) memcpy(cmd.addr, tgtBssid_, 6);
    cmd.sta_id = kStationId;
    cmd.station_type = kStaTypeLink;
    cmd.station_flags_msk = kStaFlgFatMsk | kStaFlgMimoMsk;

    if (modify && htActive_) {
        cmd.station_flags_msk |= kStaFlgMaxAggMsk | kStaFlgAggDensMsk;
        if (apNss_ >= 2 && !skuMimoDisable_) cmd.station_flags |= kStaFlgMimo2;
        if (chBw_ == MTK_BW_80) cmd.station_flags |= kStaFlgFat80;
        else if (chBw_ == MTK_BW_40) cmd.station_flags |= kStaFlgFat40;
        const uint32_t aggExp = vhtActive_ ? ((apVhtCap_ >> 23) & 0x7u) : (apAmpdu_ & 0x3u);
        cmd.station_flags |= ((aggExp << kStaFlgMaxAggShift) & kStaFlgMaxAggMsk);
        const uint32_t dens = (apAmpdu_ >> 2) & 0x7u;
        if (dens >= 4) cmd.station_flags |= (dens << 23) & kStaFlgAggDensMsk;
    }

    uint32_t st = 0;
    int rc = sendCmdStatus(cmdId(kCmdAddSta, kGrpLegacy), &cmd, sizeof(cmd), &st);
    return (!rc && (st & kAddStaStatusMsk) == kAddStaSuccess) ? 0 : -1;
}

int Core::sendRemoveSta() {
    Ax210RmStaCmd cmd{};
    cmd.sta_id = kStationId;
    return sendCmdPdu(cmdId(kCmdRemoveSta, kGrpLegacy), &cmd, sizeof(cmd));
}

int Core::enableDataQueue() {
    TxRingState &ring = txq_[kDqaDataQueue];
    memset(&ring, 0, sizeof(ring));
    memset(dataRingDma_.va, 0, kTxRingCount * sizeof(Ax210TfhTfd));
    memset(ctrlDma_.va + kOffBcTbl1, 0, kBcTblEntriesGen3 * sizeof(Ax210BcTblEntry));
    bus_.syncToDevice(bus_.ctx, &dataRingDma_);
    bus_.syncToDevice(bus_.ctx, &ctrlDma_);

    Ax210TxQueueCfgCmd cmd{};
    cmd.sta_id = kStationId;
    cmd.tid = kMgmtTid;
    cmd.flags = kTxQueueCfgEnable;
    cmd.cb_size = kMtrSize128;
    cmd.byte_cnt_addr = ctrlDma_.pa + kOffBcTbl1;
    cmd.tfdq_addr = dataRingDma_.pa;

    uint32_t rlen = 0;
    int rc = sendCmd(cmdId(kCmdScdQueueCfg, kGrpLegacy), &cmd, sizeof(cmd), true,
                     scratch_->cmdRespBuf, sizeof(scratch_->cmdRespBuf), &rlen);
    if (rc || rlen < sizeof(Ax210RxPacket) + sizeof(Ax210TxQueueCfgRsp)) return -1;
    Ax210TxQueueCfgRsp rsp{};
    memcpy(&rsp, scratch_->cmdRespBuf + sizeof(Ax210RxPacket), sizeof(rsp));
    if (rsp.queue_number != kDqaDataQueue) return -2;
    ring.curHw = ring.tailHw = rsp.write_pointer;
    dataQActive_ = true;
    return 0;
}

int Core::disableDataQueue() {
    if (!dataQActive_) return 0;
    Ax210TxQueueCfgCmd cmd{};
    cmd.sta_id = kStationId;
    cmd.tid = kMgmtTid;
    cmd.flags = 0;
    uint32_t rlen = 0;
    int rc = sendCmd(cmdId(kCmdScdQueueCfg, kGrpLegacy), &cmd, sizeof(cmd), true,
                     scratch_->cmdRespBuf, sizeof(scratch_->cmdRespBuf), &rlen);
    dataQActive_ = false;
    return rc;
}

int Core::flushSta() {
    Ax210TxPathFlushCmd cmd{};
    cmd.sta_id = 1u << kStationId;
    cmd.tid_mask = 0xffffu;
    return sendCmdPdu(cmdId(kCmdTxPathFlush, kGrpLegacy), &cmd, sizeof(cmd));
}

int Core::sendSessionProtection(bool add, uint32_t durationTu) {
    if (!add && !teActive_) return 0;
    Ax210SessionProtCmd cmd{};
    cmd.id_and_color = fwIdAndColor(0, 0);
    cmd.action = add ? kCtxtActionAdd : kCtxtActionRemove;
    cmd.conf_id = kSessionProtectConfAssoc;
    cmd.duration_tu = add ? durationTu : 0;
    int rc = sendCmdPdu(cmdId(kCmdSessionProtection, kGrpMacConf), &cmd, sizeof(cmd));
    if (!rc) teActive_ = add;
    return rc;
}

int Core::sendAllowMcast() {
    Ax210McastFilterCmd cmd{};
    cmd.filter_own = 1;
    cmd.port_id = 0;
    cmd.count = 0;
    cmd.pass_all = 1;
    memcpy(cmd.bssid, tgtBssid_, 6);
    return sendCmdPdu(cmdId(kCmdMcastFilter, kGrpLegacy), &cmd, sizeof(cmd));
}

int Core::sendPowerTables(bool includeMac) {
    Ax210DevicePowerCmd dcmd{};
    int rc = sendCmdPdu(cmdId(kCmdPowerTable, kGrpLegacy), &dcmd, sizeof(dcmd));
    if (rc || !includeMac || !macActive_) return rc;
    Ax210MacPowerCmd mcmd{};
    mcmd.id_and_color = fwIdAndColor(0, 0);
    mcmd.keep_alive_seconds = 25;
    return sendCmdPdu(cmdId(kCmdMacPmPowerTable, kGrpLegacy), &mcmd, sizeof(mcmd));
}

int Core::sendTlcConfig() {
    Ax210TlcConfigCmdV4 cmd{};
    cmd.sta_id = kStationId;
    cmd.non_ht_rates = (tgtCh_ <= 14) ? 0x0fffu : 0x0ff0u; // CCK+OFDM or OFDM
    if (vhtActive_) {
        cmd.mode = kTlcModeVht;
        const uint16_t mcs1 = (apVhtRx_ & 3u) == 2 ? 0x03ffu : ((apVhtRx_ & 3u) == 1 ? 0x01ffu : 0x00ffu);
        cmd.ht_rates[0][0] = mcs1;
        if (apNss_ >= 2 && !skuMimoDisable_) {
            const uint8_t ss2 = (apVhtRx_ >> 2) & 3u;
            cmd.ht_rates[1][0] = (ss2 == 2) ? 0x03ffu : (ss2 == 1 ? 0x01ffu : 0x00ffu);
        }
        cmd.max_mpdu_len = 3895;
    } else if (htActive_) {
        cmd.mode = kTlcModeHt;
        cmd.ht_rates[0][0] = apRxMcs_[0] ? apRxMcs_[0] : 0xffu;
        if (apNss_ >= 2 && !skuMimoDisable_) cmd.ht_rates[1][0] = apRxMcs_[1];
        cmd.max_mpdu_len = 3839;
    } else {
        cmd.mode = kTlcModeNonHt;
        cmd.max_mpdu_len = 2304;
    }
    cmd.max_ch_width = (chBw_ == MTK_BW_80) ? kTlcCw80 : (chBw_ == MTK_BW_40 ? kTlcCw40 : kTlcCw20);
    cmd.chains = (htActive_ && apNss_ >= 2 && !skuMimoDisable_) ? (kTlcChainA | kTlcChainB) : kTlcChainA;
    if (htActive_ && (apHtCap_ & 0x0020u)) cmd.sgi_ch_width_supp |= 1u << kTlcCw20;
    if (htActive_ && chBw_ >= MTK_BW_40 && (apHtCap_ & 0x0040u)) cmd.sgi_ch_width_supp |= 1u << kTlcCw40;
    if (vhtActive_ && chBw_ >= MTK_BW_80 && (apVhtCap_ & 0x0020u)) cmd.sgi_ch_width_supp |= 1u << kTlcCw80;
    return sendCmdPdu(cmdId(kCmdTlcMngConfig, kGrpDataPath), &cmd, sizeof(cmd));
}

int Core::sendAddStaKey(bool pairwise, uint8_t keyId, const uint8_t *key, uint8_t keyLen) {
    Ax210AddStaKeyCmd cmd{};
    cmd.sta_id = kStationId;
    cmd.key_offset = pairwise ? 0 : 1;
    cmd.key_flags = static_cast<uint16_t>(
        kStaKeyFlgCcm | kStaKeyFlgWepKeyMap |
        ((static_cast<uint16_t>(keyId) << kStaKeyFlgKeyIdPos) & kStaKeyFlgKeyIdMsk) |
        (pairwise ? 0 : kStaKeyFlgMulticast));
    const uint32_t n = keyLen < sizeof(cmd.key) ? keyLen : sizeof(cmd.key);
    memcpy(cmd.key, key, n);
    uint32_t st = 0;
    int rc = sendCmdStatus(cmdId(kCmdAddStaKey, kGrpLegacy), &cmd, sizeof(cmd), &st);
    mtk_zero(&cmd, sizeof(cmd));
    return (!rc && (st & kAddStaStatusMsk) == kAddStaSuccess) ? 0 : -1;
}

// ---- TX Data & Management Frame Path ----------------------------------------------------

bool Core::txRaw80211(const uint8_t *hdr, uint32_t hdrLen, const uint8_t *body, uint32_t bodyLen,
                      bool isData, bool forceLegacyRate, bool highPri, bool encrypt, uint16_t *slotOut) {
    if (!dataQActive_ || fwDead_) return false;
    TxRingState &ring = txq_[kDqaDataQueue];
    if (ring.queued >= kTxRingHiMark) return false;
    if (hdrLen < 24 || hdrLen > 32 || bodyLen > kTxBufStride) return false;

    const uint16_t slot = ring.cur;
    if (ring.busy[slot]) return false;

    const uint32_t cmdOff = kTxRingCount * sizeof(Ax210TfhTfd) + slot * kCmdStride;
    const uint32_t bufOff = kTxRingCount * sizeof(Ax210TfhTfd) + kTxRingCount * kCmdStride + slot * kTxBufStride;
    uint8_t *cmdVa = dataRingDma_.va + cmdOff;
    const uint64_t cmdPa = dataRingDma_.pa + cmdOff;
    uint8_t *bufVa = dataRingDma_.va + bufOff;
    const uint64_t bufPa = dataRingDma_.pa + bufOff;

    const uint32_t pad = (hdrLen & 3u) ? (4u - (hdrLen & 3u)) : 0u;
    const uint32_t totLen = hdrLen + bodyLen;

    memset(cmdVa, 0, sizeof(Ax210CmdHdr) + sizeof(Ax210TxCmdGen3) + hdrLen + pad);
    auto *chdr = reinterpret_cast<Ax210CmdHdr *>(cmdVa);
    chdr->code = kCmdTx;
    chdr->flags = 0;
    chdr->idx = static_cast<uint8_t>(slot);
    chdr->qid = kDqaDataQueue;

    uint16_t flags = 0;
    if (!encrypt) flags |= kTxFlgEncryptDis;
    if (forceLegacyRate || !isData) flags |= kTxFlgCmdRate;
    if (highPri) flags |= kTxFlgHighPri;

    uint32_t rateFlags = 0;
    if (flags & kTxFlgCmdRate) {
        if (rateV2_) {
            rateFlags = kRateAntAMsk | ((tgtCh_ <= 14 && !isData) ? kRateCckMsk : kRateLegacyOfdmMsk);
        } else {
            rateFlags = kRateAntAMsk | (tgtCh_ <= 14 ? 0x0au : 0x0du);
        }
    }

    uint32_t offld = ((hdrLen / 2u) & kTxOffldMhMask) << kTxOffldMhSizeShift;
    if (pad) offld |= kTxOffldPad;

    auto *tx = reinterpret_cast<Ax210TxCmdGen3 *>(cmdVa + sizeof(Ax210CmdHdr));
    tx->len = static_cast<uint16_t>(totLen);
    tx->flags = flags;
    tx->offload_assist = offld;
    tx->rate_n_flags = rateFlags;
    memcpy(tx->hdr, hdr, hdrLen);

    if (bodyLen && body) memcpy(bufVa, body, bodyLen);

    auto *desc = reinterpret_cast<Ax210TfhTfd *>(dataRingDma_.va) + slot;
    memset(desc, 0, sizeof(*desc));
    const uint16_t tb1Len = static_cast<uint16_t>(
        sizeof(Ax210CmdHdr) + sizeof(Ax210TxCmdGen3) + hdrLen + pad - kFirstTbSize);
    desc->tbs[0].tb_len = kFirstTbSize;
    desc->tbs[0].addr = cmdPa;
    desc->tbs[1].tb_len = tb1Len;
    desc->tbs[1].addr = cmdPa + kFirstTbSize;
    uint16_t numTbs = 2;
    if (bodyLen) {
        desc->tbs[2].tb_len = static_cast<uint16_t>(bodyLen);
        desc->tbs[2].addr = bufPa;
        numTbs = 3;
    }
    desc->num_tbs = numTbs;

    bus_.syncToDevice(bus_.ctx, &dataRingDma_);
    updateByteTbl(kDqaDataQueue, slot, static_cast<uint16_t>(totLen), numTbs);

    ring.busy[slot] = true;
    ring.busyAt[slot] = ticks_;
    ++ring.queued;
    ring.cur = static_cast<uint16_t>((ring.cur + 1) % kTxRingCount);
    ring.curHw = static_cast<uint16_t>((ring.curHw + 1) % kMaxTfdQueueSizeGen3);
    write32(kHbusTargWrptr, (static_cast<uint32_t>(kDqaDataQueue) << 16) | ring.curHw);

    if (slotOut) *slotOut = slot;
    return true;
}

int Core::txEthernetBytes(const uint8_t *frame, uint32_t len) {
    if (!linkUp_ || !portOpen_ || fwDead_ || !frame || len < 14 || len > 1514) return MTK_TX_DROPPED;
    if (txq_[kDqaDataQueue].queued >= kTxRingHiMark) return MTK_TX_STALL;

    const bool mcast = (frame[0] & 1u) != 0;
    uint8_t hdr[26]{};
    const uint32_t hdrLen = qosActive_ ? 26u : 24u;
    hdr[0] = qosActive_ ? 0x88u : 0x08u;
    hdr[1] = static_cast<uint8_t>(0x01u | (ptkInstalled_ ? 0x40u : 0u)); // ToDS + Protected
    memcpy(hdr + 4, tgtBssid_, 6);
    memcpy(hdr + 10, mac_, 6);
    memcpy(hdr + 16, frame, 6); // DA
    put16(hdr + 22, static_cast<uint16_t>((++txSeqNo_ & 0x0fffu) << 4));

    const uint32_t payloadLen = len - 14;
    uint8_t *txBuf = scratch_->txWorkBuf;
    memcpy(txBuf, kSnap, 6);
    txBuf[6] = frame[12];
    txBuf[7] = frame[13];
    if (payloadLen) memcpy(txBuf + 8, frame + 14, payloadLen);

    if (!txRaw80211(hdr, hdrLen, txBuf, 8 + payloadLen, true, mcast, false, ptkInstalled_, nullptr))
        return MTK_TX_STALL;
    ++txPackets_;
    return MTK_TX_OK;
}

// ---- Association & Connection Manager ---------------------------------------------------

void Core::parseApCapabilities() {
    apQos_ = apHt_ = apVht_ = false;
    apHtCap_ = 0;
    apAmpdu_ = 0;
    memset(apRxMcs_, 0, sizeof(apRxMcs_));
    apHtOp0_ = apHtOp1_ = 0;
    apVhtCap_ = 0;
    apVhtRx_ = 0xffff;
    apVhtOpWidth_ = 0;
    apVhtCenter0_ = 0;

    for (const uint8_t *ie = tgtIe_, *end = tgtIe_ + tgtIeLen_;
         ie + 2 <= end && ie + 2 + ie[1] <= end; ie += 2 + ie[1]) {
        if (ie[0] == 45 && ie[1] >= 26) {
            apHt_ = true;
            apHtCap_ = le16(ie + 2);
            apAmpdu_ = ie[4];
            memcpy(apRxMcs_, ie + 5, 10);
        } else if (ie[0] == 61 && ie[1] >= 22) {
            apHtOp0_ = ie[3];
            apHtOp1_ = ie[4];
        } else if (ie[0] == 191 && ie[1] >= 12) {
            apVht_ = true;
            apVhtCap_ = le32(ie + 2);
            apVhtRx_ = le16(ie + 6);
        } else if (ie[0] == 192 && ie[1] >= 5) {
            apVhtOpWidth_ = ie[2];
            apVhtCenter0_ = ie[3];
        } else if (ie[0] == 0xdd && ie[1] >= 6 && ie[2] == 0x00 && ie[3] == 0x50 &&
                   ie[4] == 0xf2 && ie[5] == 0x02) {
            apQos_ = true;
        }
    }

    htActive_ = sku11n_ && apHt_;
    vhtActive_ = htActive_ && sku11ac_ && tgtCh_ > 14 && apVht_;
    qosActive_ = apQos_ || htActive_;

    bool allow40 = false, allow80 = false;
    for (uint32_t i = 0; i < nRegChans_; ++i) {
        if (regChans_[i].ch == tgtCh_) {
            allow40 = regChans_[i].allow40;
            allow80 = regChans_[i].allow80;
            break;
        }
    }

    chBw_ = MTK_BW_20;
    chCenter_ = tgtCh_;
    chSco_ = 0;
    if (vhtActive_ && allow80 && apVhtOpWidth_ >= 1 && apVhtCenter0_) {
        chBw_ = MTK_BW_80;
        chCenter_ = apVhtCenter0_;
    } else if (htActive_ && allow40 && (apHtCap_ & 0x0002u) &&
               ((apHtOp0_ & 0x03u) == 1 || (apHtOp0_ & 0x03u) == 3)) {
        chBw_ = MTK_BW_40;
        chSco_ = apHtOp0_ & 0x03u;
        chCenter_ = (chSco_ == 1) ? static_cast<uint8_t>(tgtCh_ + 2) : static_cast<uint8_t>(tgtCh_ - 2);
    }

    apNss_ = 1;
    if (!skuMimoDisable_) {
        if (vhtActive_ && ((apVhtRx_ >> 2) & 3u) != 3u) apNss_ = 2;
        else if (htActive_ && apRxMcs_[1] != 0) apNss_ = 2;
    }

    rateInfo_ = {};
    rateInfo_.size = sizeof(rateInfo_);
    rateInfo_.phy = vhtActive_ ? MTK_PHY_VHT : (htActive_ ? MTK_PHY_HT : MTK_PHY_LEGACY);
    rateInfo_.nss = apNss_;
    rateInfo_.mcs = vhtActive_ ? 9 : (htActive_ ? 7 : 7);
    rateInfo_.bw_mhz = (chBw_ == MTK_BW_80) ? 80 : (chBw_ == MTK_BW_40 ? 40 : 20);
    rateInfo_.max_mcs = rateInfo_.mcs;
    rateInfo_.ap_short_gi = (htActive_ && (apHtCap_ & 0x0060u)) ? 1 : 0;
    rateInfo_.short_gi = rateInfo_.ap_short_gi;
    rateInfo_.max_kbps = estimateKbps(rateInfo_.phy, rateInfo_.mcs, rateInfo_.nss,
                                      rateInfo_.bw_mhz, rateInfo_.ap_short_gi != 0);
    rateInfo_.tx_kbps = rateInfo_.max_kbps;
}

void Core::sendAuthFrame() {
    uint8_t hdr[24]{};
    hdr[0] = 0xb0; // Auth
    memcpy(hdr + 4, tgtBssid_, 6);
    memcpy(hdr + 10, mac_, 6);
    memcpy(hdr + 16, tgtBssid_, 6);
    put16(hdr + 22, static_cast<uint16_t>((++txSeqNo_ & 0x0fffu) << 4));

    uint8_t body[6]{};
    put16(body + 0, 0); // Open System
    put16(body + 2, 1); // Seq 1
    put16(body + 4, 0); // Status 0
    txRaw80211(hdr, 24, body, sizeof(body), false, true, true, false, nullptr);
}

void Core::sendAssocFrame() {
    uint8_t hdr[24]{};
    hdr[0] = 0x00; // Assoc Req
    memcpy(hdr + 4, tgtBssid_, 6);
    memcpy(hdr + 10, mac_, 6);
    memcpy(hdr + 16, tgtBssid_, 6);
    put16(hdr + 22, static_cast<uint16_t>((++txSeqNo_ & 0x0fffu) << 4));

    uint8_t *p = scratch_->txWorkBuf;
    uint16_t cap = 0x0001u | (tgtCap_ & 0x0420u); // ESS + short slot/preamble
    if (tgtRsn_) cap |= 0x0010u; // Privacy
    put16(p, cap);
    put16(p + 2, 10); // Listen interval
    p += 4;

    *p++ = 0; // SSID
    *p++ = tgtSsidLen_;
    memcpy(p, tgtSsid_, tgtSsidLen_);
    p += tgtSsidLen_;

    if (tgtCh_ <= 14) {
        *p++ = 1;
        *p++ = sizeof(kRates2gBasic);
        memcpy(p, kRates2gBasic, sizeof(kRates2gBasic));
        p += sizeof(kRates2gBasic);
        *p++ = 50;
        *p++ = sizeof(kRates2gExt);
        memcpy(p, kRates2gExt, sizeof(kRates2gExt));
        p += sizeof(kRates2gExt);
    } else {
        *p++ = 1;
        *p++ = sizeof(kRates5g);
        memcpy(p, kRates5g, sizeof(kRates5g));
        p += sizeof(kRates5g);
    }

    if (tgtRsn_) p += mtk_rsn_ie_psk(p, tgtGroup_);
    if (htActive_) p = appendHtCapsIe(p, chBw_ >= MTK_BW_40, !skuMimoDisable_);
    if (vhtActive_) p = appendVhtCapsIe(p, !skuMimoDisable_);
    if (qosActive_) {
        memcpy(p, kWmmInfoIe, sizeof(kWmmInfoIe));
        p += sizeof(kWmmInfoIe);
    }

    txRaw80211(hdr, 24, scratch_->txWorkBuf, static_cast<uint32_t>(p - scratch_->txWorkBuf),
               false, true, true, false, nullptr);
}

bool Core::joinStart(int bssIdx) {
    if (bssIdx < 0 || bssIdx >= nBss_) return false;
    const BssEntry &b = bss_[bssIdx];

    memcpy(tgtSsid_, b.ssid, 33);
    tgtSsidLen_ = b.ssidLen;
    memcpy(tgtBssid_, b.bssid, 6);
    tgtCh_ = b.ch;
    tgtRssi_ = b.rssi;
    tgtCap_ = b.cap;
    tgtBcnInt_ = b.bcnInt ? b.bcnInt : 100;
    tgtGp2_ = b.rxGp2;
    tgtTsf_ = b.rxTsf;
    tgtDtimCount_ = 0;
    tgtDtimPeriod_ = 1;
    tgtRsn_ = (b.sec == MTK_SEC_RSN);
    tgtGroup_ = b.group ? b.group : 4;
    tgtIeLen_ = b.ieLen;
    memcpy(tgtIe_, b.ie, b.ieLen);

    tgtRsnIeLen_ = 0;
    if (tgtRsn_) {
        for (const uint8_t *ie = tgtIe_, *end = tgtIe_ + tgtIeLen_;
             ie + 2 <= end && ie + 2 + ie[1] <= end; ie += 2 + ie[1]) {
            if (ie[0] == 48 && static_cast<size_t>(2 + ie[1]) <= sizeof(tgtRsnIe_)) {
                tgtRsnIeLen_ = static_cast<uint16_t>(2 + ie[1]);
                memcpy(tgtRsnIe_, ie, tgtRsnIeLen_);
                break;
            }
        }
        if (!tgtRsnIeLen_) { joinFail(MTK_JOIN_SECURITY); return false; }
    }

    parseApCapabilities();
    authAccepted_ = assocAccepted_ = authRejected_ = assocRejected_ = deauthPending_ = false;
    linkUp_ = portOpen_ = false;
    aid_ = 0;
    ++joins_;

    if (sendPhyCtxt(kCtxtActionAdd, tgtCh_, MTK_BW_20, 0, tgtCh_, 1, 1) != 0) {
        joinFail(MTK_JOIN_ROC);
        return false;
    }
    phyActive_ = true;

    if (sendMacCtxt(kCtxtActionAdd, false) != 0) {
        joinTeardown(false, 0);
        joinFail(MTK_JOIN_ROC);
        return false;
    }
    macActive_ = true;

    if (sendBindingCtxt(kCtxtActionAdd) != 0) {
        joinTeardown(false, 0);
        joinFail(MTK_JOIN_ROC);
        return false;
    }
    bindingActive_ = true;

    if (sendAddSta(false) != 0) {
        joinTeardown(false, 0);
        joinFail(MTK_JOIN_ROC);
        return false;
    }
    staActive_ = true;

    if (enableDataQueue() != 0) {
        joinTeardown(false, 0);
        joinFail(MTK_JOIN_ROC);
        return false;
    }

    const uint32_t protDur = tgtBcnInt_ ? (static_cast<uint32_t>(tgtBcnInt_) * 9u) : 900u;
    sendSessionProtection(true, protDur);

    joinState_ = 2; // AuthWait
    joinTries_ = 1;
    joinDeadline_ = ticks_ + kAuthTimeoutTicks;
    joinPhaseEnd_ = ticks_ + kAuthRetryTicks;
    sendAuthFrame();
    logf("[q8b-ax210] joining ch=%u rssi=%d rsn=%u bw=%u\n",
         tgtCh_, tgtRssi_, unsigned(tgtRsn_), unsigned(chBw_));
    return true;
}

void Core::joinUp() {
    portOpen_ = true;
    joinState_ = 5;
    lastResult_ = MTK_JOIN_OK;
    cmFails_ = 0;
    wantMissingSince_ = 0;
    if (!linkReported_) {
        linkReported_ = true;
        if (bus_.onLink) bus_.onLink(bus_.ctx, true, static_cast<uint64_t>(rateInfo_.max_kbps) * 1000ULL);
    }
    logf("[q8b-ax210] connected ch=%u aid=%u rsn=%u\n", tgtCh_, aid_, unsigned(tgtRsn_));
}

void Core::joinFail(uint32_t result) {
    lastResult_ = result;
    ++joinFailures_;
    ++cmFails_;
    joinState_ = 0;
    linkUp_ = false;
    portOpen_ = false;
    if (linkReported_) {
        linkReported_ = false;
        if (bus_.onLink) bus_.onLink(bus_.ctx, false, 0);
    }
    const uint32_t backoff = cmFails_ > 5 ? 10000u : cmFails_ * 1500u;
    cmNextAt_ = ticks_ + backoff;
}

void Core::joinTeardown(bool sendDeauth, uint16_t reason) {
    if (sendDeauth && dataQActive_ && !fwDead_) {
        uint8_t hdr[24]{};
        hdr[0] = 0xc0; // Deauth
        memcpy(hdr + 4, tgtBssid_, 6);
        memcpy(hdr + 10, mac_, 6);
        memcpy(hdr + 16, tgtBssid_, 6);
        put16(hdr + 22, static_cast<uint16_t>((++txSeqNo_ & 0x0fffu) << 4));
        uint8_t body[2];
        put16(body, reason ? reason : 3);
        txRaw80211(hdr, 24, body, 2, false, true, true, false, nullptr);
        bus_.sleepMs(bus_.ctx, 5);
        pollHardware();
    }
    if (!fwDead_) {
        sendSessionProtection(false, 0);
        if (staActive_) {
            flushSta();
            disableDataQueue();
            sendRemoveSta();
            staActive_ = false;
        }
        if (bindingActive_) {
            sendBindingCtxt(kCtxtActionRemove);
            bindingActive_ = false;
        }
        if (macActive_) {
            sendMacCtxt(kCtxtActionRemove, false);
            macActive_ = false;
        }
        if (phyActive_) {
            sendPhyCtxt(kCtxtActionRemove, phyChan_, MTK_BW_20, 0, phyChan_, 1, 1);
            phyActive_ = false;
        }
    } else {
        teActive_ = staActive_ = dataQActive_ = bindingActive_ = macActive_ = phyActive_ = false;
    }
    secReset();
    linkUp_ = false;
    portOpen_ = false;
    joinState_ = 0;
    deauthPending_ = false;
    if (linkReported_) {
        linkReported_ = false;
        if (bus_.onLink) bus_.onLink(bus_.ctx, false, 0);
    }
}

void Core::joinService() {
    if (!joinState_ || fwDead_) return;
    if (deauthPending_) {
        deauthPending_ = false;
        const bool wasUp = (joinState_ == 5);
        joinTeardown(false, 0);
        if (wasUp) {
            ++rejoins_;
            cmKick_ = true;
            cmNextAt_ = ticks_ + 500;
        } else {
            joinFail(MTK_JOIN_AP_LEFT);
        }
        return;
    }

    if (joinState_ == 2) { // AuthWait
        if (authRejected_) {
            joinTeardown(false, 0);
            joinFail(MTK_JOIN_AUTH_REJECT);
            return;
        }
        if (authAccepted_) {
            authAccepted_ = false;
            joinState_ = 3;
            joinTries_ = 1;
            joinDeadline_ = ticks_ + kAssocTimeoutTicks;
            joinPhaseEnd_ = ticks_ + kAssocRetryTicks;
            sendAssocFrame();
            return;
        }
        if (ticks_ >= joinDeadline_) {
            joinTeardown(false, 0);
            joinFail(MTK_JOIN_AUTH_TIMEOUT);
            return;
        }
        if (ticks_ >= joinPhaseEnd_ && joinTries_ < 3) {
            ++joinTries_;
            joinPhaseEnd_ = ticks_ + kAuthRetryTicks;
            sendAuthFrame();
        }
    } else if (joinState_ == 3) { // AssocWait
        if (assocRejected_) {
            joinTeardown(false, 0);
            joinFail(MTK_JOIN_ASSOC_REJECT);
            return;
        }
        if (assocAccepted_) {
            assocAccepted_ = false;
            const uint8_t chains = (!skuMimoDisable_ && apNss_ >= 2) ? 2 : 1;
            if (htActive_) sendPhyCtxt(kCtxtActionModify, tgtCh_, chBw_, chSco_, chCenter_, chains, chains);
            sendAddSta(true);
            sendMacCtxt(kCtxtActionModify, true);
            sendAllowMcast();
            sendPowerTables(true);
            sendTlcConfig();
            sendSessionProtection(false, 0);
            linkUp_ = true;
            if (!tgtRsn_) {
                joinUp();
            } else {
                secStart();
                joinState_ = 4;
                joinDeadline_ = ticks_ + kHandshakeTimeoutTicks;
            }
            return;
        }
        if (ticks_ >= joinDeadline_) {
            joinTeardown(false, 0);
            joinFail(MTK_JOIN_ASSOC_TIMEOUT);
            return;
        }
        if (ticks_ >= joinPhaseEnd_ && joinTries_ < 3) {
            ++joinTries_;
            joinPhaseEnd_ = ticks_ + kAssocRetryTicks;
            sendAssocFrame();
        }
    } else if (joinState_ == 4) { // HandshakeWait
        if (ticks_ >= joinDeadline_) {
            const uint32_t res = (supp_.m2 > 0 && supp_.m3 == 0)
                                     ? MTK_JOIN_WRONG_KEY
                                     : MTK_JOIN_HANDSHAKE_TIMEOUT;
            joinTeardown(true, 15);
            joinFail(res);
            return;
        }
    }
}

int Core::cmPick(bool &targetSeen) const {
    targetSeen = false;
    if (!wantActive_) return -1;
    const bool anyBssid = (memcmp(wantBssid_, kZeroMac, 6) == 0);
    uint8_t domain[64];
    const uint32_t n = coreChannels(domain, sizeof(domain));
    int best = -1;
    int bestScore = -10000;
    for (int i = 0; i < nBss_; ++i) {
        const BssEntry &b = bss_[i];
        if (b.ssidLen != wantSsidLen_ || memcmp(b.ssid, wantSsid_, wantSsidLen_) != 0) continue;
        if (!anyBssid && memcmp(b.bssid, wantBssid_, 6) != 0) continue;
        if (!memchr(domain, b.ch, n)) continue;
        targetSeen = true;
        if (!bssJoinable(b, wantHasPmk_)) continue;
        const int sc = bssScore(b);
        if (best < 0 || sc > bestScore) {
            best = i;
            bestScore = sc;
        }
    }
    return best;
}

void Core::cmService() {
    if (fwDead_) return;
    if (disconnectPending_) {
        disconnectPending_ = false;
        if (joinState_) joinTeardown(true, 3);
        wantActive_ = false;
        wantHasPmk_ = false;
        mtk_zero(wantPmk_, sizeof(wantPmk_));
        lastResult_ = MTK_JOIN_CANCELLED;
        return;
    }
    if (switchPending_) {
        switchPending_ = false;
        if (joinState_) joinTeardown(true, 3);
        cmKick_ = true;
    }
    if (!wantActive_ || joinState_ || scanRunning_) return;
    if (!cmKick_ && ticks_ < cmNextAt_) return;
    cmKick_ = false;

    bool targetSeen;
    const int idx = cmPick(targetSeen);
    if (idx >= 0) {
        wantMissingSince_ = 0;
        joinStart(idx);
        return;
    }

    // A cache miss is provisional for an explicit join. Keep GET 21 and KEV 9
    // pending through the rescan and the subsequent joinStart(). Autonomous
    // retries have no outstanding request and still report the miss directly.
    if (!wantMissingSince_) wantMissingSince_ = ticks_ ? ticks_ : 1;
    wantMissingResult_ = targetSeen ? MTK_JOIN_SECURITY : MTK_JOIN_NOT_FOUND;
    if (lastResult_ != MTK_JOIN_PENDING) lastResult_ = wantMissingResult_;
    const uint32_t interval = (ticks_ - wantMissingSince_ < kCmSurveyTicks) ? kCmRescanTicks : kCmRescanSlowTicks;
    if (ticks_ - cmLastScanAt_ >= interval) scanWanted_ = true;
    cmNextAt_ = ticks_ + 500;
}

// ---- WPA2-PSK Supplicant Glue -----------------------------------------------------------

void Core::secReset() {
    mtk_supp_clear(&supp_);
    suppActive_ = false;
    ptkInstalled_ = false;
    gtkInstalled_ = false;
    pendingTkSet_ = pendingGtkSet_ = false;
    mtk_zero(pendingTk_, sizeof(pendingTk_));
    mtk_zero(pendingGtk_, sizeof(pendingGtk_));
    pendingGtkLen_ = pendingGtkId_ = 0;
    eapolSlot_ = -1;
    eapolQHead_ = eapolQTail_ = 0;
}

void Core::secStart() {
    mtk_supp_ops ops{this, &Core::secSendEapol, &Core::secInstallPtk, &Core::secInstallGtk, &Core::secRandom};
    uint8_t own[64];
    const size_t ownLen = mtk_rsn_ie_psk(own, tgtGroup_);
    mtk_supp_init(&supp_, &ops, wantPmk_, tgtBssid_, mac_, own, ownLen, tgtRsnIe_, tgtRsnIeLen_);
    suppActive_ = true;
    ptkInstalled_ = false;
    gtkInstalled_ = false;
    portOpen_ = false;
    pendingTkSet_ = pendingGtkSet_ = false;
    eapolSlot_ = -1;
}

void Core::secQueueEapol(const uint8_t *p, uint32_t len) {
    if (len < 4 || len > MTK_EAPOL_MAX) return;
    const uint8_t next = static_cast<uint8_t>((eapolQHead_ + 1) % 4);
    if (next == eapolQTail_) return;
    eapolQ_[eapolQHead_].len = static_cast<uint16_t>(len);
    memcpy(eapolQ_[eapolQHead_].f, p, len);
    eapolQHead_ = next;
}

bool Core::pnAccept(int slot, uint64_t pn, bool samePnAllowed) {
    if (slot < 0 || slot >= 16) return true;
    if (samePnAllowed ? (pn < rxPn_[slot]) : (pn <= rxPn_[slot])) {
        ++rxPnReplays_;
        return false;
    }
    rxPn_[slot] = pn;
    return true;
}

bool Core::secInstallService() {
    if (eapolSlot_ >= 0) {
        if (txq_[kDqaDataQueue].busy[eapolSlot_] && ticks_ - eapolSentAt_ < kM4FreeWaitTicks)
            return false;
        eapolSlot_ = -1;
    }
    if (pendingTkSet_) {
        const int rc = sendAddStaKey(true, 0, pendingTk_, 16);
        mtk_zero(pendingTk_, sizeof(pendingTk_));
        pendingTkSet_ = false;
        if (rc) {
            joinTeardown(true, 15);
            joinFail(MTK_JOIN_KEY_INSTALL);
            return false;
        }
        for (int i = 0; i < 8; ++i) rxPn_[i] = 0;
        ptkInstalled_ = true;
    }
    if (pendingGtkSet_) {
        int rc = 0;
        if (pendingGtkLen_ == 16) {
            rc = sendAddStaKey(false, pendingGtkId_, pendingGtk_, 16);
        }
        mtk_zero(pendingGtk_, sizeof(pendingGtk_));
        pendingGtkSet_ = false;
        if (rc) {
            joinTeardown(true, 15);
            joinFail(MTK_JOIN_KEY_INSTALL);
            return false;
        }
        uint64_t rsc = 0;
        for (int i = 5; i >= 0; --i) rsc = (rsc << 8) | pendingGtkRsc_[i];
        for (int i = 8; i < 16; ++i) rxPn_[i] = rsc;
        gtkInstalled_ = true;
    }
    return true;
}

void Core::secService() {
    while (eapolQTail_ != eapolQHead_) {
        if (!suppActive_) {
            if (joinState_ == 3) break; // M1 arrived ahead of AssocResp
            auto &d = eapolQ_[eapolQTail_];
            eapolQTail_ = static_cast<uint8_t>((eapolQTail_ + 1) % 4);
            mtk_zero(d.f, d.len);
            continue;
        }
        auto &e = eapolQ_[eapolQTail_];
        eapolQTail_ = static_cast<uint8_t>((eapolQTail_ + 1) % 4);
        const int r = mtk_supp_rx(&supp_, e.f, e.len);
        mtk_zero(e.f, e.len);
        if (r == MTK_SUPP_ERR_IE) {
            joinTeardown(true, 17);
            joinFail(MTK_JOIN_RSN_MISMATCH);
            return;
        }
    }
    if (!suppActive_) return;
    if ((pendingTkSet_ || pendingGtkSet_) && !secInstallService()) return;
    if (joinState_ == 4 && ptkInstalled_ && supp_.state == MTK_SUPP_DONE &&
        !pendingTkSet_ && !pendingGtkSet_) {
        joinUp();
    }
}

int Core::secSendEapol(void *ctx, const uint8_t *f, size_t n, int protect) {
    auto *self = static_cast<Core *>(ctx);
    uint8_t *txBuf = self->scratch_->txWorkBuf;
    if (!self->linkUp_ || n + 8 > sizeof(self->scratch_->txWorkBuf)) return -1;
    uint8_t hdr[26]{};
    const uint32_t hdrLen = self->qosActive_ ? 26u : 24u;
    hdr[0] = self->qosActive_ ? 0x88u : 0x08u;
    hdr[1] = static_cast<uint8_t>(0x01u | (protect ? 0x40u : 0u));
    memcpy(hdr + 4, self->tgtBssid_, 6);
    memcpy(hdr + 10, self->mac_, 6);
    memcpy(hdr + 16, self->tgtBssid_, 6);
    put16(hdr + 22, static_cast<uint16_t>((++self->txSeqNo_ & 0x0fffu) << 4));

    memcpy(txBuf, kSnap, 6);
    txBuf[6] = 0x88;
    txBuf[7] = 0x8e;
    memcpy(txBuf + 8, f, n);

    uint16_t slot = 0;
    if (!self->txRaw80211(hdr, hdrLen, txBuf, static_cast<uint32_t>(8 + n),
                          true, true, true, protect != 0, &slot))
        return -1;
    self->eapolSlot_ = slot;
    self->eapolSentAt_ = self->ticks_;
    return 0;
}

int Core::secInstallPtk(void *ctx, const uint8_t tk[16]) {
    auto *self = static_cast<Core *>(ctx);
    memcpy(self->pendingTk_, tk, 16);
    self->pendingTkSet_ = true;
    return 0;
}

int Core::secInstallGtk(void *ctx, int keyid, const uint8_t *gtk, size_t gtklen, const uint8_t rsc[8]) {
    auto *self = static_cast<Core *>(ctx);
    if (gtklen != 16 && gtklen != 32) return -1;
    memcpy(self->pendingGtk_, gtk, gtklen);
    memcpy(self->pendingGtkRsc_, rsc, 8);
    self->pendingGtkLen_ = static_cast<uint8_t>(gtklen);
    self->pendingGtkId_ = static_cast<uint8_t>(keyid);
    self->pendingGtkSet_ = true;
    return 0;
}

void Core::secRandom(void *ctx, uint8_t *buf, size_t n) {
    auto *self = static_cast<Core *>(ctx);
    if (self->bus_.randomBytes) self->bus_.randomBytes(self->bus_.ctx, buf, n);
}

// ---- Periodic 1 ms Tick -----------------------------------------------------------------

void Core::tick() {
    if (!ready_ || quiesced_) return;
    ++ticks_;
    // The deadline also applies while cmService is waiting for a scan or backoff.
    if (lastResult_ == MTK_JOIN_PENDING && wantMissingSince_ && ticks_ - wantMissingSince_ >= kCmSurveyTicks)
        lastResult_ = wantMissingResult_;
    pollHardware();
    if (fwDead_) return;
    if (ticks_ % 1000 == 0) bssAge();
    if (countryPending_ && !joinState_ && !scanRunning_) {
        countryPending_ = false;
        if (larEnabled_) sendMccUpdate(countryWanted_);
    }
    secService();
    joinService();
    scanService();
    cmService();
}

// ---- Front-End & WTL v6 Ops Implementation ----------------------------------------------

int Core::wifiScan(bool cached, QcomMacosWifi::ScanRequest *request) {
    if (!isReady()) return -2;
    QcomMacosWifi::ScanChannels requested{};
    if (request && request->copied) {
        uint8_t domain[64];
        uint32_t n2 = 0;
        const uint32_t n = domainChannels(domain, nullptr, &n2);
        requested = QcomMacosWifi::ScanChannels::select(request->entries, request->copied, domain, n, n2);
        request->selected = requested.count;
        if (requested.count == n) requested.count = 0;
    }
    if (cached) {
        for (int i = 0; i < nBss_; ++i) {
            if (ticks_ - bss_[i].lastSeen <= QcomMacosWifi::ScanMaxAgeMs) return 0;
        }
    }
    userScanPending_ = true;
    if (scanRunning_ && !scanCovered_.count) return 0;
    if (scanCovered_.count && requested.count) {
        uint8_t missing = 0;
        for (unsigned i = 0; i < requested.count; ++i) {
            const uint8_t ch = requested.numbers[i];
            if (!scanCovered_.contains(ch)) requested.numbers[missing++] = ch;
        }
        if (!missing) return 0;
        requested.count = missing;
    }
    if (scanWanted_) scanNext_.merge(requested);
    else scanNext_ = requested;
    scanWanted_ = true;
    return 0;
}

int Core::coreScan() { return wifiScan(false, nullptr); }

int Core::coreJoin(const mtk_join_params *p) {
    if (!isReady()) return -2;
    if (!p || p->version != MTK_USER_API_VERSION || !p->ssid_len || p->ssid_len > 32) return -1;
    if (p->key_type != MTK_KEY_NONE && p->key_type != MTK_KEY_PMK) return -1;

    wantActive_ = true;
    wantHasPmk_ = (p->key_type == MTK_KEY_PMK);
    wantSsidLen_ = p->ssid_len;
    memcpy(wantSsid_, p->ssid, p->ssid_len);
    memcpy(wantBssid_, p->bssid, 6);
    if (wantHasPmk_) memcpy(wantPmk_, p->pmk, 32);
    else mtk_zero(wantPmk_, sizeof(wantPmk_));
    lastResult_ = MTK_JOIN_PENDING;
    wantMissingSince_ = 0;
    cmFails_ = 0;
    disconnectPending_ = false;
    switchPending_ = (joinState_ != 0);
    cmKick_ = true;
    cmNextAt_ = ticks_;
    return 0;
}

int Core::coreDisconnect() {
    if (!isReady()) return -2;
    disconnectPending_ = true;
    wantActive_ = false;
    return 0;
}

int Core::coreSetMac(const uint8_t m[6]) {
    if (!m || !validMac(m)) return -1;
    if (memcmp(mac_, m, 6) == 0) return 0;
    if (joinState_) joinTeardown(true, 3);
    memcpy(mac_, m, 6);
    return 0;
}

int Core::coreSetCountry(const char alpha2[2]) {
    if (!alpha2 || !alpha2[0] || !alpha2[1]) return -1;
    if (alpha2[0] == country_[0] && alpha2[1] == country_[1]) return 0;
    countryWanted_[0] = alpha2[0];
    countryWanted_[1] = alpha2[1];
    countryWanted_[2] = 0;
    countryPending_ = true;
    return 0;
}

void Core::coreStatus(mtk_status *out) const {
    memset(out, 0, sizeof(*out));
    out->version = MTK_USER_API_VERSION;
    if (joinState_ == 5) out->state = MTK_ST_CONNECTED;
    else if (joinState_ == 4) out->state = MTK_ST_HANDSHAKE;
    else if (joinState_) out->state = MTK_ST_JOINING;
    else if (scanRunning_ || userScanPending_) out->state = MTK_ST_SCANNING;
    else if (wantActive_) out->state = MTK_ST_WAITING;
    else out->state = MTK_ST_IDLE;

    out->link_up = linkUp_ ? 1 : 0;
    out->port_open = portOpen_ ? 1 : 0;
    out->security = tgtRsn_ ? MTK_SEC_RSN : MTK_SEC_OPEN;
    out->scanning = (scanRunning_ || userScanPending_) ? 1 : 0;
    out->want_active = wantActive_ ? 1 : 0;
    out->channel = tgtCh_;
    memcpy(out->bssid, tgtBssid_, 6);
    out->rssi = tgtRssi_;
    out->ssid_len = tgtSsidLen_;
    memcpy(out->ssid, tgtSsid_, tgtSsidLen_);
    out->front_end = MTK_FE_NATIVE;
    out->last_result = lastResult_;
    out->bss_count = static_cast<uint32_t>(nBss_);
    out->scans = scans_;
    out->joins = joins_;
    out->join_failures = joinFailures_;
    out->rejoins = rejoins_;
    out->m1 = supp_.m1;
    out->m2 = supp_.m2;
    out->m3 = supp_.m3;
    out->m4 = supp_.m4;
    out->g1 = supp_.g1;
    out->g2 = supp_.g2;
    out->bad_mic = supp_.bad_mic;
    out->eapol_replays = supp_.replays;
    out->rx_pn_replays = rxPnReplays_;
    out->rx_no_pn = rxNoPn_;
    out->speed = linkUp_ ? static_cast<uint64_t>(rateInfo_.max_kbps) * 1000ULL : 0;
}

int Core::coreGetBss(uint32_t index, mtk_bss_info *out) const {
    if (!out || index >= static_cast<uint32_t>(nBss_)) return -1;
    const BssEntry &b = bss_[index];
    memset(out, 0, sizeof(*out));
    memcpy(out->bssid, b.bssid, 6);
    out->channel = b.ch;
    out->rssi = b.rssi;
    out->ssid_len = b.ssidLen;
    memcpy(out->ssid, b.ssid, b.ssidLen);
    out->security = b.sec;
    out->akm = b.akm;
    out->pairwise = b.pairwise;
    out->group = b.group;
    out->flags = b.flags;
    out->probe_resp = b.probe;
    out->capability = b.cap;
    out->beacon_interval = b.bcnInt;
    out->ie_len = b.ieLen;
    out->age_ms = ticks_ - b.lastSeen;
    memcpy(out->ie, b.ie, b.ieLen);
    return 0;
}

uint32_t Core::coreChannels(uint8_t *list, uint32_t max) const {
    const uint32_t n = nRegChans_ < max ? nRegChans_ : max;
    for (uint32_t i = 0; i < n; ++i) list[i] = regChans_[i].ch;
    return n;
}

uint32_t Core::coreChannels2(mtk_chan *list, uint32_t max) const {
    const uint32_t n = nRegChans_ < max ? nRegChans_ : max;
    for (uint32_t i = 0; i < n; ++i) {
        list[i].band = regChans_[i].band;
        list[i].bw = MTK_BW_20;
        list[i].chan = list[i].center = regChans_[i].ch;
        list[i].flags = regChans_[i].flags;
    }
    return n;
}

int Core::coreGetLinkChan(mtk_chan *out) const {
    if (!out || !linkUp_ || !tgtCh_) return -2;
    out->band = (tgtCh_ <= 14) ? MTK_CHAN_2G : MTK_CHAN_5G;
    out->bw = chBw_;
    out->chan = tgtCh_;
    out->center = chCenter_ ? chCenter_ : tgtCh_;
    out->flags = 0;
    for (uint32_t i = 0; i < nRegChans_; ++i) {
        if (regChans_[i].ch == tgtCh_) { out->flags = regChans_[i].flags; break; }
    }
    return 0;
}

void Core::coreRateInfo(mtk_rate_info *out) const {
    if (!out || !out->size) return;
    const uint32_t n = out->size < sizeof(rateInfo_) ? out->size : sizeof(rateInfo_);
    mtk_rate_info tmp = rateInfo_;
    tmp.size = n;
    memcpy(out, &tmp, n);
}

void Core::coreChipInfo(mtk_chip_info *out) const {
    if (!out || !out->size) return;
    mtk_chip_info info{};
    info.size = out->size < sizeof(info) ? out->size : sizeof(info);
    info.chip_id = 0x2725;
    info.pci_device = 0x2725;
    snprintf(info.name, sizeof(info.name), "AX210");
    snprintf(info.fw_version, sizeof(info.fw_version), "%s", fw_.version);
    info.hw_bands = (sku2g_ ? MTK_CAP_2G : 0) | (sku5g_ ? MTK_CAP_5G : 0) | MTK_CAP_6G;
    info.hw_nss = skuMimoDisable_ ? 1 : 2;
    info.hw_max_bw = MTK_BW_160;
    info.hw_he = sku11ax_ ? 1 : 0;
    info.hw_eht = 0;
    info.bands = (sku2g_ ? MTK_CAP_2G : 0) | (sku5g_ ? MTK_CAP_5G : 0);
    info.nss = info.hw_nss;
    info.max_bw = MTK_BW_80;
    info.he = 0;
    info.eht = 0;
    memcpy(out, &info, info.size);
}

void Core::sampleStatus(StatusSample &out) const {
    out = {scans_, scanFails_, static_cast<uint32_t>(nBss_), rxBeacons_, rxEvents_,
           joins_, joinState_, lastResult_, tgtCh_,
           linkUp_ ? 1u : 0u, portOpen_ ? 1u : 0u, ptkInstalled_ ? 1u : 0u,
           supp_.m1, supp_.m2, supp_.m3, supp_.m4,
           txPackets_, rxPackets_, txFreed_, badAccess_, cmdFails_};
}

// ---- Ops Table Trampolines --------------------------------------------------------------

int Core::opGetMac(void *core, uint8_t mac[6]) {
    memcpy(mac, static_cast<Core *>(core)->mac_, 6);
    return 0;
}

int Core::opGetLinkInfo(void *core, mtk_link_info *out) {
    const auto *self = static_cast<const Core *>(core);
    memset(out, 0, sizeof(*out));
    out->up = self->linkUp_ ? 1 : 0;
    out->enabled = self->ready_ ? 1 : 0;
    memcpy(out->bssid, self->tgtBssid_, 6);
    out->channel = self->tgtCh_;
    out->bw = self->chBw_;
    out->center = self->chCenter_ ? self->chCenter_ : self->tgtCh_;
    out->nss = self->apNss_;
    out->ht = self->htActive_ ? 1 : 0;
    out->vht = self->vhtActive_ ? 1 : 0;
    out->aid = self->aid_;
    memcpy(out->ssid, self->tgtSsid_, self->tgtSsidLen_);
    out->speed = self->linkUp_ ? static_cast<uint64_t>(self->rateInfo_.max_kbps) * 1000ULL : 0;
    return 0;
}

int Core::opScan(void *core) { return static_cast<Core *>(core)->coreScan(); }

int Core::opResults(void *core, mtk_scan_result *out, uint32_t max, uint32_t *count) {
    const auto *self = static_cast<const Core *>(core);
    const uint32_t n = static_cast<uint32_t>(self->nBss_) < max ? static_cast<uint32_t>(self->nBss_) : max;
    for (uint32_t i = 0; i < n; ++i) {
        const BssEntry &b = self->bss_[i];
        memset(&out[i], 0, sizeof(out[i]));
        memcpy(out[i].bssid, b.bssid, 6);
        out[i].ssid_len = b.ssidLen;
        out[i].channel = b.ch;
        memcpy(out[i].ssid, b.ssid, 33);
        out[i].rssi = b.rssi;
        out[i].security = b.sec;
        out[i].akm = b.akm;
        out[i].pairwise = b.pairwise;
        out[i].group = b.group;
        out[i].flags = b.flags;
        out[i].age_ms = self->ticks_ - b.lastSeen;
    }
    if (count) *count = n;
    return 0;
}

int Core::opJoin(void *core, const mtk_join_params *p) { return static_cast<Core *>(core)->coreJoin(p); }
int Core::opDisconnect(void *core) { return static_cast<Core *>(core)->coreDisconnect(); }

int Core::opStatus(void *core, mtk_status *out) {
    static_cast<const Core *>(core)->coreStatus(out);
    return 0;
}

int Core::opGetBss(void *core, uint32_t index, mtk_bss_info *out) {
    return static_cast<const Core *>(core)->coreGetBss(index, out);
}

int Core::opGetChannels(void *core, uint8_t *list, uint32_t max, uint32_t *count) {
    *count = static_cast<const Core *>(core)->coreChannels(list, max);
    return 0;
}

int Core::opTxBytes(void *core, const uint8_t *frame, uint32_t len) {
    return static_cast<Core *>(core)->txEthernetBytes(frame, len);
}

int Core::opSetMac(void *core, const uint8_t mac[6]) { return static_cast<Core *>(core)->coreSetMac(mac); }

int Core::opGetRateInfo(void *core, mtk_rate_info *out) {
    const auto *self = static_cast<const Core *>(core);
    if (!self->linkUp_) return -2;
    self->coreRateInfo(out);
    return 0;
}

int Core::opSetCountry(void *core, const char alpha2[2]) {
    return static_cast<Core *>(core)->coreSetCountry(alpha2);
}

int Core::opGetChipInfo(void *core, mtk_chip_info *out) {
    static_cast<const Core *>(core)->coreChipInfo(out);
    return 0;
}

int Core::opGetChannels2(void *core, mtk_chan *list, uint32_t max, uint32_t *count) {
    *count = static_cast<const Core *>(core)->coreChannels2(list, max);
    return 0;
}

int Core::opGetLinkChan(void *core, mtk_chan *out) {
    return static_cast<const Core *>(core)->coreGetLinkChan(out);
}

const mtk_core_ops_v6 Core::kOps = {
    { // v5
        { // v4
            { // v3
                { // v2
                    { // v1
                        MTK_CORE_API_V6,
                        sizeof(mtk_core_ops_v6),
                        &Core::opSetCallbacks,
                        &Core::opTx,
                        &Core::opSetEnabled,
                        &Core::opGetMac,
                        &Core::opGetLinkInfo,
                    },
                    &Core::opScan,
                    &Core::opResults,
                    &Core::opJoin,
                    &Core::opDisconnect,
                    &Core::opStatus,
                },
                &Core::opSetMode,
                &Core::opGetBss,
                &Core::opGetChannels,
                &Core::opTxBytes,
            },
            &Core::opSetMac,
        },
        &Core::opGetRateInfo,
        &Core::opSetCountry,
    },
    &Core::opGetChipInfo,
    &Core::opGetChannels2,
    &Core::opGetLinkChan,
};

} // namespace QcomMacosAx210
