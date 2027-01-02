// SPDX-License-Identifier: ISC AND BSD-2-Clause-Patent
// Intel AX210 (8086:2725) Gen3 Wi-Fi core implementing the Q8B/WTL v6 station
// interface (scan, BSS cache, open & WPA2-PSK CCMP association, Ethernet TX/RX).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "MtkCoreApi.h"
#include "MtkSupp.h"
#include "QcomMacosAx210Fw.h"
#include "QcomMacosAx210Regs.h"
#include "QcomMacosWifiWire.h"

namespace QcomMacosAx210 {

struct DmaBuf {
    uint8_t *va;
    uint64_t pa;
    uint32_t len;
    void *handle;
};

struct BusOps {
    void *ctx;
    uint32_t (*read32)(void *ctx, uint32_t off);
    void (*write32)(void *ctx, uint32_t off, uint32_t val);
    void (*write8)(void *ctx, uint32_t off, uint8_t val);
    void (*delayUs)(void *ctx, uint32_t us);
    void (*sleepMs)(void *ctx, uint32_t ms);
    bool (*allocDma)(void *ctx, uint32_t bytes, uint32_t align, DmaBuf *out);
    void (*freeDma)(void *ctx, DmaBuf *buf);
    void (*syncToDevice)(void *ctx, const DmaBuf *buf);
    void (*syncFromDevice)(void *ctx, const DmaBuf *buf);
    bool (*busMaster)(void *ctx, bool enable);
    void (*randomBytes)(void *ctx, uint8_t *out, size_t len);
    void (*deliverRx)(void *ctx, const uint8_t *ethFrame, uint32_t len);
    void (*onLink)(void *ctx, bool up, uint64_t speed);
    void (*onScanDone)(void *ctx, int status, uint32_t bssCount);
    void (*log)(void *ctx, const char *msg);
};

struct StatusSample {
    uint32_t scans, scanFails, bssCount, rxBeacons, rxEvents;
    uint32_t joins, joinState, lastResult, channel;
    uint32_t linkUp, portOpen, ptkInstalled;
    uint32_t m1, m2, m3, m4;
    uint32_t txPackets, rxPackets, txFreed, badAccess, cmdFails;
};

struct BssEntry {
    uint8_t bssid[6];
    char ssid[33];
    uint8_t ssidLen;
    uint8_t ch;
    int8_t rssi;
    uint8_t sec, akm, pairwise, group, flags;
    uint8_t probe;
    uint16_t cap, bcnInt, rsnCaps;
    uint32_t lastSeen;
    uint32_t seenGen;
    uint32_t rxGp2;
    uint64_t rxTsf;
    uint16_t seen, ieLen;
    uint8_t ie[MTK_BSS_IE_MAX];
};

struct Scratch {
    Ax210ScanReqUmacV14 scanReqBuf;
    uint8_t cmdRespBuf[4096];
    uint8_t rxWorkBuf[2304];
    uint8_t txWorkBuf[2048];
};
static_assert(sizeof(Scratch) <= 16384);

class Core {
public:
    static constexpr uint32_t kBssCache = 128;

    void init(const BusOps &bus, BssEntry *bssStorage, Scratch *scratch,
              const uint8_t *ucode, size_t ucodeLen,
              const uint8_t *pnvm, size_t pnvmLen, const uint8_t *overrideMac = nullptr);

    // Full Gen3 bring-up: HW reset, APM, Gen3 Context Info, ALIVE, PNVM,
    // INIT_COMPLETE, NVM_GET_INFO, and MVM init. Returns 0 on success.
    int bringUp();

    // 1 ms periodic workloop tick (drains RX/TX completions, drives scan,
    // association, WPA2-PSK 4-way handshake, and connection manager).
    void tick();

    // Orderly stop: tears down active association, stops RX DMA, resets HW,
    // disables bus master, and releases all DMA buffers.
    bool stop(const char *why);

    // Front-end / Apple80211 operations (all run on workloop gate).
    int wifiScan(bool cached, QcomMacosWifi::ScanRequest *request);
    int coreScan();
    int coreJoin(const mtk_join_params *p);
    int coreDisconnect();
    int coreSetMac(const uint8_t mac[6]);
    int coreSetCountry(const char alpha2[2]);
    void coreStatus(mtk_status *out) const;
    int coreGetBss(uint32_t index, mtk_bss_info *out) const;
    uint32_t coreChannels(uint8_t *list, uint32_t max) const;
    uint32_t coreChannels2(mtk_chan *list, uint32_t max) const;
    int coreGetLinkChan(mtk_chan *out) const;
    void coreRateInfo(mtk_rate_info *out) const;
    void coreChipInfo(mtk_chip_info *out) const;
    int txEthernetBytes(const uint8_t *frame, uint32_t len);

    // State inspection for QcomMacosRadio / diagnostics.
    void sampleStatus(StatusSample &out) const;
    bool isReady() const { return ready_ && !fwDead_ && !quiesced_; }
    bool isQuiesced() const { return quiesced_; }
    bool isLinkUp() const { return linkUp_; }
    bool isPortOpen() const { return portOpen_; }
    bool isDisconnectPending() const { return disconnectPending_; }
    uint32_t lastJoinResult() const { return lastResult_; }
    uint32_t wantMissingSince() const { return wantMissingSince_; }
    uint32_t ticks() const { return ticks_; }
    const char *country() const { return country_; }
    const uint8_t *mac() const { return mac_; }
    const uint8_t *hwMac() const { return hwMac_; }
    uint32_t hwRev() const { return hwRev_; }
    uint32_t hwRfId() const { return hwRfId_; }

    // WTL v6 ops table where `void *core` is `QcomMacosAx210::Core *`.
    static const mtk_core_ops_v6 kOps;

private:
    // Low-level CSR / PRPH / NIC lock helpers
    uint32_t read32(uint32_t off);
    void write32(uint32_t off, uint32_t val);
    void write8(uint32_t off, uint8_t val);
    void setBits(uint32_t off, uint32_t bits);
    void clrBits(uint32_t off, uint32_t bits);
    bool pollBit(uint32_t off, uint32_t bits, uint32_t mask, uint32_t timeoutUs);
    bool nicLock();
    void nicUnlock();
    uint32_t readPrphUnlocked(uint32_t addr);
    void writePrphUnlocked(uint32_t addr, uint32_t val);
    uint32_t readUmacPrph(uint32_t addr);
    void writeUmacPrph(uint32_t addr, uint32_t val);
    void logf(const char *fmt, ...) const __attribute__((format(printf, 2, 3)));

    // Hardware lifecycle
    bool setHwReady();
    int prepareCardHw();
    void swReset();
    int apmInit();
    void apmStop();
    void confLegacyInt(bool stopped);
    void disableInterrupts();
    void enableFwloadInterrupt();
    void enableInterrupts();
    void setLtr();
    void disableRxDma();

    // DMA setup & teardown
    bool allocSteadyDma();
    void freeTempBootDma();
    void freeAllDma();
    void resetRings();
    void updateRxDesc(uint32_t idx);
    void armAllRxDescs();
    void updateByteTbl(uint8_t qid, uint16_t slot, uint16_t byteCnt, uint16_t numTbs);
    void clearTxDesc(uint8_t qid, uint16_t slot);

    // Firmware load & MVM initialization
    int startFwAndWaitAlive();
    int loadPnvm();
    int runInitUcode();
    int nvmGet();
    void readMacFromCsr(uint8_t out[6]);
    void initChannelMap(const uint32_t *profile, uint32_t count);
    int sendMccUpdate(const char alpha2[2]);
    int initMvm();

    // Host command transport
    int sendCmd(uint32_t id, const void *payload, uint16_t len, bool wantResp,
                uint8_t *respOut, uint32_t respCap, uint32_t *respLen, uint32_t timeoutMs = 1500);
    int sendCmdPdu(uint32_t id, const void *payload, uint16_t len);
    int sendCmdStatus(uint32_t id, const void *payload, uint16_t len, uint32_t *statusOut);

    // Polling & RX dispatch
    void pollHardware();
    void drainRxRing();
    void handleRxPacket(const uint8_t *buf, uint32_t bufLen);
    void handleAlive(const uint8_t *payload, uint32_t len);
    void handleTxResp(const Ax210RxPacket *pkt, uint32_t pktLen);
    void handleTlcUpdate(const uint8_t *payload, uint32_t len);
    void handleRxMpdu(const uint8_t *payload, uint32_t payloadLen);
    void handleBeaconOrProbe(const uint8_t *f, uint32_t flen, int8_t rssi, uint8_t rxChan,
                             uint32_t gp2, uint64_t tsf);
    void handleMgmtFrame(const uint8_t *f, uint32_t flen);
    void handleDataFrame(const uint8_t *f, uint32_t flen, const Ax210RxMpduDesc &desc);

    // BSS cache & Scan machine
    uint32_t domainChannels(uint8_t *ch, uint32_t *flags, uint32_t *n2) const;
    void bssNote(const uint8_t *f, uint32_t flen, const char *ssid, uint8_t ssidLen,
                 uint8_t ch, int8_t rssi, uint32_t gp2, uint64_t tsf);
    static void bssParseSec(BssEntry &b);
    static bool bssJoinable(const BssEntry &b, bool withKey);
    static int bssScore(const BssEntry &b);
    void bssAge();
    int fillProbeReq(Ax210ScanProbeReq &preq);
    int scanStart();
    void scanService();

    // Association & WPA2-PSK state machine
    int sendPhyCtxt(uint32_t action, uint8_t ch, uint8_t bw, uint8_t sco, uint8_t center,
                    uint8_t chainsStatic, uint8_t chainsDynamic);
    int sendRlcConfig(uint8_t chainsStatic, uint8_t chainsDynamic);
    int sendMacCtxt(uint32_t action, bool assoc);
    int sendBindingCtxt(uint32_t action);
    int sendAddSta(bool modify);
    int sendRemoveSta();
    int enableDataQueue();
    int disableDataQueue();
    int flushSta();
    int sendSessionProtection(bool add, uint32_t durationTu);
    int sendAllowMcast();
    int sendPowerTables(bool includeMac);
    int sendTlcConfig();
    int sendAddStaKey(bool pairwise, uint8_t keyId, const uint8_t *key, uint8_t keyLen);

    void parseApCapabilities();
    bool txRaw80211(const uint8_t *hdr, uint32_t hdrLen, const uint8_t *body, uint32_t bodyLen,
                    bool isData, bool forceLegacyRate, bool highPri, bool encrypt, uint16_t *slotOut);
    void sendAuthFrame();
    void sendAssocFrame();
    bool joinStart(int bssIdx);
    void joinUp();
    void joinFail(uint32_t result);
    void joinTeardown(bool sendDeauth, uint16_t reason);
    void joinService();
    int cmPick(bool &targetSeen) const;
    void cmService();

    // WPA2-PSK supplicant glue
    void secReset();
    void secStart();
    void secQueueEapol(const uint8_t *p, uint32_t len);
    void secService();
    bool secInstallService();
    bool pnAccept(int slot, uint64_t pn, bool samePnAllowed);
    static int secSendEapol(void *ctx, const uint8_t *f, size_t n, int protect);
    static int secInstallPtk(void *ctx, const uint8_t tk[16]);
    static int secInstallGtk(void *ctx, int keyid, const uint8_t *gtk, size_t gtklen, const uint8_t rsc[8]);
    static void secRandom(void *ctx, uint8_t *buf, size_t n);

    // Ops table trampolines
    static int opSetCallbacks(void *, const mtk_fe_callbacks *) { return -1; }
    static int opTx(void *, mbuf_t) { return MTK_TX_DROPPED; }
    static void opSetEnabled(void *, int) {}
    static int opGetMac(void *core, uint8_t mac[6]);
    static int opGetLinkInfo(void *core, mtk_link_info *out);
    static int opScan(void *core);
    static int opResults(void *core, mtk_scan_result *out, uint32_t max, uint32_t *count);
    static int opJoin(void *core, const mtk_join_params *p);
    static int opDisconnect(void *core);
    static int opStatus(void *core, mtk_status *out);
    static int opSetMode(void *, uint32_t, uint32_t) { return 0; }
    static int opGetBss(void *core, uint32_t index, mtk_bss_info *out);
    static int opGetChannels(void *core, uint8_t *list, uint32_t max, uint32_t *count);
    static int opTxBytes(void *core, const uint8_t *frame, uint32_t len);
    static int opSetMac(void *core, const uint8_t mac[6]);
    static int opGetRateInfo(void *core, mtk_rate_info *out);
    static int opSetCountry(void *core, const char alpha2[2]);
    static int opGetChipInfo(void *core, mtk_chip_info *out);
    static int opGetChannels2(void *core, mtk_chan *list, uint32_t max, uint32_t *count);
    static int opGetLinkChan(void *core, mtk_chan *out);

    // Configuration & hardware state
    BusOps bus_{};
    const uint8_t *ucodeData_ = nullptr;
    size_t ucodeLen_ = 0;
    const uint8_t *pnvmData_ = nullptr;
    size_t pnvmLen_ = 0;
    bool hasOverrideMac_ = false;
    uint8_t overrideMac_[6] = {};

    FwImage fw_{};
    uint32_t hwRevRaw_ = 0;
    uint32_t hwRev_ = 0;
    uint32_t hwRfId_ = 0;
    uint32_t skuId_[3] = {};
    uint32_t pnvmVer_ = 0;
    uint32_t intMask_ = 0;
    int nicLocks_ = 0;
    bool ready_ = false;
    bool quiesced_ = false;
    bool fwDead_ = false;
    bool inRxDispatch_ = false;
    bool aliveReceived_ = false;
    bool aliveOk_ = false;
    bool pnvmComplete_ = false;
    bool initComplete_ = false;
    bool rateV2_ = true;

    // NVM / regulatory state
    uint8_t hwMac_[6] = {};
    uint8_t mac_[6] = {};
    bool larEnabled_ = false;
    bool sku2g_ = true;
    bool sku5g_ = true;
    bool sku11n_ = true;
    bool sku11ac_ = true;
    bool sku11ax_ = true;
    bool skuMimoDisable_ = false;
    uint8_t validTxAnt_ = 0x3;
    uint8_t validRxAnt_ = 0x3;
    char country_[3] = "00";
    char countryWanted_[3] = "00";
    bool countryPending_ = false;

    struct RegChan {
        uint8_t band;   // MTK_CHAN_2G or MTK_CHAN_5G
        uint8_t ch;
        uint16_t flags; // MTK_CHAN_F_*
        bool allow40;
        bool allow80;
    };
    RegChan regChans_[64]{};
    uint32_t nRegChans_ = 0;
    uint32_t nReg2g_ = 0;

    // DMA blocks (steady-state + temporary boot)
    static constexpr uint32_t kCtrlSize = 48u * 1024u;
    static constexpr uint32_t kCmdStride = 384u;
    static constexpr uint32_t kTxBufStride = 2048u;
    static constexpr uint32_t kOffCtxtInfo = 0x0000u;
    static constexpr uint32_t kOffPrphScratch = 0x1000u;
    static constexpr uint32_t kOffPrphInfo = 0x2000u;
    static constexpr uint32_t kOffTrTail = 0x2800u;
    static constexpr uint32_t kOffCrTail = 0x2c00u;
    static constexpr uint32_t kOffRxFree = 0x3000u;
    static constexpr uint32_t kOffRxUsed = 0x4000u;
    static constexpr uint32_t kOffRxStat = 0x6000u;
    static constexpr uint32_t kOffCmdLarge = 0x7000u;
    static constexpr uint32_t kOffBcTbl0 = 0x9000u;
    static constexpr uint32_t kOffBcTbl1 = 0x9800u;

    DmaBuf ctrlDma_{};
    DmaBuf cmdRingDma_{};
    DmaBuf dataRingDma_{};
    DmaBuf rxBufsDma_{};
    DmaBuf pagingDma_{};
    DmaBuf pnvmDma_{};
    DmaBuf imlDma_{};
    DmaBuf lmacDma_{};
    DmaBuf umacDma_{};

    // Ring indices & command tracking
    uint16_t rxCur_ = 0;
    struct TxRingState {
        uint16_t cur;
        uint16_t curHw;
        uint16_t tail;
        uint16_t tailHw;
        uint16_t queued;
        bool busy[kTxRingCount];
        uint32_t busyAt[kTxRingCount];
        bool cmdPending[kTxRingCount];
        bool cmdDone[kTxRingCount];
        bool cmdFailed[kTxRingCount];
        bool cmdIsNarrow[kTxRingCount];
    };
    TxRingState txq_[2]{};
    int32_t activeRespSlot_ = -1;
    uint32_t cmdRespLen_ = 0;
    uint32_t cmdTimeouts_ = 0;
    uint32_t cmdFails_ = 0;
    uint32_t badAccess_ = 0;
    uint32_t rxEvents_ = 0;
    uint32_t rxBeacons_ = 0;
    uint32_t txPackets_ = 0;
    uint32_t rxPackets_ = 0;
    uint32_t txFreed_ = 0;
    uint32_t txFailed_ = 0;
    uint16_t txSeqNo_ = 0;

    // Scan & BSS cache (caller-owned storage keeps Core <= 16 KiB for XNU kalloc_type)
    BssEntry *bss_ = nullptr;
    Scratch *scratch_ = nullptr;
    int nBss_ = 0;
    uint32_t bssGen_ = 0;
    uint32_t ticks_ = 0;
    bool scanRunning_ = false;
    bool scanWanted_ = false;
    bool scanEverDone_ = false;
    bool userScanPending_ = false;
    bool scanDoneFlag_ = false;
    uint32_t scanStartedAt_ = 0;
    uint32_t scanDoneAt_ = 0;
    uint32_t scans_ = 0;
    uint32_t scanFails_ = 0;
    QcomMacosWifi::ScanChannels scanCovered_{};
    QcomMacosWifi::ScanChannels scanNext_{};

    // Active firmware context flags
    bool phyActive_ = false;
    bool macActive_ = false;
    bool bindingActive_ = false;
    bool staActive_ = false;
    bool dataQActive_ = false;
    bool teActive_ = false;
    uint8_t phyChan_ = 1;
    uint8_t phyBand_ = kPhyBand24;

    // Target BSS & join state (0 idle, 1 setup, 2 auth, 3 assoc, 4 handshake, 5 up)
    uint8_t joinState_ = 0;
    uint8_t joinTries_ = 0;
    uint32_t joinDeadline_ = 0;
    uint32_t joinPhaseEnd_ = 0;
    uint32_t joins_ = 0;
    uint32_t joinFailures_ = 0;
    uint32_t rejoins_ = 0;
    uint32_t lastResult_ = MTK_JOIN_OK;
    bool linkUp_ = false;
    bool portOpen_ = false;
    bool linkReported_ = false;
    bool authAccepted_ = false;
    bool assocAccepted_ = false;
    bool authRejected_ = false;
    bool assocRejected_ = false;
    bool deauthPending_ = false;
    uint16_t aid_ = 0;

    char tgtSsid_[33] = {};
    uint8_t tgtSsidLen_ = 0;
    uint8_t tgtBssid_[6] = {};
    uint8_t tgtCh_ = 0;
    int8_t tgtRssi_ = -127;
    uint16_t tgtCap_ = 0;
    uint16_t tgtBcnInt_ = 100;
    uint32_t tgtGp2_ = 0;
    uint64_t tgtTsf_ = 0;
    uint8_t tgtDtimPeriod_ = 1;
    uint8_t tgtDtimCount_ = 0;
    bool tgtRsn_ = false;
    uint8_t tgtGroup_ = 4;
    uint8_t tgtRsnIe_[258] = {};
    uint16_t tgtRsnIeLen_ = 0;
    uint8_t tgtIe_[MTK_BSS_IE_MAX] = {};
    uint16_t tgtIeLen_ = 0;
    bool apQos_ = false;
    bool apHt_ = false;
    bool apVht_ = false;
    uint16_t apHtCap_ = 0;
    uint8_t apAmpdu_ = 0;
    uint8_t apRxMcs_[10] = {};
    uint8_t apHtOp0_ = 0;
    uint8_t apHtOp1_ = 0;
    uint32_t apVhtCap_ = 0;
    uint16_t apVhtRx_ = 0xffff;
    uint8_t apVhtOpWidth_ = 0;
    uint8_t apVhtCenter0_ = 0;
    uint8_t chBw_ = MTK_BW_20;
    uint8_t chCenter_ = 0;
    uint8_t chSco_ = 0;
    uint8_t apNss_ = 1;
    bool htActive_ = false;
    bool vhtActive_ = false;
    bool qosActive_ = false;
    mtk_rate_info rateInfo_{};

    // Connection manager state
    bool wantActive_ = false;
    bool wantHasPmk_ = false;
    uint8_t wantSsid_[32] = {};
    uint8_t wantSsidLen_ = 0;
    uint8_t wantBssid_[6] = {};
    uint8_t wantPmk_[32] = {};
    bool cmKick_ = false;
    bool switchPending_ = false;
    bool disconnectPending_ = false;
    uint32_t cmNextAt_ = 0;
    uint32_t cmLastScanAt_ = 0;
    uint32_t wantMissingSince_ = 0;
    uint32_t wantMissingResult_ = MTK_JOIN_NOT_FOUND;
    uint32_t cmFails_ = 0;

    // WPA2-PSK supplicant state
    mtk_supp supp_{};
    bool suppActive_ = false;
    bool ptkInstalled_ = false;
    bool gtkInstalled_ = false;
    bool pendingTkSet_ = false;
    bool pendingGtkSet_ = false;
    uint8_t pendingTk_[16] = {};
    uint8_t pendingGtk_[32] = {};
    uint8_t pendingGtkLen_ = 0;
    uint8_t pendingGtkId_ = 0;
    uint8_t pendingGtkRsc_[8] = {};
    int32_t eapolSlot_ = -1;
    uint32_t eapolSentAt_ = 0;
    uint64_t rxPn_[16] = {};
    uint32_t rxPnReplays_ = 0;
    uint32_t rxNoPn_ = 0;
    struct EapolEvt {
        uint16_t len;
        uint8_t f[MTK_EAPOL_MAX];
    };
    EapolEvt eapolQ_[4]{};
    uint8_t eapolQHead_ = 0;
    uint8_t eapolQTail_ = 0;
};
static_assert(sizeof(Core) <= 16384);
static_assert(sizeof(BssEntry) <= 16384);

} // namespace QcomMacosAx210
