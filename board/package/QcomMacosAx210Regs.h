// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Intel AX210 (TyP / GfP, PCI 8086:2725) registers, Gen3 Context Info,
// TFH/RFH DMA descriptors, and MVM firmware command wire layouts.
// Derived from OpenBSD sys/dev/pci/if_iwxreg.h (ISC, Intel Corporation & OpenBSD).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace QcomMacosAx210 {

// ---- CSR / HBUS / PRPH / RFH register offsets -------------------------------------------

constexpr uint32_t kCsrHwIfConfigReg = 0x000;
constexpr uint32_t kCsrCtxtInfoBootCtrl = 0x000;
constexpr uint32_t kCsrIntCoalescing = 0x004;
constexpr uint32_t kCsrIntPeriodicReg = 0x005;
constexpr uint32_t kCsrInt = 0x008;
constexpr uint32_t kCsrIntMask = 0x00c;
constexpr uint32_t kCsrFhIntStatus = 0x010;
constexpr uint32_t kCsrReset = 0x020;
constexpr uint32_t kCsrGpCntrl = 0x024;
constexpr uint32_t kCsrHwRev = 0x028;
constexpr uint32_t kCsrGioReg = 0x03c;
constexpr uint32_t kCsrUcodeDrvGp1 = 0x054;
constexpr uint32_t kCsrUcodeDrvGp1Set = 0x058;
constexpr uint32_t kCsrUcodeDrvGp1Clr = 0x05c;
constexpr uint32_t kCsrMboxSetReg = 0x088;
constexpr uint32_t kCsrHwRfId = 0x09c;
constexpr uint32_t kCsrDramIntTblReg = 0x0a0;
constexpr uint32_t kCsrMacShadowRegCtrl = 0x0a8;
constexpr uint32_t kCsrLtrLongValAd = 0x0d4;
constexpr uint32_t kCsrGioChickenBits = 0x100;
constexpr uint32_t kCsrCtxtInfoAddr = 0x118;
constexpr uint32_t kCsrImlDataAddr = 0x120;
constexpr uint32_t kCsrImlSizeAddr = 0x128;
constexpr uint32_t kCsrDbgHpetMemReg = 0x240;
constexpr uint32_t kCsrDbgLinkPwrMgmtReg = 0x250;
constexpr uint32_t kCsrMacAddrBase = 0x380;
constexpr uint32_t kCsrMacAddr0Otp = kCsrMacAddrBase + 0x00;
constexpr uint32_t kCsrMacAddr1Otp = kCsrMacAddrBase + 0x04;
constexpr uint32_t kCsrMacAddr0Strap = kCsrMacAddrBase + 0x08;
constexpr uint32_t kCsrMacAddr1Strap = kCsrMacAddrBase + 0x0c;

constexpr uint32_t kHbusBase = 0x400;
constexpr uint32_t kHbusTargMemRaddr = kHbusBase + 0x00c;
constexpr uint32_t kHbusTargMemWaddr = kHbusBase + 0x010;
constexpr uint32_t kHbusTargMemWdat = kHbusBase + 0x018;
constexpr uint32_t kHbusTargMemRdat = kHbusBase + 0x01c;
constexpr uint32_t kHbusTargPrphWaddr = kHbusBase + 0x044;
constexpr uint32_t kHbusTargPrphRaddr = kHbusBase + 0x048;
constexpr uint32_t kHbusTargPrphWdat = kHbusBase + 0x04c;
constexpr uint32_t kHbusTargPrphRdat = kHbusBase + 0x050;
constexpr uint32_t kHbusTargWrptr = kHbusBase + 0x060;
constexpr uint32_t kRfhQ0FrbdcbWidxTrg = 0x1c80;

// AX210 UMAC peripheral window adds 0x300000 to PRPH addresses.
constexpr uint32_t kPrphAddrMask = 0x00ffffffu;
constexpr uint32_t kUmacPrphOffset = 0x00300000u;
constexpr uint32_t kHpmDebug = 0xa03440u;
constexpr uint32_t kPersistenceBit = 1u << 12;
constexpr uint32_t kPregPrphWprot22000 = 0xa04d00u;
constexpr uint32_t kPregWfpmAccess = 1u << 12;
constexpr uint32_t kUregChick = 0xa05c00u;
constexpr uint32_t kUregChickMsiEnable = 1u << 24;
constexpr uint32_t kUregChickMsixEnable = 1u << 25;
constexpr uint32_t kUregDoorbellToIsr6 = 0xa05c04u;
constexpr uint32_t kUregDoorbellToIsr6Pnvm = 1u << 20;
constexpr uint32_t kUregCpuInitRun = 0xa05c44u;
constexpr uint32_t kRfhGenStatusGen3 = 0xa07824u;
constexpr uint32_t kRfhRxfDmaCfgGen3 = 0xa07880u;
constexpr uint32_t kRxfDmaIdle = 1u << 29;

// CSR bitfields.
constexpr uint32_t kCsrAutoFuncBootEna = 1u << 1;
constexpr uint32_t kCsrHwIfHapWakeL1a = 0x00080000u;
constexpr uint32_t kCsrHwIfNicReady = 0x00400000u;
constexpr uint32_t kCsrHwIfPrepare = 0x08000000u;
constexpr uint32_t kCsrHwIfEnablePme = 0x10000000u;
constexpr uint32_t kCsrMboxOsAlive = 0x20u;
constexpr uint32_t kCsrDbgLinkPwrMgmtDisabled = 0x80000000u;
constexpr uint32_t kCsrGioL0sDisabled = 0x00000002u;
constexpr uint32_t kCsrGioChickenL1aNoL0sRx = 0x00800000u;
constexpr uint32_t kCsrDbgHpetMemVal = 0xffff0000u;
constexpr uint32_t kCsrResetSwReset = 0x00000080u;
constexpr uint32_t kCsrResetMasterDisabled = 0x00000100u;
constexpr uint32_t kCsrResetStopMaster = 0x00000200u;
constexpr uint32_t kCsrGpMacClockReady = 0x00000001u;
constexpr uint32_t kCsrGpInitDone = 0x00000004u;
constexpr uint32_t kCsrGpMacAccessReq = 0x00000008u;
constexpr uint32_t kCsrGpGoingToSleep = 0x00000010u;
constexpr uint32_t kCsrGpHwRfKillSw = 0x08000000u;
constexpr uint32_t kCsrUcodeSwBitRfkill = 0x00000002u;
constexpr uint32_t kCsrUcodeCmdBlocked = 0x00000004u;

constexpr uint8_t kHostIntTimeoutDef = 0x40;
constexpr uint8_t kCsrIntPeriodicDis = 0x00;

constexpr uint32_t kCsrIntBitAlive = 1u << 0;
constexpr uint32_t kCsrIntBitWakeup = 1u << 1;
constexpr uint32_t kCsrIntBitSwRx = 1u << 3;
constexpr uint32_t kCsrIntBitCtKill = 1u << 6;
constexpr uint32_t kCsrIntBitRfKill = 1u << 7;
constexpr uint32_t kCsrIntBitSwErr = 1u << 25;
constexpr uint32_t kCsrIntBitScd = 1u << 26;
constexpr uint32_t kCsrIntBitFhTx = 1u << 27;
constexpr uint32_t kCsrIntBitRxPeriodic = 1u << 28;
constexpr uint32_t kCsrIntBitHwErr = 1u << 29;
constexpr uint32_t kCsrIntBitFhRx = 1u << 31;

constexpr uint32_t kCsrFhIntRxMask = (1u << 30) | (1u << 17) | (1u << 16);
constexpr uint32_t kCsrFhIntTxMask = (1u << 1) | (1u << 0);
constexpr uint32_t kCsrIniSetMask =
    kCsrIntBitFhRx | kCsrIntBitHwErr | kCsrIntBitFhTx |
    kCsrIntBitSwErr | kCsrIntBitRfKill | kCsrIntBitSwRx |
    kCsrIntBitWakeup | kCsrIntBitAlive | kCsrIntBitRxPeriodic;

constexpr uint32_t kCsrLtrLong250Us =
    0x80000000u | ((2u << 24) & 0x1c000000u) | ((250u << 16) & 0x03ff0000u) |
    0x00008000u | ((2u << 8) & 0x00001c00u) | (250u & 0x000003ffu);

inline uint16_t hwRevType(uint32_t rev) { return static_cast<uint16_t>((rev & 0x000fff0u) >> 4); }
inline uint8_t hwRevStep(uint32_t rev) { return static_cast<uint8_t>((rev & 0x000000cu) >> 2); }
inline uint16_t hwRfIdType(uint32_t rf) { return static_cast<uint16_t>((rf & 0x0fff000u) >> 12); }

// CSR_HW_REV on AX210 (TyP) is 0x0000042x; hwRevType() = (rev & 0xfff0) >> 4 = 0x42.
constexpr uint16_t kHwRevTypeTy = 0x0042;

// ---- Firmware TLV constants -------------------------------------------------------------

constexpr uint32_t kTlvUcodeMagic = 0x0a4c5749u; // "IWL\n"
constexpr uint32_t kCpu1Cpu2Sep = 0xffffccccu;
constexpr uint32_t kPagingSep = 0xaaaabbbbu;
constexpr uint32_t kPnvmSep = 0xddddeeeeu;

constexpr uint32_t kTlvFlags = 18;
constexpr uint32_t kTlvSecRt = 19;
constexpr uint32_t kTlvPhySku = 23;
constexpr uint32_t kTlvApiChangesSet = 29;
constexpr uint32_t kTlvEnabledCapa = 30;
constexpr uint32_t kTlvNScanChannels = 31;
constexpr uint32_t kTlvFwVersion = 36;
constexpr uint32_t kTlvCmdVersions = 48;
constexpr uint32_t kTlvIml = 52;
constexpr uint32_t kTlvHwType = 58;
constexpr uint32_t kTlvPnvmVersion = 62;
constexpr uint32_t kTlvPnvmSku = 64;

constexpr uint32_t kApiWifiMccUpdate = 9;
constexpr uint32_t kApiRegulatoryNvmInfo = 48;
constexpr uint32_t kApiReducedScanConfig = 56;
constexpr uint32_t kApiSmartFifoOffload = 53;
constexpr uint32_t kApiScanExtChanVer = 58;

constexpr uint32_t kCapaLarSupport = 1;
constexpr uint32_t kCapaDsParamSetIe = 9;
constexpr uint32_t kCapaDqaSupport = 12;
constexpr uint32_t kCapaLarMultiMcc = 29;
constexpr uint32_t kCapaFragmentedPnvm = 32;
constexpr uint32_t kCapaBindingCdb = 39;
constexpr uint32_t kCapaCdbSupport = 40;
constexpr uint32_t kCapaUltraHbChannels = 48;
constexpr uint32_t kCapaCtKillByFw = 74;
constexpr uint32_t kCapaMccUpdate11ax = 89;

constexpr uint8_t kFwCmdVerUnknown = 99;

// ---- Ring sizing (fits cleanly inside Q8B's 4 MiB <4 GiB DMA pool) ----------------------

constexpr uint32_t kRxRingCount = 256;       // 256 * 4 KiB = 1 MiB, mcr_size = 8
constexpr uint32_t kRxBufSize = 4096;
constexpr uint32_t kTxRingCount = 128;       // mtr_size / cb_size = log2(128) - 3 = 4
constexpr uint32_t kTxRingHiMark = 96;
constexpr uint32_t kMaxTfdQueueSizeGen3 = 65536;
constexpr uint32_t kBcTblEntriesGen3 = 1024;
constexpr uint32_t kMaxDramEntry = 64;
constexpr uint32_t kTfhNumTbs = 25;
constexpr uint32_t kFirstTbSize = 20;
constexpr uint32_t kDefCmdPayloadSize = 320;
constexpr uint32_t kMaxCmdPayloadSize = 4088;
constexpr uint16_t kMcrSize256 = 8;          // fls(256) - 1
constexpr uint16_t kMtrSize128 = 4;          // fls(128) - 1 - 3

constexpr uint32_t kPrphScratchRbSize4k = 1u << 16;
constexpr uint32_t kPrphScratchMtrMode = 1u << 17;
constexpr uint32_t kPrphScratchMtrFormat256B = 0xc0000u;

constexpr uint8_t kDqaCmdQueue = 0;
constexpr uint8_t kDqaDataQueue = 1;
constexpr uint8_t kStationId = 0;
constexpr uint8_t kMgmtTid = 15;

// ---- Firmware Command Groups & Opcodes --------------------------------------------------

constexpr uint8_t kGrpLegacy = 0x0;
constexpr uint8_t kGrpLong = 0x1;
constexpr uint8_t kGrpSystem = 0x2;
constexpr uint8_t kGrpMacConf = 0x3;
constexpr uint8_t kGrpPhyOps = 0x4;
constexpr uint8_t kGrpDataPath = 0x5;
constexpr uint8_t kGrpBtCoex = 0x9;
constexpr uint8_t kGrpRegNvm = 0xc;

constexpr uint16_t wideId(uint8_t grp, uint8_t op) {
    return static_cast<uint16_t>((static_cast<uint16_t>(grp) << 8) | op);
}

constexpr uint8_t kCmdAlive = 0x01;
constexpr uint8_t kCmdReplyError = 0x02;
constexpr uint8_t kCmdInitCompleteNotif = 0x04;
constexpr uint8_t kCmdPhyContext = 0x08;
constexpr uint8_t kCmdScanCfg = 0x0c;
constexpr uint8_t kCmdScanReqUmac = 0x0d;
constexpr uint8_t kCmdScanAbortUmac = 0x0e;
constexpr uint8_t kCmdScanCompleteUmac = 0x0f;
constexpr uint8_t kCmdAddStaKey = 0x17;
constexpr uint8_t kCmdAddSta = 0x18;
constexpr uint8_t kCmdRemoveSta = 0x19;
constexpr uint8_t kCmdTx = 0x1c;
constexpr uint8_t kCmdScdQueueCfg = 0x1d;
constexpr uint8_t kCmdTxPathFlush = 0x1e;
constexpr uint8_t kCmdMacContext = 0x28;
constexpr uint8_t kCmdBindingContext = 0x2b;
constexpr uint8_t kCmdPowerTable = 0x77;
constexpr uint8_t kCmdTxAntCfg = 0x98;
constexpr uint8_t kCmdBtConfig = 0x9b;
constexpr uint8_t kCmdMissedBeaconsNotif = 0xa2;
constexpr uint8_t kCmdMacPmPowerTable = 0xa9;
constexpr uint8_t kCmdScanIterCompleteUmac = 0xb5;
constexpr uint8_t kCmdReplyRxMpdu = 0xc1;
constexpr uint8_t kCmdBaNotif = 0xc5;
constexpr uint8_t kCmdMccUpdate = 0xc8;
constexpr uint8_t kCmdMcastFilter = 0xd0;
constexpr uint8_t kCmdReplySfCfg = 0xd1;
constexpr uint8_t kCmdBeaconFilter = 0xd2;
constexpr uint8_t kCmdLtrConfig = 0xee;

// System group (2)
constexpr uint8_t kCmdSocConfig = 0x01;
constexpr uint8_t kCmdInitExtendedCfg = 0x03;

// MAC conf group (3)
constexpr uint8_t kCmdSessionProtection = 0x05;
constexpr uint8_t kCmdSessionProtectionNotif = 0xfb;

// PHY ops group (4)
constexpr uint8_t kCmdTempReportThs = 0x04;

// Data path group (5)
constexpr uint8_t kCmdDqaEnable = 0x00;
constexpr uint8_t kCmdRlcConfig = 0x08;
constexpr uint8_t kCmdTlcMngConfig = 0x0f;
constexpr uint8_t kCmdTlcMngUpdateNotif = 0xf7;

// Regulatory & NVM group (12)
constexpr uint8_t kCmdNvmAccessComplete = 0x00;
constexpr uint8_t kCmdNvmGetInfo = 0x02;
constexpr uint8_t kCmdPnvmInitComplete = 0xfe;

constexpr uint16_t kAliveStatusOk = 0xcafe;
constexpr uint8_t kCmdFailedMsk = 0x40;
constexpr uint32_t kFhRscsrFrameSizeMsk = 0x00003fffu;
constexpr uint32_t kFhRscsrFrameInvalid = 0x55550000u;
constexpr uint32_t kFhRscsrFrameAlign = 0x40u;

constexpr uint32_t kInitNvm = 1u << 1;
constexpr uint32_t kBtCoexWifi = 0x3u;
constexpr uint32_t kSocConfigDiscrete = 1u << 0;
constexpr uint32_t kLtrCfgFeatureEnable = 1u << 0;
constexpr uint8_t kMccSourceOldFw = 0x00;
constexpr uint8_t kMccSourceGetCurrent = 0x10;
constexpr uint32_t kScanPriorityExt6 = 6;
constexpr uint8_t kScanChannelFlagOrder = 1u << 5;
constexpr uint16_t kScanGenV2PassAll = 1u << 1;
constexpr uint16_t kScanGenV2NtfyIterComplete = 1u << 2;
constexpr uint16_t kScanGenV2AdaptiveDwell = 1u << 7;
constexpr uint16_t kScanGenV2ForcePassive = 1u << 11;
constexpr uint32_t kPhyRxChainValidPos = 1;
constexpr uint32_t kPhyRxChainCntPos = 10;
constexpr uint32_t kPhyRxChainMimoCntPos = 12;
constexpr uint32_t kSessionProtectConfAssoc = 0;

constexpr uint8_t kGen2EdcaFifoBk = 1;
constexpr uint8_t kGen2EdcaFifoBe = 2;
constexpr uint8_t kGen2EdcaFifoVi = 3;
constexpr uint8_t kGen2EdcaFifoVo = 4;

constexpr uint8_t kTlcModeNonHt = 0;
constexpr uint8_t kTlcModeHt = 1;
constexpr uint8_t kTlcModeVht = 2;
constexpr uint8_t kTlcCw20 = 0;
constexpr uint8_t kTlcCw40 = 1;
constexpr uint8_t kTlcCw80 = 2;
constexpr uint8_t kTlcChainA = 1u << 0;
constexpr uint8_t kTlcChainB = 1u << 1;
constexpr uint16_t kTlcCfgFlagStbc = 1u << 0;
constexpr uint32_t kTlcNotifFlagRate = 1u << 0;

constexpr uint32_t kTxStatusMsk = 0xffu;
constexpr uint32_t kTxStatusSuccess = 0x01u;
constexpr uint32_t kTxStatusDirectDone = 0x02u;

inline uint32_t fwIdAndColor(uint32_t id, uint32_t color) {
    return (id & 0xffu) | ((color & 0xffu) << 8);
}
inline uint32_t cmdId(uint8_t op, uint8_t grp, uint8_t ver = 0) {
    return static_cast<uint32_t>(op) | (static_cast<uint32_t>(grp) << 8) |
           (static_cast<uint32_t>(ver) << 16);
}

// Context actions / constants
constexpr uint32_t kCtxtActionAdd = 1;
constexpr uint32_t kCtxtActionModify = 2;
constexpr uint32_t kCtxtActionRemove = 3;
constexpr uint32_t kCtxtInvalid = 0xffffffffu;
constexpr uint32_t kLmac24gIndex = 0;
constexpr uint32_t kLmac5gIndex = 1;

constexpr uint8_t kPhyBand5 = 0;
constexpr uint8_t kPhyBand24 = 1;
constexpr uint8_t kPhyBand6 = 2;
constexpr uint8_t kPhyWidth20 = 0;
constexpr uint8_t kPhyWidth40 = 1;
constexpr uint8_t kPhyWidth80 = 2;
constexpr uint8_t kPhyCtrl1Below = 0;
constexpr uint8_t kPhyCtrl2Below = 1;
constexpr uint8_t kPhyCtrl3Below = 2;
constexpr uint8_t kPhyCtrl4Below = 3;
constexpr uint8_t kPhyCtrl1Above = 4;
constexpr uint8_t kPhyCtrl2Above = 5;
constexpr uint8_t kPhyCtrl3Above = 6;
constexpr uint8_t kPhyCtrl4Above = 7;

constexpr uint32_t kMacTypeBssSta = 5;
constexpr uint32_t kTsfIdA = 0;
constexpr uint32_t kMacFlgShortSlot = 1u << 4;
constexpr uint32_t kMacFlgShortPreamble = 1u << 5;
constexpr uint32_t kMacFilterAcceptGrp = 1u << 2;
constexpr uint32_t kMacFilterInBeacon = 1u << 6;
constexpr uint32_t kMacQosUpdateEdca = 1u << 0;
constexpr uint32_t kMacQosTgn = 1u << 1;

constexpr uint32_t kStaFlgMaxAggShift = 19;
constexpr uint32_t kStaFlgMaxAggMsk = 0xfu << 19;
constexpr uint32_t kStaFlgAggDensMsk = 0x7u << 23;
constexpr uint32_t kStaFlgFat40 = 1u << 26;
constexpr uint32_t kStaFlgFat80 = 2u << 26;
constexpr uint32_t kStaFlgFatMsk = 3u << 26;
constexpr uint32_t kStaFlgMimo2 = 1u << 28;
constexpr uint32_t kStaFlgMimoMsk = 3u << 28;
constexpr uint8_t kStaTypeLink = 0;
constexpr uint32_t kAddStaStatusMsk = 0xffu;
constexpr uint32_t kAddStaSuccess = 0x1u;

constexpr uint16_t kStaKeyFlgCcm = 2u << 0;
constexpr uint16_t kStaKeyFlgWepKeyMap = 1u << 3;
constexpr uint16_t kStaKeyFlgKeyIdPos = 8;
constexpr uint16_t kStaKeyFlgKeyIdMsk = 3u << 8;
constexpr uint16_t kStaKeyFlgMulticast = 1u << 14;

constexpr uint16_t kTxQueueCfgEnable = 1u << 0;

constexpr uint16_t kTxFlgCmdRate = 1u << 0;
constexpr uint16_t kTxFlgEncryptDis = 1u << 1;
constexpr uint16_t kTxFlgHighPri = 1u << 2;

constexpr uint32_t kTxOffldMhSizeShift = 8;
constexpr uint32_t kTxOffldMhMask = 0x1fu;
constexpr uint32_t kTxOffldPad = 1u << 13;

// rate_n_flags v2 (AX210 -72)
constexpr uint32_t kRateModTypeMsk = 0x7u << 8;
constexpr uint32_t kRateCckMsk = 0u << 8;
constexpr uint32_t kRateLegacyOfdmMsk = 1u << 8;
constexpr uint32_t kRateHtMsk = 2u << 8;
constexpr uint32_t kRateVhtMsk = 3u << 8;
constexpr uint32_t kRateHeMsk = 4u << 8;
constexpr uint32_t kRateAntAMsk = 1u << 14;
constexpr uint32_t kRateNssPos = 4;
constexpr uint32_t kRateNssMsk = 1u << 4;
constexpr uint32_t kRateBwPos = 11;
constexpr uint32_t kRateBwMsk = 7u << 11;
constexpr uint32_t kRateSgiMsk = 1u << 20;

// RX MPDU descriptor status bits
constexpr uint32_t kRxStatusCrcOk = 1u << 0;
constexpr uint32_t kRxStatusOverrunOk = 1u << 1;
constexpr uint32_t kRxStatusMicOk = 1u << 6;
constexpr uint32_t kRxStatusSecMsk = 7u << 8;
constexpr uint32_t kRxStatusSecCcm = 2u << 8;
constexpr uint32_t kRxStatusDecDone = 1u << 11;
constexpr uint8_t kRxMflg1MicCrcLenMsk = 0xf0u;
constexpr uint8_t kRxMflg1MicCrcLenShift = 3;
constexpr uint8_t kRxMflg2Pad = 0x20u;
constexpr uint8_t kRxMflg2Amsdu = 0x40u;

// NVM flags
constexpr uint32_t kNvmChanValid = 1u << 0;
constexpr uint32_t kNvmChanActive = 1u << 3;
constexpr uint32_t kNvmChanRadar = 1u << 4;
constexpr uint32_t kNvmChanDfs = 1u << 7;
constexpr uint32_t kNvmChan40Mhz = 1u << 9;
constexpr uint32_t kNvmChan80Mhz = 1u << 10;

constexpr uint32_t kNvmSkuBand24 = 1u << 0;
constexpr uint32_t kNvmSkuBand52 = 1u << 1;
constexpr uint32_t kNvmSku11n = 1u << 2;
constexpr uint32_t kNvmSku11ac = 1u << 3;
constexpr uint32_t kNvmSku11ax = 1u << 4;
constexpr uint32_t kNvmSkuMimoDisable = 1u << 5;

constexpr uint32_t kNumChannels = 110;
constexpr uint32_t kNum2gChannels = 14;
constexpr uint32_t kNum5gChannels = 37;

constexpr uint8_t kNvmChannelsUhb[kNumChannels] = {
    // 2.4 GHz (14)
    1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
    // 5 GHz (37)
    36, 40, 44, 48, 52, 56, 60, 64, 68, 72, 76, 80, 84, 88, 92,
    96, 100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
    149, 153, 157, 161, 165, 169, 173, 177, 181,
    // 6 GHz (59)
    1, 5, 9, 13, 17, 21, 25, 29, 33, 37, 41, 45, 49, 53, 57, 61, 65, 69,
    73, 77, 81, 85, 89, 93, 97, 101, 105, 109, 113, 117, 121, 125, 129,
    133, 137, 141, 145, 149, 153, 157, 161, 165, 169, 173, 177, 181, 185,
    189, 193, 197, 201, 205, 209, 213, 217, 221, 225, 229, 233,
};

// ---- Packed Wire Structures -------------------------------------------------------------

#pragma pack(push, 1)

struct Ax210TlvUcodeHeader {
    uint32_t zero;
    uint32_t magic;
    uint8_t human_readable[64];
    uint32_t ver;
    uint32_t build;
    uint64_t ignore;
};
static_assert(sizeof(Ax210TlvUcodeHeader) == 88);

struct Ax210UcodeTlv {
    uint32_t type;
    uint32_t length;
};
static_assert(sizeof(Ax210UcodeTlv) == 8);

struct Ax210FwCmdVersion {
    uint8_t cmd;
    uint8_t group;
    uint8_t cmd_ver;
    uint8_t notif_ver;
};
static_assert(sizeof(Ax210FwCmdVersion) == 4);

struct Ax210ContextInfoDram {
    uint64_t umac_img[kMaxDramEntry];
    uint64_t lmac_img[kMaxDramEntry];
    uint64_t virtual_img[kMaxDramEntry];
};
static_assert(sizeof(Ax210ContextInfoDram) == 64 * 3 * 8);

struct Ax210PrphScratchCtrlCfg {
    // version
    uint16_t mac_id;
    uint16_t version;
    uint16_t size;
    uint16_t ver_reserved;
    // control
    uint32_t control_flags;
    uint32_t ctrl_reserved;
    // pnvm_cfg
    uint64_t pnvm_base_addr;
    uint32_t pnvm_size;
    uint32_t pnvm_reserved;
    // hwm_cfg
    uint64_t hwm_base_addr;
    uint32_t hwm_size;
    uint32_t debug_token_config;
    // rbd_cfg
    uint64_t free_rbd_addr;
    uint32_t rbd_reserved;
    // reduce_power_cfg
    uint64_t rp_base_addr;
    uint32_t rp_size;
    uint32_t rp_reserved;
};
static_assert(sizeof(Ax210PrphScratchCtrlCfg) == 76);

struct Ax210PrphScratch {
    Ax210PrphScratchCtrlCfg ctrl_cfg;
    uint32_t reserved[12];
    Ax210ContextInfoDram dram;
};
static_assert(sizeof(Ax210PrphScratch) == 76 + 48 + 1536);

struct Ax210PrphInfo {
    uint32_t boot_stage_mirror;
    uint32_t ipc_status_mirror;
    uint32_t sleep_notif;
    uint32_t reserved;
};
static_assert(sizeof(Ax210PrphInfo) == 16);

struct Ax210ContextInfoGen3 {
    uint16_t version;
    uint16_t size;
    uint32_t config;
    uint64_t prph_info_base_addr;
    uint64_t cr_head_idx_arr_base_addr;
    uint64_t tr_tail_idx_arr_base_addr;
    uint64_t cr_tail_idx_arr_base_addr;
    uint64_t tr_head_idx_arr_base_addr;
    uint16_t cr_idx_arr_size;
    uint16_t tr_idx_arr_size;
    uint64_t mtr_base_addr;
    uint64_t mcr_base_addr;
    uint16_t mtr_size;
    uint16_t mcr_size;
    uint16_t mtr_doorbell_vec;
    uint16_t mcr_doorbell_vec;
    uint16_t mtr_msi_vec;
    uint16_t mcr_msi_vec;
    uint8_t mtr_opt_header_size;
    uint8_t mtr_opt_footer_size;
    uint8_t mcr_opt_header_size;
    uint8_t mcr_opt_footer_size;
    uint16_t msg_rings_ctrl_flags;
    uint16_t prph_info_msi_vec;
    uint64_t prph_scratch_base_addr;
    uint32_t prph_scratch_size;
    uint32_t reserved;
};
static_assert(sizeof(Ax210ContextInfoGen3) == 104);

struct Ax210RxTransferDesc {
    uint16_t rbid;
    uint16_t reserved[3];
    uint64_t addr;
};
static_assert(sizeof(Ax210RxTransferDesc) == 16);

struct Ax210RxCompletionDesc {
    uint32_t reserved1;
    uint16_t rbid;
    uint8_t flags;
    uint8_t reserved2[25];
};
static_assert(sizeof(Ax210RxCompletionDesc) == 32);

struct Ax210TfhTb {
    uint16_t tb_len;
    uint64_t addr;
};
static_assert(sizeof(Ax210TfhTb) == 10);

struct Ax210TfhTfd {
    uint16_t num_tbs;
    Ax210TfhTb tbs[kTfhNumTbs];
    uint32_t pad;
};
static_assert(sizeof(Ax210TfhTfd) == 256);

struct Ax210BcTblEntry {
    uint16_t tfd_offset;
};
static_assert(sizeof(Ax210BcTblEntry) == 2);

struct Ax210CmdHdr {
    uint8_t code;
    uint8_t flags;
    uint8_t idx;
    uint8_t qid;
};
static_assert(sizeof(Ax210CmdHdr) == 4);

struct Ax210CmdHdrWide {
    uint8_t opcode;
    uint8_t group_id;
    uint8_t idx;
    uint8_t qid;
    uint16_t length;
    uint8_t reserved;
    uint8_t version;
};
static_assert(sizeof(Ax210CmdHdrWide) == 8);

struct Ax210DeviceCmd {
    union {
        struct {
            Ax210CmdHdr hdr;
            uint8_t data[kDefCmdPayloadSize];
        };
        struct {
            Ax210CmdHdrWide hdr_wide;
            uint8_t data_wide[kDefCmdPayloadSize - sizeof(Ax210CmdHdrWide) + sizeof(Ax210CmdHdr)];
        };
    };
};
static_assert(sizeof(Ax210DeviceCmd) == 324);

struct Ax210RxPacket {
    uint32_t len_n_flags;
    Ax210CmdHdr hdr;
    uint8_t data[];
};
static_assert(sizeof(Ax210RxPacket) == 8);

struct Ax210LmacAlive {
    uint32_t ucode_major;
    uint32_t ucode_minor;
    uint8_t ver_subtype;
    uint8_t ver_type;
    uint8_t mac;
    uint8_t opt;
    uint32_t timestamp;
    uint32_t dbg_ptrs[8];
};
static_assert(sizeof(Ax210LmacAlive) == 48);

struct Ax210UmacAlive {
    uint32_t umac_major;
    uint32_t umac_minor;
    uint32_t error_info_addr;
    uint32_t dbg_print_buff_addr;
};
static_assert(sizeof(Ax210UmacAlive) == 16);

struct Ax210AliveRespV6 {
    uint16_t status;
    uint16_t flags;
    Ax210LmacAlive lmac_data[2];
    Ax210UmacAlive umac_data;
    uint32_t sku_id[3];
    uint64_t imr_base_addr;
    uint32_t imr_size;
    uint32_t imr_enabled;
};
static_assert(sizeof(Ax210AliveRespV6) == 144);

struct Ax210NvmGetInfoRsp {
    // general
    uint32_t flags;
    uint16_t nvm_version;
    uint8_t board_type;
    uint8_t n_hw_addrs;
    // mac_sku
    uint32_t mac_sku_flags;
    // phy_sku
    uint32_t tx_chains;
    uint32_t rx_chains;
    // regulatory v2
    uint32_t lar_enabled;
    uint32_t n_channels;
    uint32_t channel_profile[kNumChannels];
};
static_assert(sizeof(Ax210NvmGetInfoRsp) == 28 + 110 * 4);

struct Ax210TxAntCfgCmd {
    uint32_t valid;
};

struct Ax210BtCoexCmd {
    uint32_t mode;
    uint32_t enabled_modules;
};

struct Ax210SocConfigCmd {
    uint32_t flags;
    uint32_t latency;
};

struct Ax210TempReportThsCmd {
    uint32_t num_temps;
    uint16_t thresholds[8];
};
static_assert(sizeof(Ax210TempReportThsCmd) == 20);

struct Ax210DevicePowerCmd {
    uint16_t flags;
    uint16_t reserved;
};

struct Ax210MacPowerCmd {
    uint32_t id_and_color;
    uint16_t flags;
    uint16_t keep_alive_seconds;
    uint32_t rx_data_timeout;
    uint32_t tx_data_timeout;
    uint32_t rx_data_timeout_uapsd;
    uint32_t tx_data_timeout_uapsd;
    uint8_t lprx_rssi_threshold;
    uint8_t skip_dtim_periods;
    uint16_t snooze_interval;
    uint16_t snooze_window;
    uint8_t snooze_step;
    uint8_t qndp_tid;
    uint8_t uapsd_ac_flags;
    uint8_t uapsd_max_sp;
    uint8_t heavy_tx_thld_packets;
    uint8_t heavy_rx_thld_packets;
    uint8_t heavy_tx_thld_percentage;
    uint8_t heavy_rx_thld_percentage;
    uint8_t limited_ps_threshold;
    uint8_t reserved;
};
static_assert(sizeof(Ax210MacPowerCmd) == 40);

struct Ax210MccUpdateCmd {
    uint16_t mcc;
    uint8_t source_id;
    uint8_t reserved;
    uint32_t key;
    uint32_t reserved2[5];
};
static_assert(sizeof(Ax210MccUpdateCmd) == 28);

struct Ax210MccUpdateRespV4 {
    uint32_t status;
    uint16_t mcc;
    uint16_t cap;
    uint16_t time;
    uint16_t geo_info;
    uint8_t source_id;
    uint8_t reserved[3];
    uint32_t n_channels;
    uint32_t channels[];
};
static_assert(sizeof(Ax210MccUpdateRespV4) == 20);

struct Ax210BeaconFilterCmd {
    uint32_t words[15];
};
static_assert(sizeof(Ax210BeaconFilterCmd) == 60);

struct Ax210ScanConfig {
    uint8_t enable_cam_mode;
    uint8_t enable_promiscuous_mode;
    uint8_t bcast_sta_id;
    uint8_t reserved;
    uint32_t tx_chains;
    uint32_t rx_chains;
};
static_assert(sizeof(Ax210ScanConfig) == 12);

struct Ax210ScanProbeSeg {
    uint16_t offset;
    uint16_t len;
};

struct Ax210ScanProbeReq {
    Ax210ScanProbeSeg mac_header;
    Ax210ScanProbeSeg band_data[3];
    Ax210ScanProbeSeg common_data;
    uint8_t buf[512];
};
static_assert(sizeof(Ax210ScanProbeReq) == 532);

struct Ax210SsidIe {
    uint8_t id;
    uint8_t len;
    uint8_t ssid[32];
};
static_assert(sizeof(Ax210SsidIe) == 34);

struct Ax210ScanChannelCfgUmac {
    uint32_t flags;
    uint8_t channel_num;
    uint8_t band;
    uint8_t iter_count;
    uint8_t iter_interval;
};
static_assert(sizeof(Ax210ScanChannelCfgUmac) == 8);

struct Ax210ScanGeneralParamsV10 {
    uint16_t flags;
    uint8_t reserved;
    uint8_t scan_start_mac_id;
    uint8_t active_dwell[2];
    uint8_t adwell_default_2g;
    uint8_t adwell_default_5g;
    uint8_t adwell_default_social_chn;
    uint8_t reserved1;
    uint16_t adwell_max_budget;
    uint32_t max_out_of_time[2];
    uint32_t suspend_time[2];
    uint32_t scan_priority;
    uint8_t passive_dwell[2];
    uint8_t num_of_fragments[2];
};
static_assert(sizeof(Ax210ScanGeneralParamsV10) == 36);

struct Ax210ScanChannelParamsV6 {
    uint8_t flags;
    uint8_t count;
    uint8_t n_aps_override[2];
    Ax210ScanChannelCfgUmac channel_config[67];
};
static_assert(sizeof(Ax210ScanChannelParamsV6) == 540);

struct Ax210ScanPeriodicParmsV1 {
    struct {
        uint16_t interval;
        uint8_t iter_count;
        uint8_t reserved;
    } schedule[2];
    uint16_t delay;
    uint16_t reserved;
};
static_assert(sizeof(Ax210ScanPeriodicParmsV1) == 12);

struct Ax210ScanProbeParamsV4 {
    Ax210ScanProbeReq preq;
    uint8_t short_ssid_num;
    uint8_t bssid_num;
    uint16_t reserved;
    Ax210SsidIe direct_scan[20];
    uint32_t short_ssid[8];
    uint8_t bssid_array[16][6];
};
static_assert(sizeof(Ax210ScanProbeParamsV4) == 532 + 4 + 680 + 32 + 96);

struct Ax210ScanReqUmacV14 {
    uint32_t uid;
    uint32_t ooc_priority;
    Ax210ScanGeneralParamsV10 general_params;
    Ax210ScanChannelParamsV6 channel_params;
    Ax210ScanPeriodicParmsV1 periodic_params;
    Ax210ScanProbeParamsV4 probe_params;
};
static_assert(sizeof(Ax210ScanReqUmacV14) == 8 + 36 + 540 + 12 + 1344);

struct Ax210ScanAbortUmac {
    uint32_t uid;
    uint32_t flags;
};

struct Ax210PhyContextCmdUhb {
    uint32_t id_and_color;
    uint32_t action;
    uint32_t channel;
    uint8_t band;
    uint8_t width;
    uint8_t ctrl_pos;
    uint8_t ci_reserved;
    uint32_t lmac_id;
    uint32_t rxchain_info;
    uint32_t dsp_cfg_flags;
    uint32_t reserved;
};
static_assert(sizeof(Ax210PhyContextCmdUhb) == 32);

struct Ax210RlcConfigCmd {
    uint32_t phy_id;
    uint32_t rx_chain_info;
    uint32_t rlc_reserved;
    uint32_t sad[4];
    uint8_t flags;
    uint8_t reserved[3];
};
static_assert(sizeof(Ax210RlcConfigCmd) == 32);

struct Ax210AcQos {
    uint16_t cw_min;
    uint16_t cw_max;
    uint8_t aifsn;
    uint8_t fifos_mask;
    uint16_t edca_txop;
};
static_assert(sizeof(Ax210AcQos) == 8);

struct Ax210MacDataSta {
    uint32_t is_assoc;
    uint32_t dtim_time;
    uint64_t dtim_tsf;
    uint32_t bi;
    uint32_t reserved1;
    uint32_t dtim_interval;
    uint32_t data_policy;
    uint32_t listen_interval;
    uint32_t assoc_id;
    uint32_t assoc_beacon_arrive_time;
    uint32_t union_tail_pad; // matches iwx_mac_data_p2p_sta (48 B) in union
};
static_assert(sizeof(Ax210MacDataSta) == 48);

struct Ax210MacCtxCmd {
    uint32_t id_and_color;
    uint32_t action;
    uint32_t mac_type;
    uint32_t tsf_id;
    uint8_t node_addr[6];
    uint16_t reserved_for_node_addr;
    uint8_t bssid_addr[6];
    uint16_t reserved_for_bssid_addr;
    uint32_t cck_rates;
    uint32_t ofdm_rates;
    uint32_t protection_flags;
    uint32_t cck_short_preamble;
    uint32_t short_slot;
    uint32_t filter_flags;
    uint32_t qos_flags;
    Ax210AcQos ac[5];
    Ax210MacDataSta sta;
};
static_assert(sizeof(Ax210MacCtxCmd) == 60 + 40 + 48);

struct Ax210BindingCmd {
    uint32_t id_and_color;
    uint32_t action;
    uint32_t macs[3];
    uint32_t phy;
    uint32_t lmac_id;
};
static_assert(sizeof(Ax210BindingCmd) == 28);

struct Ax210AddStaCmd {
    uint8_t add_modify;
    uint8_t awake_acs;
    uint16_t tid_disable_tx;
    uint32_t mac_id_n_color;
    uint8_t addr[6];
    uint16_t reserved2;
    uint8_t sta_id;
    uint8_t modify_mask;
    uint16_t reserved3;
    uint32_t station_flags;
    uint32_t station_flags_msk;
    uint8_t add_immediate_ba_tid;
    uint8_t remove_immediate_ba_tid;
    uint16_t add_immediate_ba_ssn;
    uint16_t sleep_tx_count;
    uint8_t sleep_state_flags;
    uint8_t station_type;
    uint16_t assoc_id;
    uint16_t beamform_flags;
    uint32_t tfd_queue_msk;
    uint16_t rx_ba_window;
    uint8_t sp_length;
    uint8_t uapsd_acs;
};
static_assert(sizeof(Ax210AddStaCmd) == 48);

struct Ax210RmStaCmd {
    uint8_t sta_id;
    uint8_t reserved[3];
};

struct Ax210AddStaKeyCmd {
    uint8_t sta_id;
    uint8_t key_offset;
    uint16_t key_flags;
    uint8_t key[32];
    uint8_t rx_secur_seq_cnt[16];
    uint64_t rx_mic_key;
    uint64_t tx_mic_key;
    uint64_t transmit_seq_cnt;
};
static_assert(sizeof(Ax210AddStaKeyCmd) == 76);

struct Ax210TxQueueCfgCmd {
    uint8_t sta_id;
    uint8_t tid;
    uint16_t flags;
    uint32_t cb_size;
    uint64_t byte_cnt_addr;
    uint64_t tfdq_addr;
};
static_assert(sizeof(Ax210TxQueueCfgCmd) == 24);

struct Ax210TxQueueCfgRsp {
    uint16_t queue_number;
    uint16_t flags;
    uint16_t write_pointer;
    uint16_t reserved;
};
static_assert(sizeof(Ax210TxQueueCfgRsp) == 8);

struct Ax210SessionProtCmd {
    uint32_t id_and_color;
    uint32_t action;
    uint32_t conf_id;
    uint32_t duration_tu;
    uint32_t repetition_count;
    uint32_t interval;
};
static_assert(sizeof(Ax210SessionProtCmd) == 24);

struct Ax210McastFilterCmd {
    uint8_t filter_own;
    uint8_t port_id;
    uint8_t count;
    uint8_t pass_all;
    uint8_t bssid[6];
    uint8_t reserved[2];
};
static_assert(sizeof(Ax210McastFilterCmd) == 12);

struct Ax210TlcConfigCmdV4 {
    uint8_t sta_id;
    uint8_t reserved1[3];
    uint8_t max_ch_width;
    uint8_t mode;
    uint8_t chains;
    uint8_t sgi_ch_width_supp;
    uint16_t flags;
    uint16_t non_ht_rates;
    uint16_t ht_rates[2][3];
    uint16_t max_mpdu_len;
    uint16_t max_tx_op;
};
static_assert(sizeof(Ax210TlcConfigCmdV4) == 28);

struct Ax210TlcUpdateNotif {
    uint8_t sta_id;
    uint8_t reserved[3];
    uint32_t flags;
    uint32_t rate;
    uint32_t amsdu_size;
    uint32_t amsdu_enabled;
};
static_assert(sizeof(Ax210TlcUpdateNotif) == 20);

struct Ax210TxCmdGen3 {
    uint16_t len;
    uint16_t flags;
    uint32_t offload_assist;
    uint32_t pn_low;
    uint16_t pn_high;
    uint16_t aux_info;
    uint32_t rate_n_flags;
    uint8_t reserved[8];
    uint8_t hdr[];
};
static_assert(sizeof(Ax210TxCmdGen3) == 28);

struct Ax210TxPathFlushCmd {
    uint32_t sta_id;
    uint16_t tid_mask;
    uint16_t reserved;
};
static_assert(sizeof(Ax210TxPathFlushCmd) == 8);

struct Ax210RxMpduDescV3 {
    uint32_t filter_match;
    uint32_t rss_hash;
    uint32_t partial_hash;
    uint16_t raw_xsum;
    uint16_t reserved_xsum;
    uint32_t rate_n_flags;
    uint8_t energy_a;
    uint8_t energy_b;
    uint8_t channel;
    uint8_t mac_context;
    uint32_t gp2_on_air_rise;
    uint32_t tsf_on_air_rise0;
    uint32_t tsf_on_air_rise1;
    uint32_t reserved[2];
};
static_assert(sizeof(Ax210RxMpduDescV3) == 44);

struct Ax210RxMpduDesc {
    uint16_t mpdu_len;
    uint8_t mac_flags1;
    uint8_t mac_flags2;
    uint8_t amsdu_info;
    uint16_t phy_info;
    uint8_t mac_phy_idx;
    uint16_t raw_csum;
    uint16_t l3l4_flags;
    uint32_t status;
    uint32_t reorder_data;
    Ax210RxMpduDescV3 v3;
};
static_assert(sizeof(Ax210RxMpduDesc) == 64);

struct Ax210ErrorResp {
    uint32_t error_type;
    uint8_t cmd_id;
    uint8_t reserved1;
    uint16_t bad_cmd_seq_num;
    uint32_t error_service;
    uint64_t timestamp;
};
static_assert(sizeof(Ax210ErrorResp) == 20);

struct Ax210CmdResponse {
    uint32_t status;
};
static_assert(sizeof(Ax210CmdResponse) == 4);

struct Ax210InitExtendedCfgCmd {
    uint32_t init_flags;
};
static_assert(sizeof(Ax210InitExtendedCfgCmd) == 4);

struct Ax210NvmAccessCompleteCmd {
    uint32_t reserved;
};
static_assert(sizeof(Ax210NvmAccessCompleteCmd) == 4);

struct Ax210NvmGetInfoCmd {
    uint32_t reserved;
};
static_assert(sizeof(Ax210NvmGetInfoCmd) == 4);

struct Ax210LtrConfigCmd {
    uint32_t flags;
    uint32_t static_long;
    uint32_t static_short;
    uint32_t ltr_cfg_values[4];
    uint32_t ltr_short_idle_timeout;
};
static_assert(sizeof(Ax210LtrConfigCmd) == 32);

struct Ax210AggTxStatus {
    uint16_t status;
    uint16_t sequence;
};
static_assert(sizeof(Ax210AggTxStatus) == 4);

struct Ax210TxResp {
    uint8_t frame_count;
    uint8_t bt_kill_count;
    uint8_t failure_rts;
    uint8_t failure_frame;
    uint32_t initial_rate;
    uint16_t wireless_media_time;
    uint8_t pa_status;
    uint8_t pa_integ_res_a[3];
    uint8_t pa_integ_res_b[3];
    uint8_t pa_integ_res_c[3];
    uint16_t measurement_req_id;
    uint8_t reduced_tpc;
    uint8_t reserved;
    uint32_t tfd_info;
    uint16_t seq_ctl;
    uint16_t byte_cnt;
    uint8_t tlc_info;
    uint8_t ra_tid;
    uint16_t frame_ctrl;
    uint16_t tx_queue;
    uint16_t reserved2;
    Ax210AggTxStatus status;
};
static_assert(sizeof(Ax210TxResp) == 44);

struct Ax210UmacScanComplete {
    uint32_t uid;
    uint8_t last_schedule;
    uint8_t last_iter;
    uint8_t status;
    uint8_t ebs_status;
    uint32_t time_from_last_iter;
    uint32_t reserved;
};
static_assert(sizeof(Ax210UmacScanComplete) == 16);

struct Ax210SessionProtNotif {
    uint32_t mac_id;
    uint32_t status;
    uint32_t start;
    uint32_t conf_id;
};
static_assert(sizeof(Ax210SessionProtNotif) == 16);

struct Ax210MissedBeaconsNotif {
    uint32_t mac_id;
    uint32_t consec_missed_beacons_since_last_rx;
    uint32_t consec_missed_beacons;
    uint32_t num_expected_beacons;
    uint32_t num_recvd_beacons;
};
static_assert(sizeof(Ax210MissedBeaconsNotif) == 20);

#pragma pack(pop)

} // namespace QcomMacosAx210
