// SPDX-License-Identifier: ISC AND BSD-3-Clause-Clear
// Q8B board binding for the WTLWireless station driver.
// Ownership handshake adapted from WTLWireless.cpp (watchthelight, 2026)
// and mt792x_core.c (MediaTek, 2023). See third_party/WTLWireless/NOTICE.md.
#include "WTLWireless.hpp"
#include "QcomMacosNetworkLog.h"
#include "MtkCrypto.h"
#include "QcomMacosAx210Core.h"
#include "QcomMacosEthernet.h"
#include "RadxaQ8BLan.h"
#include "RadxaQ8BPcie.h"
#include "QcomMacosWifi.h"
#include "QcomMacosWifiJoin.h"
#include "QcomMacosWifiEvents.h"
#include "QcomMacosBtAddress.h"
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOMessage.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kauth.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <libkern/c++/OSSharedPtr.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern uintptr_t qcom_macos_radio_pool_va;
extern uint32_t qcom_macos_radio_pool_pa;
extern const uint8_t ax210_fw_ucode[];
extern const uint32_t ax210_fw_ucode_len;
extern const uint8_t ax210_fw_pnvm[];
extern const uint32_t ax210_fw_pnvm_len;
void qcom_macos_radio_static_init() __asm__("__GLOBAL__sub_I_QcomMacosRadio.cpp");
void qcom_macos_radio_shutdown();
void qcom_macos_bt_serial_init();
void qcom_macos_bt_serial_stop();
void qcom_macos_bt_mark_ready();
bool qcom_macos_wireless_address(uint8_t mac[6]);
void *qcom_macos_wireless_port();
mbuf_t qcom_macos_wireless_allocate(void *, uint32_t);
void qcom_macos_wireless_receive(void *, mbuf_t);
void qcom_macos_wireless_release(void *);
}

OSDefineMetaClassAndStructors(WTLWireless, IOService)

namespace {
constexpr uint32_t kLpControl = 0x7c060010;
constexpr uint32_t kOwnSync = 1u << 2;
constexpr uint32_t kChipId = 0x70010200;
constexpr unsigned kDmaBytes = 4u << 20;
struct Sample {
    unsigned scans, failures, bss, beacons, events, joins, state, result, channel;
    unsigned associated, authorized, protectedLink, m1, m2, m3, m4, tx, rx, ack, bad, mcu;
};

struct WifiSample {
    unsigned kernelRequests, ioctlRequests, scanRequests, scanAccepted;
    unsigned resultRequests, rows, ends, joinRequests;
    int joinOp;
    unsigned joinLength;
    int joinRc;
    unsigned associations, associationLength;
    int associationRc;
    QcomMacosWifi::AssociationFormat format;
    unsigned notifiedResult;
    int notificationRc;
};

WTLWireless *station;
WTLWireless *ax210Owner;
QcomMacosAx210::Core *ax210Station;
volatile uint8_t *ax210Mmio;
uint32_t ax210MmioLen;
void *ax210Port;
unsigned stage, active, stopping, finished;
int error;
bool carrierUp;
bool h4, nativeWifi;
unsigned scanCompletions;
unsigned powerCompletions;
int managerPid;
IOSimpleLock *sampleLock;
Sample latest;
WifiSample wifi;
unsigned pendingLength;
uint8_t pendingFrame[1514];

uint32_t ax210Read32(void *, uint32_t off) {
    if (!ax210Mmio || (off & 3u) || ax210MmioLen < 4u || off > ax210MmioLen - 4u)
        return UINT32_MAX;
    const uint32_t val = *reinterpret_cast<volatile uint32_t *>(ax210Mmio + off);
    __asm__ volatile("dsb sy" ::: "memory");
    return val;
}

void ax210Write32(void *, uint32_t off, uint32_t val) {
    if (!ax210Mmio || (off & 3u) || ax210MmioLen < 4u || off > ax210MmioLen - 4u)
        return;
    __asm__ volatile("dmb osh" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(ax210Mmio + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void ax210Write8(void *, uint32_t off, uint8_t val) {
    if (!ax210Mmio || off >= ax210MmioLen) return;
    __asm__ volatile("dmb osh" ::: "memory");
    *(ax210Mmio + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void ax210DelayUs(void *, uint32_t us) { IODelay(us); }
void ax210SleepMs(void *, uint32_t ms) { IOSleep(ms); }

bool ax210AllocDma(void *, uint32_t bytes, uint32_t align, QcomMacosAx210::DmaBuf *out) {
    auto *mem = IONewZero(MtkDmaMem, 1);
    if (!mem) return false;
    if (mem->alloc(bytes, nullptr, align) != 0) {
        IODelete(mem, MtkDmaMem, 1);
        return false;
    }
    out->va = mem->va;
    out->pa = mem->iova;
    out->len = mem->len;
    out->handle = mem;
    return true;
}

void ax210FreeDma(void *, QcomMacosAx210::DmaBuf *buf) {
    if (!buf || !buf->handle) return;
    auto *mem = static_cast<MtkDmaMem *>(buf->handle);
    mem->free();
    IODelete(mem, MtkDmaMem, 1);
    *buf = {};
}

void ax210SyncTo(void *, const QcomMacosAx210::DmaBuf *buf) {
    if (buf && buf->handle) static_cast<MtkDmaMem *>(buf->handle)->toDevice();
}

void ax210SyncFrom(void *, const QcomMacosAx210::DmaBuf *buf) {
    if (buf && buf->handle) static_cast<MtkDmaMem *>(buf->handle)->fromDevice();
}

bool ax210BusMaster(void *, bool enable) { return radxa_q8b_pcie_wifi_master(enable); }
void ax210Random(void *, uint8_t *out, size_t len) { read_random(out, static_cast<u_int>(len)); }

void ax210DeliverRx(void *, const uint8_t *ethFrame, uint32_t len) {
    if (!ax210Port || !ethFrame || len < 14 || len > 1514) return;
    mbuf_t m = qcom_macos_wireless_allocate(ax210Port, len);
    if (!m) return;
    if (mbuf_copyback(m, 0, len, ethFrame, MBUF_DONTWAIT) != 0) {
        mbuf_freem(m);
        return;
    }
    qcom_macos_wireless_receive(ax210Port, m);
}

void ax210OnScanDone(void *, int status, uint32_t) {
    if (!status) __atomic_add_fetch(&scanCompletions, 1u, __ATOMIC_RELEASE);
}

void ax210Log(void *, const char *msg) {
    if (msg && msg[0]) qcom_macos_network_log("%s", msg);
}

int ax210WrapGetMac(void *, uint8_t m[6]) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.v1.get_mac(ax210Station, m); }
int ax210WrapLinkInfo(void *, mtk_link_info *o) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.v1.get_link_info(ax210Station, o); }
int ax210WrapScan(void *) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.scan(ax210Station); }
int ax210WrapResults(void *, mtk_scan_result *o, uint32_t m, uint32_t *c) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.get_scan_results(ax210Station, o, m, c); }
int ax210WrapJoin(void *, const mtk_join_params *p) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.join(ax210Station, p); }
int ax210WrapDisconnect(void *) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.disconnect(ax210Station); }
int ax210WrapStatus(void *, mtk_status *o) { return QcomMacosAx210::Core::kOps.v5.v4.v3.v2.get_status(ax210Station, o); }
int ax210WrapSetMode(void *, uint32_t m, uint32_t f) { return QcomMacosAx210::Core::kOps.v5.v4.v3.set_mode(ax210Station, m, f); }
int ax210WrapGetBss(void *, uint32_t i, mtk_bss_info *o) { return QcomMacosAx210::Core::kOps.v5.v4.v3.get_bss(ax210Station, i, o); }
int ax210WrapChannels(void *, uint8_t *l, uint32_t m, uint32_t *c) { return QcomMacosAx210::Core::kOps.v5.v4.v3.get_channels(ax210Station, l, m, c); }
int ax210WrapTxBytes(void *, const uint8_t *f, uint32_t l) { return QcomMacosAx210::Core::kOps.v5.v4.v3.tx_bytes(ax210Station, f, l); }
int ax210WrapSetMac(void *, const uint8_t m[6]) { return QcomMacosAx210::Core::kOps.v5.v4.set_mac(ax210Station, m); }
int ax210WrapRateInfo(void *, mtk_rate_info *o) { return QcomMacosAx210::Core::kOps.v5.get_rate_info(ax210Station, o); }
int ax210WrapCountry(void *, const char a[2]) { return QcomMacosAx210::Core::kOps.v5.set_country(ax210Station, a); }
int ax210WrapChipInfo(void *, mtk_chip_info *o) { return QcomMacosAx210::Core::kOps.get_chip_info(ax210Station, o); }
int ax210WrapChannels2(void *, mtk_chan *l, uint32_t m, uint32_t *c) { return QcomMacosAx210::Core::kOps.get_channels2(ax210Station, l, m, c); }
int ax210WrapLinkChan(void *, mtk_chan *o) { return QcomMacosAx210::Core::kOps.get_link_chan(ax210Station, o); }

const mtk_core_ops_v6 kAx210StationOpsV6 = {
    { { { { { MTK_CORE_API_V6, sizeof(mtk_core_ops_v6), nullptr, nullptr, nullptr,
              ax210WrapGetMac, ax210WrapLinkInfo },
            ax210WrapScan, ax210WrapResults, ax210WrapJoin, ax210WrapDisconnect, ax210WrapStatus },
          ax210WrapSetMode, ax210WrapGetBss, ax210WrapChannels, ax210WrapTxBytes },
        ax210WrapSetMac },
      ax210WrapRateInfo, ax210WrapCountry },
    ax210WrapChipInfo, ax210WrapChannels2, ax210WrapLinkChan,
};

IOReturn ax210StatusOnGate(OSObject *, void *out, void *, void *, void *) {
    if (!ax210Station) return kIOReturnNotReady;
    ax210Station->coreStatus(static_cast<mtk_status *>(out));
    return kIOReturnSuccess;
}

// All joins run on the station gate. A host-directed test and a system
// association cannot replace each other's target while traffic is live.
using QcomMacosWifi::JoinOwner;
struct JoinCommand {
    JoinOwner source;
    bool modern, leave;
    mtk_join_params params;
};
QcomMacosWifi::JoinState association;
QcomMacosWifi::LinkUpdate linkUpdate;

IOReturn joinOnGate(OSObject *owner, void *input, void *, void *, void *) {
    auto &request = *static_cast<JoinCommand *>(input);
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return kIOReturnNotReady;
    if (association.busy(request.source, request.leave)) return kIOReturnBusy;
    if (request.leave && association.owner == JoinOwner::None) return kIOReturnSuccess;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    const bool waiting = linkUpdate.result != 0;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    if (waiting) return kIOReturnBusy;
    IOReturn rc = kIOReturnSuccess;
    if (ax210Station && owner == ax210Owner) {
        const int r = request.leave ? ax210Station->coreDisconnect() : ax210Station->coreJoin(&request.params);
        rc = !r ? kIOReturnSuccess : (r == -1 ? kIOReturnBadArgument : kIOReturnNotReady);
    } else {
        const auto selector = request.leave ? kMtkUcDisconnect : kMtkUcJoin;
        rc = WTLWireless::gatedUserCall(owner, reinterpret_cast<void *>(selector),
                                        &request.params, nullptr, nullptr);
    }
    if (rc) return rc;
    association.accepted(request.source, request.leave, request.modern);
    return kIOReturnSuccess;
}

int submitJoin(WTLWireless *device, JoinCommand &command) {
    const IOReturn rc = device->getWorkLoop()->runAction(joinOnGate, device, &command);
    mtk_zero(&command.params, sizeof command.params);
    if (!rc) return 0;
    if (rc == kIOReturnBusy) return EBUSY;
    return rc == kIOReturnBadArgument ? EINVAL : ENETDOWN;
}

int systemJoin(WTLWireless *device, const QcomMacosWifi::Request &request, const void *kernelBuffer,
               QcomMacosWifi::AssociationFormat &format) {
    if (!kauth_cred_issuser(kauth_cred_get())) return EPERM;
    if (!nativeWifi) return EOPNOTSUPP;
    if (!kernelBuffer && request.length && !request.address) return EFAULT;
    JoinCommand command{};
    command.source = JoinOwner::System;
    command.leave = request.type != QcomMacosWifi::Associate;
    if (!command.leave) {
        command.modern = request.length == QcomMacosWifi::kAssociation27;
        if (!command.modern && request.length != QcomMacosWifi::kLegacyAssociation) return EINVAL;
        uint8_t wire[QcomMacosWifi::kAssociation27] = {};
        int rc = 0;
        if (kernelBuffer) memcpy(wire, kernelBuffer, request.length);
        else rc = copyin(request.address, wire, request.length);
        if (!rc) rc = QcomMacosWifi::decodeAssociation(wire, request.length, command.params, &format);
        mtk_zero(wire, sizeof wire);
        if (rc) return rc;
    }
    return submitJoin(device, command);
}

// Both callbacks run on the station gate. A successful join publishes its
// link and completion together so the worker cannot split them across ticks.
void stationLink(bool up) {
    if (!up) pendingLength = 0;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    linkUpdate.changed(up, association.pending);
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
}

void ax210OnLink(void *, bool up, uint64_t) {
    stationLink(up);
}

void completeJoin(const mtk_status &status) {
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    linkUpdate.complete(status, association.modern, nativeWifi);
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    association.pending = false;
}

// A KEV post can re-enter networking. Drop the lock before posting and keep
// the association reserved until success or the last bounded attempt.
bool notifyJoin(const QcomMacosWifi::LinkUpdate &result) {
    if (!result.result) return true;
    char name[16];
    int rc = qcom_macos_wireless_name(name, sizeof name)
        ? qcom_macos_wifi_association_event(name, result.result, result.bssid, result.modern)
        : ENXIO;
    // Keep this generation reserved while the network stack handles KEV 9.
    // A new request can start only after the previous post has returned.
    static unsigned failures;
    if (rc && ++failures < 3) return false;
    failures = 0;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    wifi.notifiedResult = result.result;
    wifi.notificationRc = rc;
    linkUpdate.result = 0;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    qcom_macos_network_log("[q8b-wlan] association=%u post=%d\n", result.result, rc);
    return true;
}

void record(unsigned step, int rc = 0) {
    __atomic_store_n(&error, rc, __ATOMIC_RELAXED);
    __atomic_store_n(&stage, step, __ATOMIC_RELEASE);
    qcom_macos_network_log("[q8b-radio] stage=%u rc=%d\n", step, rc);
}

void linkChanged(void *, int up, uint64_t) {
    stationLink(up != 0);
}

void scanDone(void *, int status, uint32_t) {
    if (!status) __atomic_add_fetch(&scanCompletions, 1u, __ATOMIC_RELEASE);
}

bool notifyLink(WTLWireless *device, bool up) {
    char name[16];
    if (!qcom_macos_wireless_name(name, sizeof name)) return false;
    mtk_status current{};
    uint32_t length = sizeof(current);
    IOReturn rc = kIOReturnNotReady;
    if (ax210Station && device == ax210Owner) {
        rc = device->getWorkLoop()->runAction(ax210StatusOnGate, device, &current);
    } else {
        rc = device->getWorkLoop()->runAction(WTLWireless::gatedUserCall, device,
            reinterpret_cast<void *>(kMtkUcStatus), nullptr, &current, &length);
    }
    if (rc || length != sizeof(current) || up != (current.link_up && current.port_open)) return false;
    const int post = qcom_macos_wifi_link_event(name, up, current.rssi);
    qcom_macos_network_log("[q8b-wlan] link=%u post=%d\n", unsigned(up), post);
    return post == 0;
}

void publishLink(WTLWireless *device) {
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    const auto update = linkUpdate;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    if (update.up != carrierUp) {
        if (!qcom_macos_ethernet_link(update.up)) return;
        carrierUp = update.up;
    }
    if (!nativeWifi || !notifyJoin(update)) return;
    // Never let a retry of KEV 9 overtake the carrier or fall behind KEV 4.
    static bool announced;
    static unsigned attempts;
    if (announced == carrierUp) {
        attempts = 0;
        return;
    }
    if (notifyLink(device, carrierUp) || ++attempts == 3) {
        announced = carrierUp;
        attempts = 0;
    }
}

void ax210TimerFired(OSObject *owner, IOTimerEventSource *sender) {
    auto *self = static_cast<WTLWireless *>(owner);
    if (!self || self->radioStopping || !ax210Station) return;
    sender->setTimeoutUS(1000);
    ax210Station->tick();

    association.draining = ax210Station->isDisconnectPending();
    if (association.pending && ax210Station->lastJoinResult() != MTK_JOIN_PENDING) {
        mtk_status status{};
        ax210Station->coreStatus(&status);
        completeJoin(status);
    }

    if (ax210Station->isLinkUp() && ax210Station->isPortOpen() && ax210Station->isReady()) {
        for (unsigned i = 0; i < 32; ++i) {
            if (!pendingLength)
                pendingLength = qcom_macos_ethernet_take(pendingFrame, sizeof(pendingFrame));
            if (!pendingLength || ax210Station->txEthernetBytes(pendingFrame, pendingLength) == MTK_TX_STALL) break;
            pendingLength = 0;
        }
    }
    if (ax210Station->ticks() % 200) return;
    QcomMacosAx210::StatusSample s{};
    ax210Station->sampleStatus(s);
    Sample next = {s.scans, s.scanFails, s.bssCount, s.rxBeacons, s.rxEvents, s.joins, s.joinState,
                   s.lastResult, s.channel, s.linkUp, s.portOpen, s.ptkInstalled,
                   s.m1, s.m2, s.m3, s.m4, s.txPackets, s.rxPackets, s.txFreed, s.badAccess, s.cmdFails};
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    latest = next;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
}

// Do not call IONetworkController::setLinkStatus from the station gate.
// It can synchronously re-enter the network controller's work loop.
void worker(void *, wait_result_t) {
    record(1);
    // Let USB/GPU finish their GCC votes and publish the TimeSync interface.
    IOSleep(3000);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (handle) qcom_macos_radio_static_init();
    if (!handle || OSMetaClass::postModLoad(handle) != kOSReturnSuccess) {
        record(2, -1);
    } else {
        IOService *provider = IOService::getResourceService();
        auto *device = OSTypeAlloc(WTLWireless);
        if (!provider || !device || !device->init(nullptr) || !device->attach(provider)) {
            OSSafeReleaseNULL(device);
            record(2, -2);
        } else if (device->start(provider)) {
            __atomic_store_n(&station, device, __ATOMIC_RELEASE);
            unsigned announced = 0, announcedPower = 0;
            int announcedManager = 0;
            bool available = false;
            uint64_t retryAt = 0;
            while (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
                const unsigned power = __atomic_load_n(&powerCompletions, __ATOMIC_ACQUIRE);
                const int manager = __atomic_load_n(&managerPid, __ATOMIC_ACQUIRE);
                const bool repeat = retryAt && mach_absolute_time() >= retryAt;
                if (nativeWifi && (!available || manager != announcedManager || repeat || power != announcedPower)) {
                    char name[16];
                    if (qcom_macos_wireless_name(name, sizeof name)) {
                        // Publish once at registration and once per manager
                        // discovery. A power acknowledgement is not a new
                        // registration and must not restart discovery.
                        if (!available || manager != announcedManager || repeat) {
                            const int post = qcom_macos_wifi_available_event(name, true);
                            available = true;
                            // The first GET may precede the event subscription.
                            // Allow one delayed announcement per daemon start.
                            retryAt = 0;
                            if (manager != announcedManager)
                                clock_interval_to_deadline(750, NSEC_PER_MSEC, &retryAt);
                            announcedManager = manager;
                            qcom_macos_network_log("[q8b-wlan] available=1 post=%d manager=%d retry=%u\n",
                                            post, manager, unsigned(repeat));
                        }
                        if (power != announcedPower) {
                            announcedPower = power;
                            const int changed = qcom_macos_wifi_power_event(name, true);
                            qcom_macos_network_log("[q8b-wlan] power=%u post=%d\n", power, changed);
                        }
                    }
                }
                publishLink(device);
                if (announced != __atomic_load_n(&scanCompletions, __ATOMIC_ACQUIRE)) {
                    ++announced;
                    char name[16];
                    if (qcom_macos_wireless_name(name, sizeof name)) {
                        const int cached = qcom_macos_wifi_cache_event(name);
                        const int post = qcom_macos_wifi_scan_event(name);
                        qcom_macos_network_log("[q8b-wlan] scan=%u post=%d cache=%d\n", announced, post, cached);
                    }
                }
                IOSleep(20);
            }
            __atomic_store_n(&station, nullptr, __ATOMIC_RELEASE);
            char name[16];
            if (available && qcom_macos_wireless_name(name, sizeof name)) {
                const int post = qcom_macos_wifi_available_event(name, false);
                qcom_macos_network_log("[q8b-wlan] available=0 post=%d\n", post);
            }
            device->radioStop();
        } else {
            device->radioStop();
        }
    }
    // Failures before the PCIe4 probe still leave PCIe3a available.
    if (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) radxa_q8b_lan_start();
    __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

void WTLWireless::step(const char *state) {
    qcom_macos_network_log("[q8b-wifi] %s\n", state);
    setProperty("MtkState", state);
}

void WTLWireless::setNum(const char *key, uint64_t value, unsigned bits) {
    setProperty(key, value, bits);
}

int WTLWireless::fwOwn() {
    for (int i = 1; i <= 10; ++i) {
        wr(kLpControl, 1);
        if (pollMsec(kLpControl, kOwnSync, kOwnSync, 50, 1)) return i;
    }
    return -1;
}

int WTLWireless::drvOwn() {
    for (int i = 1; i <= 10; ++i) {
        wr(kLpControl, 2);
        if (pollMsec(kLpControl, kOwnSync, 0, 50, 1)) return i;
    }
    return -1;
}

bool WTLWireless::start(IOService *provider) {
    if (!IOService::start(provider)) { record(2, -3); return false; }
    // Join before probing the slot so shutdown also reaches the wired fallback.
    PMinit();
    provider->joinPMtree(this);
    workLoop = IOWorkLoop::workLoop();
    bss = IONewZero(MtkBss, MTK_BSS_CACHE);
    rxTid = IONewZero(MtkRxTid, 8);
    if (!workLoop || !bss || !rxTid) { record(2, -4); return false; }
    if (!qcom_macos_mt_dma_pool_init(qcom_macos_radio_pool_va, qcom_macos_radio_pool_pa, kDmaBytes)) {
        record(3, -1);
        return false;
    }
    record(4);
    mmio = reinterpret_cast<volatile uint8_t *>(radxa_q8b_pcie_wifi_start());
    // PCIe3a and PCIe4 share GCC vote words. Once clock setup is over,
    // wired ports can start even if the E-key slot is empty or firmware fails.
    radxa_q8b_lan_start();
    if (!mmio) { record(4, -1); return false; }
    uint32_t vidDid = 0, subsys = 0, bar0Bytes = 0;
    radxa_q8b_pcie_wifi_info(&vidDid, &subsys, &bar0Bytes);
    if (vidDid == 0x27258086u) {
        mmioLen = bar0Bytes ? bar0Bytes : 0x4000u;
        pciDevice = 0x2725;
        record(5);
        if (!ax210_fw_ucode_len) {
            qcom_macos_network_log("[q8b-ax210] missing embedded ucode blob\n");
            record(5, -3);
            return false;
        }
        ax210Mmio = mmio;
        ax210MmioLen = mmioLen;
        ax210Station = IONewZero(QcomMacosAx210::Core, 1);
        auto *ax210Bss = IONewZero(QcomMacosAx210::BssEntry, QcomMacosAx210::Core::kBssCache);
        auto *ax210Scratch = IONewZero(QcomMacosAx210::Scratch, 1);
        if (!ax210Station || !ax210Bss || !ax210Scratch) { record(5, -4); return false; }
        ax210Owner = this;
        QcomMacosAx210::BusOps bus{};
        bus.read32 = ax210Read32;
        bus.write32 = ax210Write32;
        bus.write8 = ax210Write8;
        bus.delayUs = ax210DelayUs;
        bus.sleepMs = ax210SleepMs;
        bus.allocDma = ax210AllocDma;
        bus.freeDma = ax210FreeDma;
        bus.syncToDevice = ax210SyncTo;
        bus.syncFromDevice = ax210SyncFrom;
        bus.busMaster = ax210BusMaster;
        bus.randomBytes = ax210Random;
        bus.deliverRx = ax210DeliverRx;
        bus.onLink = ax210OnLink;
        bus.onScanDone = ax210OnScanDone;
        bus.log = ax210Log;
        uint8_t boardMac[6] = {};
        const bool hasMac = qcom_macos_wireless_address(boardMac);
        ax210Station->init(bus, ax210Bss, ax210Scratch, ax210_fw_ucode, ax210_fw_ucode_len,
                           ax210_fw_pnvm, ax210_fw_pnvm_len, hasMac ? boardMac : nullptr);
        chipConfirmed = true;
        record(6);
        const int rc = ax210Station->bringUp();
        if (rc) { record(6, rc); return false; }
        if (startFrontEnd() != 0) {
            ax210Station->stop("frontend fail");
            record(6, -9);
            return false;
        }
        ax210Port = fe.ctx;
        qcom_macos_wireless_set_transport(fe.ctx, "AX210-PCIe");
        timer = IOTimerEventSource::timerEventSource(this, ax210TimerFired);
        if (!timer || workLoop->addEventSource(timer) != kIOReturnSuccess) {
            ax210Station->stop("timer fail");
            record(6, -10);
            return false;
        }
        timer->setTimeoutUS(1000);
        registerService();
        record(7);
        return true;
    }
    mmioLen = 0x200000;
    pciDevice = 0x7925;
    chip = mtkChipForPci(pciDevice);
    if (!chip) { record(5, -1); return false; }
    record(5);
    const int fw = fwOwn();
    const int driver = drvOwn();
    uint32_t id = driver > 0 ? rr(kChipId) : 0;
    qcom_macos_network_log("[q8b-wifi] own=%d/%d chip=%x lpctl=%x\n", fw, driver, id, rr(kLpControl));
    if ((id & 0xffff) != chip->id || badAccess) { record(5, -2); return false; }
    chipConfirmed = true;
    mtk_super_init(&super, 8000);
    record(6);
    const int rc = bringUp();
    if (rc) { record(6, rc); return false; }
    registerService();
    record(7);
    return true;
}

int WTLWireless::startFrontEnd() {
    // DEV_INFO uses the same locally administered address as en0.
    void *port = qcom_macos_wireless_port();
    if (!port) return -1;
    fe.version = MTK_CORE_API_V1;
    fe.size = sizeof(fe);
    fe.ctx = port;
    fe.rx_alloc = qcom_macos_wireless_allocate;
    fe.rx = qcom_macos_wireless_receive;
    fe.link = linkChanged;
    feScanDone = ::scanDone;
    ifEnabled = true;
    return 0;
}

void WTLWireless::radioTick() {
    association.draining = disconnectPending;
    if (association.surveying(lastResult, wantMissingSince, ticks)) lastResult = MTK_JOIN_PENDING;
    if (association.pending && lastResult != MTK_JOIN_PENDING) {
        mtk_status status{};
        coreStatus(&status);
        completeJoin(status);
    }
    if (linkUp && portOpen && ifEnabled && !fwDead) {
        for (unsigned i = 0; i < 32; ++i) {
            if (!pendingLength)
                pendingLength = qcom_macos_ethernet_take(pendingFrame, sizeof(pendingFrame));
            if (!pendingLength || txEthernetBytes(pendingFrame, pendingLength) == MTK_TX_STALL) break;
            pendingLength = 0;
        }
    }
    if (ticks % 200) return;
    Sample next = {scans, scanFails, unsigned(nBss), rxBeacons, rxEvents, joins, joinState,
                   lastResult, tgtCh, linkUp, portOpen, ptkInstalled, supp.m1, supp.m2, supp.m3,
                   supp.m4, txPackets, rxPackets, txFreed, badAccess, uniCmdFails};
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    latest = next;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
}

IOReturn WTLWireless::stopOnGate(OSObject *owner, void *, void *, void *, void *) {
    auto *self = static_cast<WTLWireless *>(owner);
    if (!self->radioStopping) {
        self->radioStopping = true;
        if (self->timer) self->timer->cancelTimeout();
        self->ifEnabled = false;
        if (!(ax210Station && self == ax210Owner)) {
            if (self->joinState) self->joinTeardown(3);
            self->secReset();
            mtk_zero(self->wantPmk, sizeof(self->wantPmk));
            mtk_zero(self->eapolQ, sizeof(self->eapolQ));
            if (self->rxTid) for (uint8_t t = 0; t < 8; ++t) self->rxBaStop(t);
            self->freePkts(self->amsduHead);
            self->amsduHead = self->amsduTail = nullptr;
        }
        ax210Port = nullptr;
        if (self->fe.ctx) qcom_macos_wireless_release(self->fe.ctx);
        self->fe = {};
        self->feScanDone = nullptr;
        association = {};
        auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
        linkUpdate = {};
        IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
        pendingLength = 0;
    }
    if (ax210Station && self == ax210Owner) {
        self->quiesced = ax210Station->stop("shutdown");
    } else {
        self->quiesce("shutdown");
    }
    return (!self->chipConfirmed || self->quiesced) ? kIOReturnSuccess : kIOReturnError;
}

void WTLWireless::radioStop() {
    if (!workLoop) return;
    IOReturn result = workLoop->runAction(stopOnGate, this);
    if (result) result = workLoop->runAction(stopOnGate, this);
    if (carrierUp) qcom_macos_ethernet_link(false);
    qcom_macos_network_log("[q8b-radio] stopped=%u chip=%u dma=%u\n", result == kIOReturnSuccess, chipConfirmed, quiesced);
    if (__atomic_load_n(&stage, __ATOMIC_ACQUIRE) == 7) record(8, result ? -1 : 0);
}

void WTLWireless::systemWillShutdown(IOOptionBits specifier) {
    if (specifier == kIOMessageSystemWillRestart || specifier == kIOMessageSystemWillPowerOff)
        qcom_macos_radio_shutdown();
    IOService::systemWillShutdown(specifier);
}

bool qcom_macos_ax210_active(WTLWireless *device) {
    return ax210Station != nullptr && device == ax210Owner;
}

const mtk_core_ops_v6 &qcom_macos_ax210_station_ops() { return kAx210StationOpsV6; }

const char *qcom_macos_ax210_country() { return ax210Station ? ax210Station->country() : "00"; }

int qcom_macos_ax210_wifi_scan(bool cached, QcomMacosWifi::ScanRequest *request) {
    return ax210Station ? ax210Station->wifiScan(cached, request) : -2;
}

extern "C" void qcom_macos_radio_init() {
    auto enabled = [](const char *key) {
        unsigned value = 0;
        return PE_parse_boot_argn(key, &value, sizeof value) && value == 1;
    };
    const bool radio = enabled("q8b-radio");
    const bool serial = enabled("q8b-usb") && enabled("bt-transport-override") && enabled("no-lc");
    if (!serial && !radio && !enabled("q8b-lan")) return;
    if (__atomic_exchange_n(&active, 1u, __ATOMIC_ACQ_REL)) return;
    // The USB controller can serve H4 even with the PCIe station disabled.
    if (serial) {
        OSSharedPtr<IORegistryEntry> node(IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane), OSNoRetain);
        h4 = node && node->propertyExists("transport-encoding") && node->propertyExists("transport-speed");
        if (h4) qcom_macos_bt_serial_init();
    }
    if (radio) {
        nativeWifi = enabled("q8b-wlan");
        // Requests and console sampling can start before the station is published.
        __atomic_store_n(&sampleLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
        thread_t thread = nullptr;
        if (sampleLock && kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
            thread_deallocate(thread);
            return;
        }
        record(1, -1);
    }
    radxa_q8b_lan_start();
    __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
}

extern "C" void qcom_macos_radio_shutdown() {
    if (!__atomic_load_n(&active, __ATOMIC_ACQUIRE)) return;
    if (h4) qcom_macos_bt_serial_stop();
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    radxa_q8b_lan_shutdown();
    for (unsigned i = 0; i < 1000; ++i) {
        if (__atomic_load_n(&finished, __ATOMIC_ACQUIRE)) return;
        IOSleep(10);
    }
    qcom_macos_network_log("[q8b-radio] stop timeout\n");
}

// Read_BD_ADDR is the identity of the actual USB controller. Publish it only
// on this boot's H4 bridge after the firmware and HCI checks have passed.
extern "C" int qcom_macos_bt_publish_h4(const qcom_macos_bt_address *address) {
    if (!h4 || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return ENXIO;
    constexpr uint8_t zero[6] = {};
    constexpr uint8_t broadcast[6] = {255, 255, 255, 255, 255, 255};
    if (!address || !memcmp(address->bytes, zero, sizeof zero) ||
        !memcmp(address->bytes, broadcast, sizeof broadcast)) return EINVAL;
    OSSharedPtr<IORegistryEntry> node(IORegistryEntry::fromPath("/arm-io/bluetooth", gIODTPlane), OSNoRetain);
    OSSharedPtr<IORegistryEntry> chosen(IORegistryEntry::fromPath("/chosen", gIODTPlane), OSNoRetain);
    if (!node || !chosen) return ENODEV;
    OSSharedPtr<OSObject> encoding(node->copyProperty("transport-encoding"), OSNoRetain);
    OSSharedPtr<OSObject> speed(node->copyProperty("transport-speed"), OSNoRetain);
    if (!encoding || !speed) return ENODEV;
    OSSharedPtr<OSData> local(OSData::withBytes(address->bytes, sizeof address->bytes), OSNoRetain);
    if (!local) return ENOMEM;
    static unsigned claimed;
    if (__atomic_exchange_n(&claimed, 1u, __ATOMIC_ACQ_REL)) return EALREADY;
    IOService *provider = IOService::getPlatform();
    auto *entry = new IOService;
    if (!entry || !provider || !entry->init()) {
        OSSafeReleaseNULL(entry);
        return ENOMEM;
    }
    entry->setName("bluetooth");
    const bool ok = entry->setProperty("device_type", "bluetooth") &&
        entry->setProperty("transport-encoding", encoding.get()) && entry->setProperty("transport-speed", speed.get()) &&
        entry->setProperty("local-mac-address", local.get()) &&
        node->setProperty("local-mac-address", local.get()) &&
        chosen->setProperty("mac-address-bluetooth0", local.get()) && entry->attach(provider);
    if (ok) {
        entry->registerService();
        qcom_macos_bt_mark_ready();
    }
    entry->release();
    return ok ? 0 : EIO;
}

// BlueTool looks up the USB HCI by its IOService name. Publish the actual
// parent device only after its WMT owner closes interface zero. The ID ties
// the handoff to that enumeration, even across a USB disconnect/reconnect.
static bool usbProperty(IORegistryEntry *entry, const char *key, unsigned expected) {
    OSSharedPtr<OSObject> object(entry->copyProperty(key), OSNoRetain);
    auto *number = OSDynamicCast(OSNumber, object.get());
    return number && number->unsigned64BitValue() == expected;
}

extern "C" int qcom_macos_publish_bt_controller(uint64_t interfaceID) {
    if (!interfaceID || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return EINVAL;
    OSSharedPtr<OSDictionary> matching(IOService::registryEntryIDMatching(interfaceID), OSNoRetain);
    if (!matching) return ENOMEM;
    OSSharedPtr<IOService> interface(IOService::copyMatchingService(matching.get()), OSNoRetain);
    if (!interface || interface->isInactive() || !interface->metaCast("IOUSBHostInterface") ||
        !usbProperty(interface.get(), "bInterfaceNumber", 0) ||
        !usbProperty(interface.get(), "bInterfaceClass", 0xe0) ||
        !usbProperty(interface.get(), "bInterfaceSubClass", 1) ||
        !usbProperty(interface.get(), "bInterfaceProtocol", 1)) return ENODEV;
    OSSharedPtr<IORegistryEntry> entry(interface->copyParentEntry(gIOServicePlane), OSNoRetain);
    for (unsigned depth = 0; entry && depth < 5; ++depth) {
        if (entry->metaCast("IOUSBHostDevice")) {
            auto *device = OSDynamicCast(IOService, entry.get());
            const bool isMt7925 = device && usbProperty(device, "idVendor", 0x0e8d) &&
                                  usbProperty(device, "idProduct", 0x7925);
            const bool isAx210 = device && usbProperty(device, "idVendor", 0x8087) &&
                                 usbProperty(device, "idProduct", 0x0032);
            if (!device || device->isInactive() || (!isMt7925 && !isAx210) || interface->isInactive()) return ENODEV;
            if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return EBUSY;
            unsigned transport = 0;
            if (!PE_parse_boot_argn("bt-transport-override", &transport, sizeof transport)) {
                unsigned preload = 0;
                if (!PE_parse_boot_argn("q8b-wmt", &preload, sizeof preload) || preload != 1) return EINVAL;
                const bool validClass = isAx210
                    ? (usbProperty(device, "bDeviceClass", 0xe0) &&
                       usbProperty(device, "bDeviceSubClass", 1) &&
                       usbProperty(device, "bDeviceProtocol", 1))
                    : (usbProperty(device, "bDeviceClass", 0xef) &&
                       usbProperty(device, "bDeviceSubClass", 2) &&
                       usbProperty(device, "bDeviceProtocol", 1));
                if (!validClass) return ENODEV;
                qcom_macos_network_log("[q8b-bt] match=external\n");
                return 0;
            }
            if (transport) return EINVAL;
            constexpr auto name = "Bluetooth USB Host Controller";
            device->setName(name);
            return strcmp(device->getName(), name) ? EIO : 0;
        }
        entry.reset(entry->copyParentEntry(gIOServicePlane), OSNoRetain);
    }
    return ENODEV;
}

// Only the entry point selects the buffer domain. Request fields are untrusted.
static int wirelessRequest(unsigned long command, void *data, void *kernelBuffer, QcomMacosWifi::Cursor *cursor) {
    if (!data || (command != QcomMacosWifi::Get && command != QcomMacosWifi::Set)) return EINVAL;
    // The worker retains the station for this boot. Removal clears the
    // publication before stopOnGate cancels its work and quiesces DMA.
    auto *device = __atomic_load_n(&station, __ATOMIC_ACQUIRE);
    const auto &request = *static_cast<const QcomMacosWifi::Request *>(data);
    const int type = request.type;
    const bool join = command == QcomMacosWifi::Set && (type == QcomMacosWifi::Associate ||
        type == QcomMacosWifi::Disassociate || type == QcomMacosWifi::Deauthenticate);
    const bool result = command == QcomMacosWifi::Get && type == QcomMacosWifi::Result;
    const bool track = type == QcomMacosWifi::Power || type == QcomMacosWifi::Scan ||
        type == QcomMacosWifi::ScanMultiple || type == QcomMacosWifi::Result || type == 435 || type == 441;
    static unsigned entered, completed;
    const unsigned sequence = track ? __atomic_add_fetch(&entered, 1u, __ATOMIC_RELAXED) : 0;
    if (sequence && sequence <= 128)
        qcom_macos_network_log("[q8b-wlan] enter=%u type=%d get=%u ready=%u\n", sequence, type, command == QcomMacosWifi::Get,
                        device != nullptr);
    const unsigned capacity = request.length;
    QcomMacosWifi::AssociationFormat format{};
    int rc = ENXIO;
    if (device && !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        rc = join ? systemJoin(device, request, kernelBuffer, format) :
                    qcom_macos_wifi_ioctl(device, command, data, kernelBuffer, cursor);
    }
    // Count both transports, even before manager discovery. Keep the last
    // association tuple together, outside the work loop and all buffer copies.
    if (auto *lock = __atomic_load_n(&sampleLock, __ATOMIC_ACQUIRE)) {
        auto flags = IOSimpleLockLockDisableInterrupt(lock);
        if (kernelBuffer) ++wifi.kernelRequests;
        else ++wifi.ioctlRequests;
        if (join) {
            ++wifi.joinRequests;
            wifi.joinOp = type;
            wifi.joinLength = capacity;
            wifi.joinRc = rc;
            // A failed join is commonly followed by a leave in the same
            // heartbeat. Retain the association's status independently.
            if (type == QcomMacosWifi::Associate) {
                ++wifi.associations;
                wifi.associationLength = capacity;
                wifi.associationRc = rc;
                wifi.format = format;
            }
        } else if (command == QcomMacosWifi::Set && (type == QcomMacosWifi::Scan || type == QcomMacosWifi::ScanMultiple)) {
            ++wifi.scanRequests;
            if (!rc) ++wifi.scanAccepted;
        } else if (result) {
            ++wifi.resultRequests;
            // GET11 also supports a short result with a complete fixed header.
            if (!rc && request.length >= offsetof(QcomMacosWifi::ScanResult, elements)) ++wifi.rows;
            if (rc == EIO) ++wifi.ends;
        }
        IOSimpleLockUnlockEnableInterrupt(lock, flags);
    }
    if (join) {
        static unsigned actions;
        if (__atomic_fetch_add(&actions, 1u, __ATOMIC_RELAXED) < 32)
            qcom_macos_network_log("[q8b-wlan] join_op=%d len=%u rc=%d pid=%d\n", type, capacity, rc, proc_selfpid());
        return rc;
    }
    // Keep the manager's full-size result trace separate from the totals.
    if (result) {
        static unsigned delivered, ends;
        const int manager = __atomic_load_n(&managerPid, __ATOMIC_ACQUIRE);
        if (manager > 1 && proc_selfpid() == manager) {
            if (!rc && capacity >= sizeof(QcomMacosWifi::ScanResult) &&
                __atomic_add_fetch(&delivered, 1u, __ATOMIC_RELAXED) == 1)
                qcom_macos_network_log("[q8b-wlan] get=1 type=%d len=%u rc=0 pid=%d\n", type, capacity, manager);
            // An empty cache can return EIO before the first copyout.
            if (rc == EIO && __atomic_load_n(&delivered, __ATOMIC_RELAXED)) {
                const unsigned count = __atomic_add_fetch(&ends, 1u, __ATOMIC_RELAXED);
                if (count <= 64)
                    qcom_macos_network_log("[q8b-wlan] manager=%d lists=%u delivered=%u\n", manager, count,
                                    __atomic_load_n(&delivered, __ATOMIC_RELAXED));
            }
        }
    }
    if (!rc && command == QcomMacosWifi::Set && type == QcomMacosWifi::Power)
        __atomic_add_fetch(&powerCompletions, 1u, __ATOMIC_RELEASE);
    if (!rc && command == QcomMacosWifi::Get && type == QcomMacosWifi::Power) {
        const int pid = proc_selfpid();
        if (pid > 1 && pid != __atomic_load_n(&managerPid, __ATOMIC_ACQUIRE)) {
            char name[32] = {};
            proc_name(pid, name, sizeof name);
            if (!strcmp(name, "airportd")) {
                static int loggedManager;
                if (__atomic_exchange_n(&loggedManager, pid, __ATOMIC_ACQ_REL) != pid) {
                    qcom_macos_network_log("[q8b-wlan] get=1 type=%d len=%u rc=0 pid=%d\n", type, capacity, pid);
                    __atomic_store_n(&managerPid, pid, __ATOMIC_RELEASE);
                }
            }
        }
    }
    if (sequence) {
        const unsigned done = __atomic_add_fetch(&completed, 1u, __ATOMIC_RELAXED);
        if (sequence <= 128)
            qcom_macos_network_log("[q8b-wlan] return=%u rc=%d pending=%u\n", sequence, rc,
                            __atomic_load_n(&entered, __ATOMIC_RELAXED) - done);
    }
    return rc;
}

extern "C" int qcom_macos_wireless_request(unsigned long command, void *data) {
    return wirelessRequest(command, data, nullptr, nullptr);
}

extern "C" int qcom_macos_wireless_kernel_request(unsigned long command, void *data, void *kernelBuffer,
                                           QcomMacosWifi::Cursor *cursor) {
    if (!kernelBuffer || !cursor) return EINVAL;
    return wirelessRequest(command, data, kernelBuffer, cursor);
}

extern "C" unsigned qcom_macos_wifi_status(char *row, unsigned cap) {
    auto *lock = __atomic_load_n(&sampleLock, __ATOMIC_ACQUIRE);
    if (!row || !cap || !lock || !nativeWifi) return 0;
    auto flags = IOSimpleLockLockDisableInterrupt(lock);
    const WifiSample s = wifi;
    const unsigned done = __atomic_load_n(&scanCompletions, __ATOMIC_ACQUIRE);
    const unsigned link = latest.associated, port = latest.authorized;
    IOSimpleLockUnlockEnableInterrupt(lock, flags);
    const int n = snprintf(row, cap, "[q8b-wlan] kernel=%u ioctl=%u scan_req=%u scan_ok=%u scan_done=%u "
                           "get11=%u rows=%u end=%u joins=%u op=%d len=%u rc=%d link=%u port=%u "
                           "assoc=%u/%u/%d auth=%u/%u/%u event=%u/%d",
                           s.kernelRequests, s.ioctlRequests, s.scanRequests, s.scanAccepted, done,
                           s.resultRequests, s.rows, s.ends,
                           s.joinRequests, s.joinOp, s.joinLength, s.joinRc, link, port,
                           s.associations, s.associationLength, s.associationRc,
                           s.format.lower, s.format.upper, s.format.cipher, s.notifiedResult, s.notificationRc);
    return n > 0 && static_cast<unsigned>(n) < cap ? unsigned(n) : 0;
}

extern "C" bool qcom_macos_radio_join(const uint8_t *data, unsigned size) {
    auto *device = __atomic_load_n(&station, __ATOMIC_ACQUIRE);
    if (!device || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE) || size <= 32 || size > 64)
        return false;
    JoinCommand command{};
    command.source = JoinOwner::Host;
    command.modern = true;
    auto &params = command.params;
    params.version = MTK_USER_API_VERSION;
    params.ssid_len = static_cast<uint8_t>(size - sizeof(params.pmk));
    params.key_type = MTK_KEY_PMK;
    memcpy(params.ssid, data, params.ssid_len);
    memcpy(params.pmk, data + params.ssid_len, sizeof(params.pmk));
    return submitJoin(device, command) == 0;
}

extern "C" unsigned qcom_macos_radio_status(char *row, unsigned cap) {
    if (!__atomic_load_n(&active, __ATOMIC_ACQUIRE) || !sampleLock) return 0;
    auto flags = IOSimpleLockLockDisableInterrupt(sampleLock);
    Sample s = latest;
    IOSimpleLockUnlockEnableInterrupt(sampleLock, flags);
    int n = snprintf(row, cap, "[q8b-radio] stage=%u rc=%d scans=%u fail=%u bss=%u beacon=%u events=%u "
                     "joins=%u state=%u result=%u ch=%u link=%u port=%u ptk=%u eapol=%u/%u/%u/%u "
                     "tx=%u rx=%u freed=%u bad=%u mcu=%u",
                     __atomic_load_n(&stage, __ATOMIC_ACQUIRE), __atomic_load_n(&error, __ATOMIC_RELAXED),
                     s.scans, s.failures, s.bss, s.beacons, s.events, s.joins, s.state, s.result, s.channel,
                     s.associated, s.authorized, s.protectedLink, s.m1, s.m2, s.m3, s.m4, s.tx, s.rx, s.ack, s.bad, s.mcu);
    return n > 0 && static_cast<unsigned>(n) < cap ? unsigned(n) : 0;
}
