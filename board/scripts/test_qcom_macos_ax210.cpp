// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Host ASan/UBSan test for Intel AX210 firmware TLV parsing, Gen3 boot,
// PNVM/NVM/MVM init, UMAC scan, WPA2-PSK 4-way handshake, CCMP TX/RX,
// replay protection, and clean DMA teardown.
#include "../package/QcomMacosAx210Core.h"
#include "../package/QcomMacosWifiJoin.h"
#include "MtkCrypto.h"

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace QcomMacosAx210;

namespace {

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}
inline uint32_t rd32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}
inline void wr16(uint8_t *p, uint16_t v) { p[0] = v & 0xffu; p[1] = v >> 8; }
inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = v & 0xffu; p[1] = (v >> 8) & 0xffu; p[2] = (v >> 16) & 0xffu; p[3] = (v >> 24) & 0xffu;
}
inline void wr16be(uint8_t *p, uint16_t v) { p[0] = v >> 8; p[1] = v & 0xffu; }

bool readFile(const char *path, std::vector<uint8_t> &out) {
    FILE *fp = std::fopen(path, "rb");
    if (!fp) return false;
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    if (sz <= 0) { std::fclose(fp); return false; }
    std::fseek(fp, 0, SEEK_SET);
    out.resize(static_cast<size_t>(sz));
    const size_t n = std::fread(out.data(), 1, out.size(), fp);
    std::fclose(fp);
    return n == out.size();
}

void appendTlv(std::vector<uint8_t> &buf, uint32_t type, const void *data, uint32_t len) {
    uint8_t hdr[8];
    wr32(hdr, type);
    wr32(hdr + 4, len);
    buf.insert(buf.end(), hdr, hdr + 8);
    if (len) {
        const auto *p = static_cast<const uint8_t *>(data);
        buf.insert(buf.end(), p, p + len);
    }
    while (buf.size() & 3u) buf.push_back(0);
}

std::vector<uint8_t> buildSyntheticUcode() {
    std::vector<uint8_t> img(sizeof(Ax210TlvUcodeHeader), 0);
    wr32(img.data() + 4, kTlvUcodeMagic);
    const uint32_t fwVer[3] = {72, 0xa764baacU, 0};
    appendTlv(img, kTlvFwVersion, fwVer, sizeof(fwVer));
    const uint32_t phySku = 0x00330018u;
    appendTlv(img, kTlvPhySku, &phySku, 4);
    const uint32_t nScan = 67;
    appendTlv(img, kTlvNScanChannels, &nScan, 4);
    const uint32_t api0[2] = {0, (1u << kApiWifiMccUpdate)};
    const uint32_t api1[2] = {1, (1u << (kApiRegulatoryNvmInfo - 32)) |
                                 (1u << (kApiSmartFifoOffload - 32)) |
                                 (1u << (kApiReducedScanConfig - 32)) |
                                 (1u << (kApiScanExtChanVer - 32))};
    appendTlv(img, kTlvApiChangesSet, api0, 8);
    appendTlv(img, kTlvApiChangesSet, api1, 8);
    const uint32_t cap0[2] = {0, (1u << kCapaLarSupport) | (1u << kCapaDsParamSetIe)};
    const uint32_t cap1[2] = {1, (1u << (kCapaBindingCdb - 32)) | (1u << (kCapaUltraHbChannels - 32))};
    const uint32_t cap2[2] = {2, (1u << (kCapaCtKillByFw - 64)) | (1u << (kCapaMccUpdate11ax - 64))};
    appendTlv(img, kTlvEnabledCapa, cap0, 8);
    appendTlv(img, kTlvEnabledCapa, cap1, 8);
    appendTlv(img, kTlvEnabledCapa, cap2, 8);
    const Ax210FwCmdVersion vers[] = {
        {kCmdAlive, kGrpLegacy, 0, 6},
        {kCmdPhyContext, kGrpLong, 3, 0},
        {kCmdScanCfg, kGrpLong, 5, 0},
        {kCmdScanReqUmac, kGrpLong, 15, 0},
        {kCmdTx, kGrpLong, 10, 7},
        {kCmdRlcConfig, kGrpDataPath, 2, 0},
        {kCmdTlcMngConfig, kGrpDataPath, 4, 0},
        {kCmdTlcMngUpdateNotif, kGrpDataPath, 0, 3},
    };
    appendTlv(img, kTlvCmdVersions, vers, sizeof(vers));
    std::vector<uint8_t> iml(256, 0x5a);
    appendTlv(img, kTlvIml, iml.data(), static_cast<uint32_t>(iml.size()));
    std::vector<uint8_t> sec(68, 0x11);
    wr32(sec.data(), 0x00000000u);
    appendTlv(img, kTlvSecRt, sec.data(), static_cast<uint32_t>(sec.size()));
    uint32_t sep = kCpu1Cpu2Sep;
    appendTlv(img, kTlvSecRt, &sep, 4);
    wr32(sec.data(), 0x00010000u);
    appendTlv(img, kTlvSecRt, sec.data(), static_cast<uint32_t>(sec.size()));
    sep = kPagingSep;
    appendTlv(img, kTlvSecRt, &sep, 4);
    wr32(sec.data(), 0x00020000u);
    appendTlv(img, kTlvSecRt, sec.data(), static_cast<uint32_t>(sec.size()));
    return img;
}

std::vector<uint8_t> buildSyntheticPnvm(const uint32_t sku[3], uint16_t macType, uint16_t rfType) {
    std::vector<uint8_t> buf;
    appendTlv(buf, kTlvPnvmSku, sku, 12);
    uint32_t ver = 0x12345678u;
    appendTlv(buf, kTlvPnvmVersion, &ver, 4);
    uint16_t hw[2] = {macType, rfType};
    appendTlv(buf, kTlvHwType, hw, 4);
    uint8_t sec[20]{};
    wr32(sec, 0);
    memset(sec + 4, 0xab, 16);
    appendTlv(buf, kTlvSecRt, sec, sizeof(sec));
    return buf;
}

// Synthetic AX210 Gen3 hardware + AP + WPA2-PSK authenticator emulator.
struct FakeAx210 {
    struct AllocRec {
        std::vector<uint8_t> mem;
        uint64_t pa;
    };
    std::map<uint64_t, AllocRec *> allocs;
    uint64_t nextPa = 0x90000000ULL;
    size_t peakDmaBytes = 0;
    size_t curDmaBytes = 0;

    // CSR / PRPH state
    uint32_t csrHwIfCfg = 0;
    uint32_t csrInt = 0;
    uint32_t csrIntMask = 0;
    uint32_t csrFhInt = 0;
    uint32_t csrReset = 0;
    uint32_t csrGpCntrl = 0;
    uint32_t csrHwRev = 0x00000420u;     // TyP (hwRevType = 0x0042)
    uint32_t csrHwRfId = 0x0010d000u;    // GfP (hwRfIdType = 0x010d)
    uint32_t csrLtr = 0;
    uint32_t csrBootCtrl = 0;
    uint64_t ctxtInfoPa = 0;
    uint64_t imlPa = 0;
    uint32_t imlSize = 0;
    uint32_t prphRaddr = 0;
    uint32_t prphWaddr = 0;
    uint32_t uregChick = 0;
    uint32_t rfhRxfDmaCfg = 1;
    bool busMaster = false;
    bool rfhArmed = false;

    uint32_t skuId[3] = {0x00000001u, 0x00000002u, 0x00000003u};
    uint8_t hwMac[6] = {0x3c, 0x58, 0xc2, 0x11, 0x22, 0x33};
    uint8_t apBssid[6] = {0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x01};
    uint8_t staMac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    uint8_t pmk[32]{};
    uint8_t anonce[32]{};
    uint8_t snonce[32]{};
    uint8_t ptk[48]{};
    uint8_t gtk[16]{};
    uint8_t apRsnIe[22]{};
    uint8_t installedPtk[16]{};
    uint8_t installedGtk[16]{};
    bool ptkInstalled = false;
    bool gtkInstalled = false;
    bool m4Received = false;
    bool ptkInstalledBeforeM4 = false;

    // Parsed Gen3 context addresses
    uint64_t prphScratchPa = 0;
    uint64_t rxFreePa = 0;
    uint64_t rxStatPa = 0;
    uint64_t cmdDescPa = 0;
    uint64_t dataDescPa = 0;
    uint64_t dataBcPa = 0;
    uint16_t cmdTailHw = 0;
    uint16_t dataTailHw = 0;
    uint16_t rxWriteIdx = 0;

    // Telemetry / recorded actions
    std::vector<uint32_t> seenCmds;
    std::vector<std::vector<uint8_t>> rxDelivered;
    std::vector<std::vector<uint8_t>> txAirData;
    bool linkUpNotified = false;
    uint32_t scanDoneCount = 0;
    Ax210ScanReqUmacV14 lastScan{};
    bool omitChannel11 = false;
    bool suppressBeacons = false;
    bool rlcV2Seen = false;
    bool tlcV4Seen = false;
    bool authRx = false;
    bool assocRx = false;
    bool deauthRx = false;
    bool phyRemoved = false;
    bool macRemoved = false;
    bool bindingRemoved = false;
    bool staRemoved = false;

    uint8_t *paToVa(uint64_t pa, size_t len) {
        for (auto &kv : allocs) {
            const uint64_t base = kv.first;
            const size_t sz = kv.second->mem.size();
            if (pa >= base && pa + len <= base + sz)
                return kv.second->mem.data() + (pa - base);
        }
        return nullptr;
    }

    void pushRxPacket(uint8_t qid, uint8_t idx, uint8_t flags, uint8_t op,
                      const void *payload, uint32_t payLen) {
        auto *freeDescs = reinterpret_cast<Ax210RxTransferDesc *>(
            paToVa(rxFreePa, kRxRingCount * sizeof(Ax210RxTransferDesc)));
        assert(freeDescs);
        const uint16_t slot = static_cast<uint16_t>(rxWriteIdx % kRxRingCount);
        const uint64_t bufPa = freeDescs[slot].addr;
        uint8_t *buf = paToVa(bufPa, kRxBufSize);
        assert(buf);
        const uint32_t pktLen = sizeof(Ax210CmdHdr) + payLen;
        assert(sizeof(Ax210RxPacket) + payLen <= kRxBufSize);
        auto *pkt = reinterpret_cast<Ax210RxPacket *>(buf);
        pkt->len_n_flags = pktLen;
        pkt->hdr.code = op;
        pkt->hdr.flags = flags;
        pkt->hdr.idx = idx;
        pkt->hdr.qid = qid;
        if (payLen && payload) memcpy(pkt->data, payload, payLen);

        rxWriteIdx = static_cast<uint16_t>((rxWriteIdx + 1) % kRxRingCount);
        auto *stat = reinterpret_cast<uint16_t *>(paToVa(rxStatPa, sizeof(uint16_t)));
        assert(stat);
        *stat = rxWriteIdx;
        csrInt |= kCsrIntBitFhRx;
        csrFhInt |= (1u << 16);
    }

    void injectMpdu(const uint8_t *frame, uint32_t flen, uint8_t chan, int8_t rssi,
                    uint32_t statusBits, uint8_t mflg1, uint8_t mflg2, uint8_t amsduInfo = 0) {
        std::vector<uint8_t> pay(sizeof(Ax210RxMpduDesc));
        Ax210RxMpduDesc desc{};
        desc.mpdu_len = static_cast<uint16_t>(flen);
        desc.mac_flags1 = mflg1;
        desc.mac_flags2 = mflg2;
        desc.amsdu_info = amsduInfo;
        desc.status = kRxStatusCrcOk | kRxStatusOverrunOk | statusBits;
        desc.v3.channel = chan;
        desc.v3.energy_a = static_cast<uint8_t>(-rssi);
        desc.v3.energy_b = static_cast<uint8_t>(-rssi + 2);
        desc.v3.gp2_on_air_rise = 0x10000;
        desc.v3.tsf_on_air_rise0 = 0x20000;
        memcpy(pay.data(), &desc, sizeof(desc));

        if (mflg2 & kRxMflg2Pad) {
            uint32_t hdrLen = 24;
            if ((frame[0] & 0x0cu) == 0x08 && ((frame[0] >> 4) & 0x08u)) hdrLen += 2;
            if ((statusBits & kRxStatusSecMsk) == kRxStatusSecCcm) hdrLen += 8;
            pay.insert(pay.end(), frame, frame + hdrLen);
            pay.push_back(0x00);
            pay.push_back(0x00);
            pay.insert(pay.end(), frame + hdrLen, frame + flen);
            desc.mpdu_len = static_cast<uint16_t>(flen + 2);
            memcpy(pay.data(), &desc, sizeof(desc));
        } else {
            pay.insert(pay.end(), frame, frame + flen);
        }
        pushRxPacket(0x80, 0, 0, kCmdReplyRxMpdu, pay.data(), static_cast<uint32_t>(pay.size()));
    }

    void injectBeacon(const uint8_t bssid[6], const std::string &ssid, uint8_t ch, int8_t rssi, bool wpa2) {
        if (suppressBeacons) return;
        std::vector<uint8_t> f(36, 0);
        f[0] = 0x80; // Beacon
        memset(f.data() + 4, 0xff, 6);
        memcpy(f.data() + 10, bssid, 6);
        memcpy(f.data() + 16, bssid, 6);
        wr16(f.data() + 32, 100); // Beacon interval
        wr16(f.data() + 34, wpa2 ? 0x0411u : 0x0401u);
        f.push_back(0);
        f.push_back(static_cast<uint8_t>(ssid.size()));
        f.insert(f.end(), ssid.begin(), ssid.end());
        f.push_back(3); f.push_back(1); f.push_back(ch);
        if (wpa2) {
            f.insert(f.end(), apRsnIe, apRsnIe + sizeof(apRsnIe));
            // HT Caps (26 B)
            f.push_back(45); f.push_back(26);
            std::vector<uint8_t> ht(26, 0);
            wr16(ht.data(), 0x016eu);
            ht[2] = 0x17;
            ht[3] = 0xff; ht[4] = 0xff;
            f.insert(f.end(), ht.begin(), ht.end());
            // VHT Caps (12 B) + VHT Op (5 B) on 5 GHz
            if (ch > 14) {
                f.push_back(191); f.push_back(12);
                std::vector<uint8_t> vc(12, 0);
                wr32(vc.data(), 0x03800120u);
                wr16(vc.data() + 4, 0xfffaU);
                f.insert(f.end(), vc.begin(), vc.end());
                f.push_back(192); f.push_back(5);
                f.push_back(1); // 80 MHz
                f.push_back(42); // Center ch 42 for ch 36
                f.push_back(0); f.push_back(0); f.push_back(0);
            }
            // WMM
            const uint8_t wmm[] = {0xdd, 7, 0x00, 0x50, 0xf2, 0x02, 0x01, 0x01, 0x00};
            f.insert(f.end(), wmm, wmm + sizeof(wmm));
        }
        injectMpdu(f.data(), static_cast<uint32_t>(f.size()), ch, rssi, 0, 0x20, 0);
    }

    void injectEapolM1() {
        uint8_t eapol[99]{};
        eapol[0] = 2; // 802.1X-2004
        eapol[1] = 3; // EAPOL-Key
        wr16be(eapol + 2, 95);
        eapol[4] = 2; // RSN Key Descriptor
        wr16be(eapol + 5, 0x008a); // ver=2, Pairwise, Ack
        wr16be(eapol + 7, 16);
        eapol[16] = 1; // replay = 1
        memcpy(eapol + 17, anonce, 32);

        std::vector<uint8_t> f(26 + 8 + sizeof(eapol), 0);
        f[0] = 0x88; f[1] = 0x02; // QoS Data, FromDS
        memcpy(f.data() + 4, staMac, 6);
        memcpy(f.data() + 10, apBssid, 6);
        memcpy(f.data() + 16, apBssid, 6);
        const uint8_t snap[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8e};
        memcpy(f.data() + 26, snap, 8);
        memcpy(f.data() + 34, eapol, sizeof(eapol));
        injectMpdu(f.data(), static_cast<uint32_t>(f.size()), 36, -42, 0, 0x20, kRxMflg2Pad);
    }

    void injectEapolM3() {
        // Key Data = RSN IE (22 B) + GTK KDE (24 B) + 2 B pad (0xdd 0x00) = 48 B -> wrapped 56 B
        uint8_t plain[48]{};
        memcpy(plain, apRsnIe, 22);
        plain[22] = 0xdd; plain[23] = 22;
        plain[24] = 0x00; plain[25] = 0x0f; plain[26] = 0xac; plain[27] = 0x01; // GTK KDE
        plain[28] = 0x01; // KeyID = 1
        plain[29] = 0x00;
        memcpy(plain + 30, gtk, 16);
        plain[46] = 0xdd; plain[47] = 0x00; // RFC 3394 padding

        uint8_t wrapped[56]{};
        assert(mtk_aes128_wrap(ptk + 16, plain, sizeof(plain), wrapped) == 0);

        std::vector<uint8_t> eapol(99 + sizeof(wrapped), 0);
        eapol[0] = 2; eapol[1] = 3;
        wr16be(eapol.data() + 2, static_cast<uint16_t>(95 + sizeof(wrapped)));
        eapol[4] = 2;
        wr16be(eapol.data() + 5, 0x13ca); // ver=2, Pairwise, Install, Ack, MIC, Secure, Encrypted
        wr16be(eapol.data() + 7, 16);
        eapol[16] = 2; // replay = 2
        memcpy(eapol.data() + 17, anonce, 32);
        eapol[77] = 5; // Key RSC = 5
        wr16be(eapol.data() + 97, sizeof(wrapped));
        memcpy(eapol.data() + 99, wrapped, sizeof(wrapped));
        uint8_t mic[16]{};
        mtk_eapol_mic(ptk, eapol.data(), eapol.size(), MTK_EAPOL_MIC, mic);
        memcpy(eapol.data() + MTK_EAPOL_MIC, mic, 16);

        std::vector<uint8_t> f(26 + 8 + eapol.size(), 0);
        f[0] = 0x88; f[1] = 0x02;
        memcpy(f.data() + 4, staMac, 6);
        memcpy(f.data() + 10, apBssid, 6);
        memcpy(f.data() + 16, apBssid, 6);
        const uint8_t snap[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x88, 0x8e};
        memcpy(f.data() + 26, snap, 8);
        memcpy(f.data() + 34, eapol.data(), eapol.size());
        injectMpdu(f.data(), static_cast<uint32_t>(f.size()), 36, -42, 0, 0x20, kRxMflg2Pad);
    }

    void handleHostCmd(uint16_t slot) {
        auto *desc = reinterpret_cast<Ax210TfhTfd *>(paToVa(cmdDescPa, kTxRingCount * sizeof(Ax210TfhTfd)));
        assert(desc);
        const auto &tfd = desc[slot];
        assert(tfd.num_tbs == 1 || tfd.num_tbs == 2);
        std::vector<uint8_t> raw;
        for (uint16_t i = 0; i < tfd.num_tbs; ++i) {
            uint8_t *p = paToVa(tfd.tbs[i].addr, tfd.tbs[i].tb_len);
            assert(p);
            raw.insert(raw.end(), p, p + tfd.tbs[i].tb_len);
        }
        assert(raw.size() >= sizeof(Ax210CmdHdrWide));
        Ax210CmdHdrWide hdr{};
        memcpy(&hdr, raw.data(), sizeof(hdr));
        assert(hdr.group_id != 0); // API >= 50 rejects group 0!
        assert(hdr.idx == slot && hdr.qid == kDqaCmdQueue);
        const uint8_t *pay = raw.data() + sizeof(hdr);
        const uint32_t payLen = hdr.length;
        assert(raw.size() == sizeof(hdr) + payLen);

        const uint32_t cid = cmdId(hdr.opcode, hdr.group_id, hdr.version);
        seenCmds.push_back(cid);

        if (hdr.group_id == kGrpSystem && hdr.opcode == kCmdInitExtendedCfg) {
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        } else if (hdr.group_id == kGrpRegNvm && hdr.opcode == kCmdNvmAccessComplete) {
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
            pushRxPacket(0x80, 0, kGrpLegacy, kCmdInitCompleteNotif, nullptr, 0);
        } else if (hdr.group_id == kGrpRegNvm && hdr.opcode == kCmdNvmGetInfo) {
            Ax210NvmGetInfoRsp rsp{};
            rsp.nvm_version = 0x0502;
            rsp.n_hw_addrs = 1;
            rsp.mac_sku_flags = kNvmSkuBand24 | kNvmSkuBand52 | kNvmSku11n | kNvmSku11ac | kNvmSku11ax;
            rsp.tx_chains = 0x3;
            rsp.rx_chains = 0x3;
            rsp.lar_enabled = 1;
            rsp.n_channels = kNumChannels;
            for (uint32_t i = 0; i < 11; ++i)
                rsp.channel_profile[i] = kNvmChanValid | kNvmChanActive | kNvmChan40Mhz;
            for (uint32_t i = kNum2gChannels; i < kNum2gChannels + 4; ++i)
                rsp.channel_profile[i] = kNvmChanValid | kNvmChanActive | kNvmChan40Mhz | kNvmChan80Mhz;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, &rsp, sizeof(rsp));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdMccUpdate) {
            std::vector<uint8_t> rsp(sizeof(Ax210MccUpdateRespV4) + kNumChannels * 4, 0);
            auto *h = reinterpret_cast<Ax210MccUpdateRespV4 *>(rsp.data());
            h->mcc = ('U' << 8) | 'S';
            h->n_channels = kNumChannels;
            auto *ch = reinterpret_cast<uint32_t *>(rsp.data() + sizeof(Ax210MccUpdateRespV4));
            for (uint32_t i = 0; i < 11; ++i) ch[i] = kNvmChanValid | kNvmChanActive | kNvmChan40Mhz;
            for (uint32_t i = kNum2gChannels; i < kNum2gChannels + 8; ++i)
                ch[i] = kNvmChanValid | kNvmChanActive | kNvmChan40Mhz | kNvmChan80Mhz;
            ch[0] &= ~kNvmChanActive;                // Passive channel 1
            ch[kNum2gChannels + 4] |= kNvmChanDfs;  // DFS channel 52
            if (omitChannel11) ch[10] = 0;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, rsp.data(), static_cast<uint32_t>(rsp.size()));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdScanReqUmac) {
            assert(payLen == sizeof(Ax210ScanReqUmacV14));
            memcpy(&lastScan, pay, sizeof(lastScan));
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
            // Emit 2 beacons (one 2.4 GHz open, one 5 GHz WPA2-PSK VHT80) + scan complete
            const uint8_t openBssid[6] = {0xaa, 0xbb, 0xcc, 0x00, 0x00, 0x02};
            injectBeacon(openBssid, "Q8B-Open", 6, -55, false);
            injectBeacon(apBssid, "Q8B-AX210-Test", 36, -40, true);
            Ax210UmacScanComplete sc{};
            pushRxPacket(0x80, 0, kGrpLegacy, kCmdScanCompleteUmac, &sc, sizeof(sc));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdPhyContext) {
            assert(payLen == sizeof(Ax210PhyContextCmdUhb));
            Ax210PhyContextCmdUhb c{};
            memcpy(&c, pay, sizeof(c));
            assert(c.rxchain_info == 0); // Must be 0 when RLC_CONFIG_CMD v2 is present
            if (c.action == kCtxtActionRemove) phyRemoved = true;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        } else if (hdr.group_id == kGrpDataPath && hdr.opcode == kCmdRlcConfig) {
            assert(hdr.version == 2 && payLen == sizeof(Ax210RlcConfigCmd));
            rlcV2Seen = true;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdMacContext) {
            assert(payLen == sizeof(Ax210MacCtxCmd));
            Ax210MacCtxCmd c{};
            memcpy(&c, pay, sizeof(c));
            if (c.action == kCtxtActionRemove) macRemoved = true;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdBindingContext) {
            assert(payLen == sizeof(Ax210BindingCmd));
            Ax210BindingCmd c{};
            memcpy(&c, pay, sizeof(c));
            if (c.action == kCtxtActionRemove) bindingRemoved = true;
            uint32_t st = 0;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, &st, sizeof(st));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdAddSta) {
            assert(payLen == sizeof(Ax210AddStaCmd));
            uint32_t st = kAddStaSuccess;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, &st, sizeof(st));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdRemoveSta) {
            staRemoved = true;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdScdQueueCfg) {
            assert(payLen == sizeof(Ax210TxQueueCfgCmd));
            Ax210TxQueueCfgCmd c{};
            memcpy(&c, pay, sizeof(c));
            if (c.flags & kTxQueueCfgEnable) {
                dataDescPa = c.tfdq_addr;
                dataBcPa = c.byte_cnt_addr;
                dataTailHw = 0;
            }
            Ax210TxQueueCfgRsp r{};
            r.queue_number = kDqaDataQueue;
            r.flags = c.flags;
            r.write_pointer = 0;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, &r, sizeof(r));
        } else if (hdr.group_id == kGrpDataPath && hdr.opcode == kCmdTlcMngConfig) {
            assert(payLen == sizeof(Ax210TlcConfigCmdV4));
            tlcV4Seen = true;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
            // Also send TLC_MNG_UPDATE_NOTIF (VHT80 2ss MCS9 SGI)
            Ax210TlcUpdateNotif u{};
            u.sta_id = kStationId;
            u.flags = kTlcNotifFlagRate;
            u.rate = kRateVhtMsk | (1u << kRateNssPos) | (2u << kRateBwPos) | kRateSgiMsk | 9u;
            pushRxPacket(0x80, 0, kGrpDataPath, kCmdTlcMngUpdateNotif, &u, sizeof(u));
        } else if (hdr.group_id == kGrpLong && hdr.opcode == kCmdAddStaKey) {
            assert(payLen == sizeof(Ax210AddStaKeyCmd));
            Ax210AddStaKeyCmd k{};
            memcpy(&k, pay, sizeof(k));
            if (k.key_flags & kStaKeyFlgMulticast) {
                assert(k.key_offset == 1);
                memcpy(installedGtk, k.key, 16);
                gtkInstalled = true;
            } else {
                assert(k.key_offset == 0);
                if (!m4Received) ptkInstalledBeforeM4 = true;
                memcpy(installedPtk, k.key, 16);
                ptkInstalled = true;
            }
            uint32_t st = kAddStaSuccess;
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, &st, sizeof(st));
        } else {
            pushRxPacket(0, slot, hdr.group_id, hdr.opcode, nullptr, 0);
        }
    }

    void handleDataTx(uint16_t slot, uint16_t nextHw) {
        auto *descs = reinterpret_cast<Ax210TfhTfd *>(paToVa(dataDescPa, kTxRingCount * sizeof(Ax210TfhTfd)));
        auto *bc = reinterpret_cast<Ax210BcTblEntry *>(paToVa(dataBcPa, kBcTblEntriesGen3 * sizeof(Ax210BcTblEntry)));
        assert(descs && bc);
        const auto &tfd = descs[slot];
        assert(tfd.num_tbs == 2 || tfd.num_tbs == 3);
        std::vector<uint8_t> cmdBytes;
        for (uint16_t i = 0; i < 2; ++i) {
            uint8_t *p = paToVa(tfd.tbs[i].addr, tfd.tbs[i].tb_len);
            assert(p);
            cmdBytes.insert(cmdBytes.end(), p, p + tfd.tbs[i].tb_len);
        }
        assert(cmdBytes.size() >= sizeof(Ax210CmdHdr) + sizeof(Ax210TxCmdGen3) + 24);
        Ax210TxCmdGen3 tx{};
        memcpy(&tx, cmdBytes.data() + sizeof(Ax210CmdHdr), sizeof(tx));
        assert((bc[slot].tfd_offset & 0x3fffu) == tx.len);

        const uint32_t hdrLen = ((tx.offload_assist >> kTxOffldMhSizeShift) & kTxOffldMhMask) * 2;
        const uint8_t *wh = cmdBytes.data() + sizeof(Ax210CmdHdr) + sizeof(Ax210TxCmdGen3);
        std::vector<uint8_t> body;
        if (tfd.num_tbs == 3) {
            uint8_t *p = paToVa(tfd.tbs[2].addr, tfd.tbs[2].tb_len);
            assert(p);
            body.insert(body.end(), p, p + tfd.tbs[2].tb_len);
        }
        assert(hdrLen + body.size() == tx.len);

        // Emit TX_CMD completion advancing SSN to nextHw
        std::vector<uint8_t> txResp(sizeof(Ax210TxResp) + 4, 0);
        auto *tr = reinterpret_cast<Ax210TxResp *>(txResp.data());
        tr->frame_count = 1;
        tr->status.status = kTxStatusSuccess;
        wr32(txResp.data() + sizeof(Ax210TxResp), nextHw);
        pushRxPacket(kDqaDataQueue, static_cast<uint8_t>(slot), 0, kCmdTx,
                     txResp.data(), static_cast<uint32_t>(txResp.size()));

        const uint8_t type = wh[0] & 0x0cu;
        const uint8_t subtype = (wh[0] >> 4) & 0x0fu;
        if (type == 0x00 && subtype == 0x0b) { // Auth Req -> inject Auth Resp
            authRx = true;
            uint8_t resp[30]{};
            resp[0] = 0xb0;
            memcpy(resp + 4, staMac, 6);
            memcpy(resp + 10, apBssid, 6);
            memcpy(resp + 16, apBssid, 6);
            wr16(resp + 24, 0); wr16(resp + 26, 2); wr16(resp + 28, 0);
            injectMpdu(resp, sizeof(resp), 36, -40, 0, 0x20, 0);
        } else if (type == 0x00 && subtype == 0x00) { // Assoc Req -> inject Assoc Resp + M1
            assocRx = true;
            uint8_t resp[30]{};
            resp[0] = 0x10;
            memcpy(resp + 4, staMac, 6);
            memcpy(resp + 10, apBssid, 6);
            memcpy(resp + 16, apBssid, 6);
            wr16(resp + 24, 0x0411); wr16(resp + 26, 0); wr16(resp + 28, 0xc007); // AID=7
            injectMpdu(resp, sizeof(resp), 36, -40, 0, 0x20, 0);
            injectEapolM1();
        } else if (type == 0x00 && subtype == 0x0c) { // Deauth
            deauthRx = true;
        } else if (type == 0x08 && body.size() >= 8) { // Data / EAPOL
            const uint16_t et = static_cast<uint16_t>((body[6] << 8) | body[7]);
            if (et == 0x888eu && body.size() >= 8 + 99) {
                const uint8_t *eapol = body.data() + 8;
                const size_t elen = body.size() - 8;
                const uint16_t ki = static_cast<uint16_t>((eapol[5] << 8) | eapol[6]);
                if (!(ki & MTK_KI_SECURE)) {
                    // EAPOL M2: derive PTK, verify MIC, send M3!
                    memcpy(snonce, eapol + 17, 32);
                    mtk_wpa_ptk(pmk, apBssid, staMac, anonce, snonce, ptk);
                    uint8_t mic[16]{};
                    mtk_eapol_mic(ptk, eapol, elen, MTK_EAPOL_MIC, mic);
                    assert(memcmp(mic, eapol + MTK_EAPOL_MIC, 16) == 0);
                    injectEapolM3();
                } else {
                    // EAPOL M4: verify MIC and that frame was NOT encrypted yet
                    assert((tx.flags & kTxFlgEncryptDis) != 0);
                    uint8_t mic[16]{};
                    mtk_eapol_mic(ptk, eapol, elen, MTK_EAPOL_MIC, mic);
                    assert(memcmp(mic, eapol + MTK_EAPOL_MIC, 16) == 0);
                    m4Received = true;
                }
            } else {
                // Regular encrypted data frame
                assert((wh[1] & 0x40u) != 0);
                assert((tx.flags & kTxFlgEncryptDis) == 0);
                assert((hdrLen == 26) == ((tx.offload_assist & kTxOffldPad) != 0));
                txAirData.push_back(body);
            }
        }
    }

    static uint32_t read32(void *ctx, uint32_t off) {
        auto &e = *static_cast<FakeAx210 *>(ctx);
        switch (off) {
        case kCsrHwIfConfigReg: return e.csrHwIfCfg;
        case kCsrInt: return e.csrInt;
        case kCsrIntMask: return e.csrIntMask;
        case kCsrFhIntStatus: return e.csrFhInt;
        case kCsrReset: return e.csrReset;
        case kCsrGpCntrl: return e.csrGpCntrl;
        case kCsrHwRev: return e.csrHwRev;
        case kCsrHwRfId: return e.csrHwRfId;
        case kCsrMacAddr0Strap:
            return (static_cast<uint32_t>(e.hwMac[0]) << 24) | (static_cast<uint32_t>(e.hwMac[1]) << 16) |
                   (static_cast<uint32_t>(e.hwMac[2]) << 8) | e.hwMac[3];
        case kCsrMacAddr1Strap:
            return (static_cast<uint32_t>(e.hwMac[4]) << 8) | e.hwMac[5];
        case kHbusTargPrphRdat:
            if (e.prphRaddr == ((kRfhGenStatusGen3 + kUmacPrphOffset) & kPrphAddrMask))
                return e.rfhRxfDmaCfg == 0 ? kRxfDmaIdle : 0;
            return 0;
        default: return 0;
        }
    }

    static void write32(void *ctx, uint32_t off, uint32_t val) {
        auto &e = *static_cast<FakeAx210 *>(ctx);
        switch (off) {
        case kCsrHwIfConfigReg:
            e.csrHwIfCfg = val;
            if (val & kCsrAutoFuncBootEna) e.csrBootCtrl = val;
            break;
        case kCsrInt:
            e.csrInt &= ~val;
            break;
        case kCsrIntMask:
            e.csrIntMask = val;
            break;
        case kCsrFhIntStatus:
            e.csrFhInt &= ~val;
            break;
        case kCsrReset:
            e.csrReset = val;
            if (val & kCsrResetStopMaster) e.csrReset |= kCsrResetMasterDisabled;
            break;
        case kCsrGpCntrl:
            e.csrGpCntrl = val;
            if (val & (kCsrGpInitDone | kCsrGpMacAccessReq)) e.csrGpCntrl |= kCsrGpMacClockReady;
            break;
        case kCsrLtrLongValAd:
            e.csrLtr = val;
            break;
        case kCsrCtxtInfoAddr:
            e.ctxtInfoPa = (e.ctxtInfoPa & 0xffffffff00000000ULL) | val;
            break;
        case kCsrCtxtInfoAddr + 4:
            e.ctxtInfoPa = (e.ctxtInfoPa & 0x00000000ffffffffULL) | (static_cast<uint64_t>(val) << 32);
            break;
        case kCsrImlDataAddr:
            e.imlPa = (e.imlPa & 0xffffffff00000000ULL) | val;
            break;
        case kCsrImlDataAddr + 4:
            e.imlPa = (e.imlPa & 0x00000000ffffffffULL) | (static_cast<uint64_t>(val) << 32);
            break;
        case kCsrImlSizeAddr:
            e.imlSize = val;
            break;
        case kHbusTargPrphRaddr:
            e.prphRaddr = val & kPrphAddrMask;
            break;
        case kHbusTargPrphWaddr:
            e.prphWaddr = val & kPrphAddrMask;
            break;
        case kHbusTargPrphWdat:
            if (e.prphWaddr == ((kUregChick + kUmacPrphOffset) & kPrphAddrMask)) {
                e.uregChick = val;
            } else if (e.prphWaddr == ((kRfhRxfDmaCfgGen3 + kUmacPrphOffset) & kPrphAddrMask)) {
                e.rfhRxfDmaCfg = val;
            } else if (e.prphWaddr == ((kUregCpuInitRun + kUmacPrphOffset) & kPrphAddrMask) && val == 1) {
                assert(e.busMaster);
                assert(e.csrLtr == kCsrLtrLong250Us);
                assert(e.uregChick == kUregChickMsiEnable);
                auto *ctxt = reinterpret_cast<Ax210ContextInfoGen3 *>(
                    e.paToVa(e.ctxtInfoPa, sizeof(Ax210ContextInfoGen3)));
                assert(ctxt);
                assert(ctxt->mtr_size == kMtrSize128 && ctxt->mcr_size == kMcrSize256);
                e.prphScratchPa = ctxt->prph_scratch_base_addr;
                e.rxStatPa = ctxt->cr_head_idx_arr_base_addr;
                e.cmdDescPa = ctxt->mtr_base_addr;
                auto *scratch = reinterpret_cast<Ax210PrphScratch *>(
                    e.paToVa(e.prphScratchPa, sizeof(Ax210PrphScratch)));
                assert(scratch);
                assert(scratch->ctrl_cfg.mac_id == static_cast<uint16_t>(e.csrHwRev));
                assert(scratch->dram.lmac_img[0] != 0 && scratch->dram.umac_img[0] != 0);
                e.rxFreePa = scratch->ctrl_cfg.free_rbd_addr;
                assert(e.paToVa(e.imlPa, e.imlSize) != nullptr);
                e.csrInt |= kCsrIntBitAlive;
            } else if (e.prphWaddr == ((kUregDoorbellToIsr6 + kUmacPrphOffset) & kPrphAddrMask) &&
                       (val & kUregDoorbellToIsr6Pnvm)) {
                auto *scratch = reinterpret_cast<Ax210PrphScratch *>(
                    e.paToVa(e.prphScratchPa, sizeof(Ax210PrphScratch)));
                assert(scratch && scratch->ctrl_cfg.pnvm_base_addr != 0 && scratch->ctrl_cfg.pnvm_size > 0);
                assert(e.paToVa(scratch->ctrl_cfg.pnvm_base_addr, scratch->ctrl_cfg.pnvm_size) != nullptr);
                e.pushRxPacket(0x80, 0, kGrpRegNvm, kCmdPnvmInitComplete, nullptr, 0);
            }
            break;
        case kRfhQ0FrbdcbWidxTrg:
            if (!e.rfhArmed && val == 8) {
                e.rfhArmed = true;
                Ax210AliveRespV6 alive{};
                alive.status = kAliveStatusOk;
                memcpy(alive.sku_id, e.skuId, sizeof(e.skuId));
                e.pushRxPacket(0x80, 0, kGrpLegacy, kCmdAlive, &alive, sizeof(alive));
            }
            break;
        case kHbusTargWrptr: {
            const uint8_t qid = static_cast<uint8_t>(val >> 16);
            const uint16_t hw = static_cast<uint16_t>(val & 0xffffu);
            if (qid == kDqaCmdQueue) {
                while (e.cmdTailHw != hw) {
                    e.handleHostCmd(static_cast<uint16_t>(e.cmdTailHw % kTxRingCount));
                    e.cmdTailHw = static_cast<uint16_t>((e.cmdTailHw + 1) % kMaxTfdQueueSizeGen3);
                }
            } else if (qid == kDqaDataQueue) {
                while (e.dataTailHw != hw) {
                    const uint16_t slot = static_cast<uint16_t>(e.dataTailHw % kTxRingCount);
                    e.dataTailHw = static_cast<uint16_t>((e.dataTailHw + 1) % kMaxTfdQueueSizeGen3);
                    e.handleDataTx(slot, e.dataTailHw);
                }
            }
            break;
        }
        default: break;
        }
    }

    static void write8(void *, uint32_t, uint8_t) {}
    static void delayUs(void *, uint32_t) {}
    static void sleepMs(void *, uint32_t) {}

    static bool allocDma(void *ctx, uint32_t bytes, uint32_t align, DmaBuf *out) {
        auto &e = *static_cast<FakeAx210 *>(ctx);
        if (align < 16384) align = 16384;
        const uint32_t padded = (bytes + align - 1u) & ~(align - 1u);
        auto *rec = new AllocRec();
        rec->mem.assign(padded, 0);
        e.nextPa = (e.nextPa + align - 1u) & ~static_cast<uint64_t>(align - 1u);
        rec->pa = e.nextPa;
        e.nextPa += padded;
        e.allocs[rec->pa] = rec;
        e.curDmaBytes += padded;
        if (e.curDmaBytes > e.peakDmaBytes) e.peakDmaBytes = e.curDmaBytes;
        out->va = rec->mem.data();
        out->pa = rec->pa;
        out->len = padded;
        out->handle = rec;
        return true;
    }

    static void freeDma(void *ctx, DmaBuf *buf) {
        auto &e = *static_cast<FakeAx210 *>(ctx);
        auto *rec = static_cast<AllocRec *>(buf->handle);
        if (!rec) return;
        assert(e.allocs.erase(rec->pa) == 1);
        e.curDmaBytes -= rec->mem.size();
        delete rec;
        *buf = {};
    }

    static void syncMem(void *, const DmaBuf *) {}
    static bool setBusMaster(void *ctx, bool en) {
        static_cast<FakeAx210 *>(ctx)->busMaster = en;
        return true;
    }
    static void randomBytes(void *, uint8_t *out, size_t len) {
        for (size_t i = 0; i < len; ++i) out[i] = static_cast<uint8_t>(0x30 + i);
    }
    static void deliverRx(void *ctx, const uint8_t *eth, uint32_t len) {
        static_cast<FakeAx210 *>(ctx)->rxDelivered.emplace_back(eth, eth + len);
    }
    static void onLink(void *ctx, bool up, uint64_t) {
        static_cast<FakeAx210 *>(ctx)->linkUpNotified = up;
    }
    static void onScanDone(void *ctx, int st, uint32_t) {
        if (st == 0) ++static_cast<FakeAx210 *>(ctx)->scanDoneCount;
    }
};

void testRealOrSyntheticBlobs(std::vector<uint8_t> &ucode, std::vector<uint8_t> &pnvm,
                              uint32_t skuOut[3], uint16_t &rfTypeOut) {
    const bool hasRealUcode = readFile("dl/q8b-ax210/iwlwifi-ty-a0-gf-a0-72.ucode", ucode);
    const bool hasRealPnvm = readFile("dl/q8b-ax210/iwlwifi-ty-a0-gf-a0.pnvm", pnvm);
    if (hasRealUcode && hasRealPnvm) {
        FwImage fw{};
        assert(parseUcode(ucode.data(), ucode.size(), fw));
        assert(std::string(fw.version) == "72.a764baac.0");
        assert(fw.lmacCount == 15 && fw.umacCount == 15 && fw.pagingCount == 21);
        assert(fw.imlLen == 13944);
        assert(fw.hasApi(kApiRegulatoryNvmInfo) && fw.hasApi(kApiReducedScanConfig) &&
               fw.hasApi(kApiScanExtChanVer));
        assert(fw.hasCapa(kCapaUltraHbChannels) && fw.hasCapa(kCapaCtKillByFw) &&
               !fw.hasCapa(kCapaFragmentedPnvm));
        assert(fw.cmdVer(kGrpDataPath, kCmdRlcConfig) == 2);
        assert(fw.cmdVer(kGrpLong, kCmdScanCfg) == 5);
        assert(fw.notifVer(kGrpLong, kCmdTx) == 7);

        // Extract the first SKU and HW_TYPE from real .pnvm to verify parsePnvm() on live data.
        size_t pos = 0;
        bool found = false;
        while (pos + 8 <= pnvm.size()) {
            uint32_t t = rd32(pnvm.data() + pos);
            uint32_t l = rd32(pnvm.data() + pos + 4);
            pos += 8;
            if (t == kTlvPnvmSku && l >= 12) {
                skuOut[0] = rd32(pnvm.data() + pos);
                skuOut[1] = rd32(pnvm.data() + pos + 4);
                skuOut[2] = rd32(pnvm.data() + pos + 8);
            } else if (t == kTlvHwType && l >= 4 && skuOut[0]) {
                uint16_t macT = rd16(pnvm.data() + pos);
                uint16_t rfT = rd16(pnvm.data() + pos + 2);
                if (macT == kHwRevTypeTy) {
                    rfTypeOut = rfT;
                    found = true;
                    break;
                }
            }
            pos += (l + 3u) & ~3u;
        }
        assert(found);
        PnvmMatch match{};
        assert(parsePnvm(pnvm.data(), pnvm.size(), skuOut, kHwRevTypeTy, rfTypeOut, match));
        assert(match.count > 0 && match.totalBytes > 0);
        std::printf("  real ucode (%s) + pnvm (ver=0x%08x, %u B) parsed OK\n",
                    fw.version, match.version, match.totalBytes);
    } else {
        skuOut[0] = 0x11111111u; skuOut[1] = 0x22222222u; skuOut[2] = 0x33333333u;
        rfTypeOut = 0x000du;
        ucode = buildSyntheticUcode();
        pnvm = buildSyntheticPnvm(skuOut, kHwRevTypeTy, rfTypeOut);
        std::printf("  synthetic ucode + pnvm parsed OK (real blobs not staged)\n");
    }
}

mtk_status expectJoinResult(Core &core, uint32_t result, unsigned association) {
    mtk_status status{};
    assert(Core::kOps.v5.v4.v3.v2.get_status(&core, &status) == 0);
    // GET 21 reads the status snapshot. The KEV 9 producer checks the core first.
    assert(status.last_result == result);
    assert(core.lastJoinResult() == result);
    assert(QcomMacosWifi::associationResult(status) == association);
    return status;
}

void expectScan(const Core &core, const FakeAx210 &hw, const char *target = nullptr, uint8_t onlyChannel = 0) {
    const auto &req = hw.lastScan;
    assert(bool(req.general_params.flags & kScanGenV2ForcePassive) == !target);
    const auto &direct = req.probe_params.direct_scan[0];
    if (target) {
        assert(direct.len == std::strlen(target) && !memcmp(direct.ssid, target, direct.len));
    } else {
        assert(!req.probe_params.short_ssid_num && !req.probe_params.bssid_num);
        assert(req.probe_params.preq.buf[24] == 0 && req.probe_params.preq.buf[25] == 0);
        const Ax210SsidIe empty{};
        for (const auto &entry : req.probe_params.direct_scan) assert(!memcmp(&entry, &empty, sizeof(entry)));
    }

    mtk_chan domain[64]{};
    const uint32_t n = core.coreChannels2(domain, 64);
    const auto &cp = req.channel_params;
    unsigned count = 0;
    for (uint32_t i = 0; i < n; ++i) {
        const auto &ch = domain[i];
        if (onlyChannel && ch.chan != onlyChannel) continue;
        assert(count < cp.count);
        const auto &dst = cp.channel_config[count++];
        assert(dst.channel_num == ch.chan && dst.band == (ch.band == MTK_CHAN_2G ? kPhyBand24 : kPhyBand5));
        if (ch.chan == 1) assert(ch.flags == MTK_CHAN_F_PASSIVE);
        if (ch.chan == 52) assert(ch.flags & MTK_CHAN_F_DFS);
        const bool restricted = ch.flags & (MTK_CHAN_F_PASSIVE | MTK_CHAN_F_DFS);
        assert(dst.flags == (target && !restricted ? 1u : 0u));
    }
    assert(count && count == cp.count);
}

void runScan(Core &core, FakeAx210 &hw, QcomMacosWifi::ScanRequest *request) {
    const auto scans = hw.scanDoneCount;
    assert(core.wifiScan(false, request) == 0);
    for (unsigned i = 0; i < 300 && hw.scanDoneCount == scans; ++i) core.tick();
    assert(hw.scanDoneCount == scans + 1);
}

void testHiddenBeacon(Core &core, FakeAx210 &hw) {
    mtk_bss_info before{}, after{};
    assert(core.coreGetBss(1, &before) == 0 && before.ssid_len);
    hw.injectBeacon(before.bssid, std::string(before.ssid_len, '\0'), before.channel, -51, true);
    core.tick();
    assert(core.coreGetBss(1, &after) == 0 && after.rssi == -51);
    assert(after.ssid_len == before.ssid_len && !memcmp(after.ssid, before.ssid, before.ssid_len));

    // A leading zero alone is valid in a length-delimited name.
    assert(core.coreGetBss(0, &before) == 0);
    std::string binary(sizeof(before.ssid), '\0');
    binary.back() = 1;
    hw.injectBeacon(before.bssid, binary, before.channel, -50, false);
    core.tick();
    assert(core.coreGetBss(0, &after) == 0 && after.ssid_len == binary.size());
    assert(!memcmp(after.ssid, binary.data(), binary.size()));
}

void testCandidateTimeout(Core &core, FakeAx210 &hw, uint32_t result = MTK_JOIN_NOT_FOUND) {
    constexpr unsigned surveyTicks = 20000;
    const auto scans = hw.scanDoneCount;
    core.tick();
    assert(core.wantMissingSince() == core.ticks());
    for (unsigned elapsed = 0; elapsed < surveyTicks; ++elapsed) {
        expectJoinResult(core, MTK_JOIN_PENDING, QcomMacosWifi::Pending);
        // The deadline must hold even if a scan prevents another cmPick().
        if (elapsed + 1 == surveyTicks) assert(core.coreScan() == 0);
        core.tick();
    }
    auto status = expectJoinResult(core, result, QcomMacosWifi::Failed);
    assert(status.scanning && status.want_active && !status.joins);
    assert(hw.scanDoneCount > scans);
    for (unsigned i = 0; i < 300; ++i) core.tick();
    status = expectJoinResult(core, result, QcomMacosWifi::Failed);
    assert(!status.scanning);
    assert(core.coreDisconnect() == 0);
    core.tick();
    expectJoinResult(core, MTK_JOIN_CANCELLED, QcomMacosWifi::Failed);
}

void testCandidateFilters(Core &core, FakeAx210 &hw, const char *ssid) {
    mtk_join_params target{};
    target.version = MTK_USER_API_VERSION;
    target.ssid_len = static_cast<uint8_t>(std::strlen(ssid));
    memcpy(target.ssid, ssid, target.ssid_len);
    memcpy(target.bssid, hw.apBssid, sizeof(target.bssid));
    target.key_type = MTK_KEY_NONE;
    assert(core.coreJoin(&target) == 0);
    testCandidateTimeout(core, hw, MTK_JOIN_SECURITY);

    // The same name at another BSSID cannot establish a security mismatch.
    target.bssid[5] ^= 1;
    assert(core.coreJoin(&target) == 0);
    testCandidateTimeout(core, hw);

    // Even an otherwise joinable exact match is outside this domain on 13.
    hw.injectBeacon(target.bssid, ssid, 13, -30, false);
    assert(core.coreJoin(&target) == 0);
    testCandidateTimeout(core, hw);
}

void testCandidateRescan(Core &core, FakeAx210 &hw, const char *ssid) {
    core.tick();
    assert(core.wantMissingSince() == core.ticks());

    QcomMacosWifi::ScanRequest request{};
    request.count = request.copied = 1;
    request.entries[0] = {1, 52, 0x10};
    runScan(core, hw, &request);
    assert(request.selected == 1);
    expectScan(core, hw, nullptr, 52);

    // Drop the selected channel between selection and submission, forcing
    // the fallback list to use the new domain and its probe restrictions.
    request.entries[0] = {1, 11, 0x8};
    hw.omitChannel11 = true;
    assert(core.coreSetCountry("ZZ") == 0);
    runScan(core, hw, &request);
    assert(request.selected == 1);
    expectScan(core, hw, ssid);

    const auto scans = hw.scanDoneCount;
    hw.suppressBeacons = false;
    for (unsigned i = 0; i < 6000 && hw.scanDoneCount == scans; ++i) {
        expectJoinResult(core, MTK_JOIN_PENDING, QcomMacosWifi::Pending);
        core.tick();
    }
    assert(hw.scanDoneCount == scans + 1 && !core.wantMissingSince());
    expectScan(core, hw, ssid);
    const auto status = expectJoinResult(core, MTK_JOIN_PENDING, QcomMacosWifi::Pending);
    assert(status.state == MTK_ST_JOINING && status.joins == 1);
}

void runFullDriverTest(bool delayedCandidate) {
    std::vector<uint8_t> ucode, pnvm;
    uint32_t sku[3]{};
    uint16_t rfType = 0x000du;
    testRealOrSyntheticBlobs(ucode, pnvm, sku, rfType);

    FakeAx210 hw;
    hw.suppressBeacons = delayedCandidate;
    memcpy(hw.skuId, sku, sizeof(sku));
    hw.csrHwRfId = static_cast<uint32_t>(rfType) << 12;
    mtk_rsn_ie_psk(hw.apRsnIe, 4);
    for (int i = 0; i < 32; ++i) hw.anonce[i] = static_cast<uint8_t>(0xa0 + i);
    for (int i = 0; i < 16; ++i) hw.gtk[i] = static_cast<uint8_t>(0x70 + i);
    const char *ssid = "Q8B-AX210-Test";
    const char *pass = "ax210-passphrase-2026";
    mtk_wpa_pmk(reinterpret_cast<const uint8_t *>(pass), std::strlen(pass),
                reinterpret_cast<const uint8_t *>(ssid), std::strlen(ssid), hw.pmk);

    BusOps bus{};
    bus.ctx = &hw;
    bus.read32 = FakeAx210::read32;
    bus.write32 = FakeAx210::write32;
    bus.write8 = FakeAx210::write8;
    bus.delayUs = FakeAx210::delayUs;
    bus.sleepMs = FakeAx210::sleepMs;
    bus.allocDma = FakeAx210::allocDma;
    bus.freeDma = FakeAx210::freeDma;
    bus.syncToDevice = FakeAx210::syncMem;
    bus.syncFromDevice = FakeAx210::syncMem;
    bus.busMaster = FakeAx210::setBusMaster;
    bus.randomBytes = FakeAx210::randomBytes;
    bus.deliverRx = FakeAx210::deliverRx;
    bus.onLink = FakeAx210::onLink;
    bus.onScanDone = FakeAx210::onScanDone;

    auto *core = new Core();
    auto *bssStorage = new BssEntry[Core::kBssCache]{};
    auto *scratch = new Scratch{};
    core->init(bus, bssStorage, scratch, ucode.data(), ucode.size(), pnvm.data(), pnvm.size(), hw.staMac);
    assert(core->bringUp() == 0);
    assert(core->isReady());
    // Peak DMA MUST stay comfortably inside Q8B's 4 MiB <4 GiB radio pool!
    assert(hw.peakDmaBytes < (4u << 20));
    std::printf("  bringUp OK: peak DMA = %zu KiB, steady DMA = %zu KiB\n",
                hw.peakDmaBytes / 1024, hw.curDmaBytes / 1024);

    // Check WTL v6 chip info & channels
    mtk_chip_info ci{};
    ci.size = sizeof(ci);
    assert(Core::kOps.get_chip_info(core, &ci) == 0);
    assert(ci.chip_id == 0x2725 && ci.pci_device == 0x2725 && std::string(ci.name) == "AX210");
    mtk_chan chans[64]{};
    uint32_t nch = 0;
    assert(Core::kOps.get_channels2(core, chans, 64, &nch) == 0 && nch >= 15);

    // Run ticks for initial boot scan to complete
    for (int t = 0; t < 400; ++t) core->tick();
    assert(hw.scanDoneCount == 1);
    mtk_status st{};
    assert(Core::kOps.v5.v4.v3.v2.get_status(core, &st) == 0);
    assert(st.bss_count == (delayedCandidate ? 0u : 2u));
    expectScan(*core, hw);
    if (!delayedCandidate) {
        testHiddenBeacon(*core, hw);
        testCandidateFilters(*core, hw, ssid);
    }

    // Join WPA2-PSK AP
    mtk_join_params jp{};
    jp.version = MTK_USER_API_VERSION;
    jp.ssid_len = static_cast<uint8_t>(std::strlen(ssid));
    jp.key_type = MTK_KEY_PMK;
    memcpy(jp.ssid, ssid, jp.ssid_len);
    memcpy(jp.pmk, hw.pmk, 32);
    if (delayedCandidate) {
        assert(Core::kOps.v5.v4.v3.v2.join(core, &jp) == 0);
        testCandidateTimeout(*core, hw);
    }
    assert(Core::kOps.v5.v4.v3.v2.join(core, &jp) == 0);
    if (delayedCandidate) testCandidateRescan(*core, hw, ssid);

    for (int t = 0; t < 200; ++t) core->tick();
    assert(hw.authRx && hw.assocRx && hw.rlcV2Seen && hw.tlcV4Seen);
    assert(hw.m4Received && hw.ptkInstalled && hw.gtkInstalled && !hw.ptkInstalledBeforeM4);
    assert(memcmp(hw.installedPtk, hw.ptk + 32, 16) == 0);
    assert(memcmp(hw.installedGtk, hw.gtk, 16) == 0);
    assert(core->isLinkUp() && core->isPortOpen() && hw.linkUpNotified);
    expectJoinResult(*core, MTK_JOIN_OK, QcomMacosWifi::Joined);

    // A saved connection target must not narrow a user's background scan.
    runScan(*core, hw, nullptr);
    expectScan(*core, hw);
    QcomMacosWifi::ScanRequest request{};
    request.count = request.copied = 3;
    request.entries[0] = {1, 6, 0x8};
    request.entries[1] = {1, 36, 0x8}; // Wrong band
    request.entries[2] = {1, 13, 0x8}; // Outside the domain
    runScan(*core, hw, &request);
    assert(request.selected == 1);
    expectScan(*core, hw, nullptr, 6);
    expectJoinResult(*core, MTK_JOIN_OK, QcomMacosWifi::Joined);

    // Check negotiated rate from TLC_MNG_UPDATE_NOTIF
    mtk_rate_info ri{};
    ri.size = sizeof(ri);
    assert(Core::kOps.v5.get_rate_info(core, &ri) == 0);
    assert(ri.phy == MTK_PHY_VHT && ri.mcs == 9 && ri.nss == 2 && ri.bw_mhz == 80 && ri.short_gi == 1);

    // TX Ethernet frame -> verify encrypted 802.11 QoS Data + TX_CMD free
    uint8_t ethTx[64]{};
    memset(ethTx, 0x12, 6);
    memcpy(ethTx + 6, hw.staMac, 6);
    ethTx[12] = 0x08; ethTx[13] = 0x00;
    for (int i = 14; i < 64; ++i) ethTx[i] = static_cast<uint8_t>(i);
    assert(Core::kOps.v5.v4.v3.tx_bytes(core, ethTx, sizeof(ethTx)) == MTK_TX_OK);
    core->tick();
    assert(hw.txAirData.size() == 1);
    StatusSample sample{};
    core->sampleStatus(sample);
    assert(sample.txPackets == 1 && sample.txFreed >= 5);

    // RX CCMP-decrypted Ethernet frame (PN=1, pad=1, mic_crc_len=12 already stripped)
    auto buildRxData = [&](uint64_t pn, uint8_t tag, bool trailingMic, uint8_t mflg2, uint8_t amsduInfo) {
        std::vector<uint8_t> f(26 + 8 + 8 + 20 + (trailingMic ? 8 : 0), 0);
        f[0] = 0x88; f[1] = 0x42; // QoS Data, FromDS | Protected
        memcpy(f.data() + 4, hw.staMac, 6);
        memcpy(f.data() + 10, hw.apBssid, 6);
        const uint8_t peerMac[6] = {0x90, 0x91, 0x92, 0x93, 0x94, 0x95};
        memcpy(f.data() + 16, peerMac, 6);
        // CCMP IV at offset 26
        f[26] = static_cast<uint8_t>(pn & 0xffu);
        f[27] = static_cast<uint8_t>((pn >> 8) & 0xffu);
        f[29] = 0x20; // ExtIV
        f[30] = static_cast<uint8_t>((pn >> 16) & 0xffu);
        f[31] = static_cast<uint8_t>((pn >> 24) & 0xffu);
        f[32] = static_cast<uint8_t>((pn >> 32) & 0xffu);
        f[33] = static_cast<uint8_t>((pn >> 40) & 0xffu);
        // LLC/SNAP IPv4 at offset 34
        const uint8_t snap[8] = {0xaa, 0xaa, 0x03, 0x00, 0x00, 0x00, 0x08, 0x00};
        memcpy(f.data() + 34, snap, 8);
        memset(f.data() + 42, tag, 20);
        const uint8_t mflg1 = trailingMic ? (2u << 4) : (6u << 4); // 4B vs 12B
        hw.injectMpdu(f.data(), static_cast<uint32_t>(f.size()), 36, -41,
                      kRxStatusSecCcm | kRxStatusDecDone | kRxStatusMicOk, mflg1, mflg2, amsduInfo);
    };

    buildRxData(1, 0x55, false, kRxMflg2Pad, 0);
    buildRxData(2, 0x66, true, kRxMflg2Pad, 0);
    buildRxData(2, 0x77, false, kRxMflg2Pad, 0); // Replay -> MUST drop!
    buildRxData(2, 0x88, false, kRxMflg2Pad | kRxMflg2Amsdu, 1); // A-MSDU subframe 1 -> MUST accept!
    core->tick();

    assert(hw.rxDelivered.size() == 3);
    assert(hw.rxDelivered[0].size() == 34 && hw.rxDelivered[0][14] == 0x55);
    assert(hw.rxDelivered[1].size() == 34 && hw.rxDelivered[1][14] == 0x66);
    assert(hw.rxDelivered[2].size() == 34 && hw.rxDelivered[2][14] == 0x88);
    Core::kOps.v5.v4.v3.v2.get_status(core, &st);
    assert(st.rx_pn_replays == 1);

    if (delayedCandidate) {
        // Lose the established link with no matching entry in the test cache.
        // The manager can retry, but the completed request must stay terminal.
        for (uint32_t i = 0; i < st.bss_count; ++i) bssStorage[i].ssidLen = 0;
        Ax210MissedBeaconsNotif lost{};
        lost.consec_missed_beacons_since_last_rx = 21;
        hw.pushRxPacket(0x80, 0, kGrpLegacy, kCmdMissedBeaconsNotif, &lost, sizeof(lost));
        core->tick();
        st = expectJoinResult(*core, MTK_JOIN_NOT_FOUND, QcomMacosWifi::Failed);
        assert(st.rejoins == 1 && st.want_active && !st.link_up && !hw.linkUpNotified);
        for (unsigned i = 0; i < 6000 && !hw.linkUpNotified; ++i) {
            core->tick();
            assert(core->lastJoinResult() != MTK_JOIN_PENDING);
        }
        st = expectJoinResult(*core, MTK_JOIN_OK, QcomMacosWifi::Joined);
        assert(st.joins == 2 && hw.linkUpNotified);
    }

    // Clean shutdown: verify deauth, teardown, RX DMA stop, bus master off, zero DMA leaks!
    assert(core->stop("test shutdown"));
    assert(core->isQuiesced());
    assert(hw.deauthRx && hw.staRemoved && hw.bindingRemoved && hw.macRemoved && hw.phyRemoved);
    assert(hw.rfhRxfDmaCfg == 0 && !hw.busMaster);
    assert(hw.allocs.empty() && hw.curDmaBytes == 0);

    delete core;
    delete[] bssStorage;
    delete scratch;
}

} // namespace

int main() {
    runFullDriverTest(false);
    runFullDriverTest(true);
    std::puts("PASS Q8B Intel AX210 Gen3 boot, PNVM/NVM/MVM, UMAC scan, WPA2-PSK 4-way, CCMP TX/RX, replay & quiesce");
    return 0;
}
