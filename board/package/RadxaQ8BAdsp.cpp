// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dragon Q8B, SC8280XP. Board wiring from remoteproc@3000000 and smp2p-adsp.
// Linux qcom_q6v5_pas (sm8250_adsp_resource), qcom_glink_smem and qcom_pd_mapper.
// Based on UniXNU-sheng AdspProbe and ShengQrtr. Only the worker touches PAS,
// the FIFOs or protocol objects. A client callback may enqueue a reply.
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "QcomGlink.h"
#include "QcomMdt.h"
#include "QcomQmp.h"
#include "QcomQrtr.h"
#include "QcomRpmh.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
#include "ShengAdsp.h"
#include "ShengScm.h"
#ifdef QCOM_MACOS_BUILD_TYPEC
#include "RadxaQ8BTypeCPolicy.h"
#endif

extern "C" {
extern const unsigned char radxa_q8b_adsp_firmware[];
extern const uint64_t radxa_q8b_adsp_firmware_size;
boolean_t pmap_valid_page(ppnum_t);
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_mask(uint32_t, bool);
}

struct ShengAdspChannel {
    struct Message {
        uint32_t length;
        uint8_t bytes[SHENG_ADSP_MAX_MESSAGE];
    };
    char name[QCOM_GLINK_NAME];
    ShengAdspClient client;
    void *context;
    uint32_t size, count;
    bool initiator;
    uint8_t *storage;
    Message *queue;
    unsigned head, pending;
    QcomGlinkChannel *link;
};

namespace {
constexpr uint64_t kImage = 0x86c00000, kImageSize = 0x02000000;
constexpr uint32_t kSmem = 0x80900000, kSmemSize = 0x200000, kMutex = 0x01f40000 + 3 * 0x1000;
constexpr uint32_t kIpcc = 0x00408000, kAoss = 0x0c300000, kRsc = 0x18220000, kTcs = 0xd00;
constexpr uint32_t kDb = 0x80860000, kDbSize = 0x20000, kPage = 0x4000;
constexpr uint32_t kPas = 1, kPid = 2, kIpccIrq = 32 + 229, kWatchdogIrq = 32 + 162;
constexpr uint16_t kInbound = 443, kOutbound = 429, kDesc = 478, kTx = 479, kRx = 480;
constexpr uint32_t kFatal = 1, kReady = 2, kHandover = 4, kStopAck = 8;
constexpr unsigned kQueue = 32;
enum Phase : unsigned { Idle, Running, Stopping, Quarantined };
enum Stage : int {
    Thread = 1, Firmware, Mapping, Smp2p, LoadState, Power, InitImage, MemSetup,
    Copy, AuthReset, WaitReady, Glink, Version, Audio, Shutdown, Stopped
};
enum LinkBits : unsigned { VersionUp = 1, RouterUp = 2, AudioUp = 4, Preloaded = 8, Polling = 16 };

unsigned phase, pending, watchdog;
thread_t owner;
struct Status {
    int stage, rc;
    unsigned slave, link, rx, tx, replies;
} status;

void stage(int step, int rc = 0) {
    __atomic_store_n(&status.rc, rc, __ATOMIC_RELAXED);
    __atomic_store_n(&status.stage, step, __ATOMIC_RELEASE);
}

bool running() {
    return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Running;
}

uint64_t deadline(unsigned ms) {
    uint64_t end;
    clock_interval_to_deadline(ms, NSEC_PER_MSEC, &end);
    return end;
}

void signalWorker() {
    __atomic_store_n(&pending, 1u, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&pending));
}

void waitForWork(unsigned ms) {
    if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) return;
    assert_wait_timeout(reinterpret_cast<event_t>(&pending), THREAD_UNINT, ms, NSEC_PER_MSEC);
    if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL))
        clear_wait(current_thread(), THREAD_AWAKENED);
    else
        thread_block(THREAD_CONTINUE_NULL);
}

struct Window {
    IOMemoryMap *map;
    volatile uint8_t *va;

    bool open(uint64_t base, uint32_t size, IOOptionBits cache = kIOMapInhibitCache) {
        const uint64_t offset = base & (kPage - 1);
        const uint64_t span = (offset + size + kPage - 1) & ~uint64_t(kPage - 1);
        auto *memory = IODeviceMemory::withRange(base - offset, span);
        if (!memory) return false;
        map = memory->map(kIOMapAnywhere | cache);
        memory->release();
        if (!map || !map->getVirtualAddress() || map->getLength() != span) {
            close();
            return false;
        }
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress() + offset);
        return true;
    }
    void close() {
        OSSafeReleaseNULL(map);
        va = nullptr;
    }
    uint32_t read(uint32_t offset) const {
        return *reinterpret_cast<volatile uint32_t *>(va + offset);
    }
    void write(uint32_t offset, uint32_t value) const {
        *reinterpret_cast<volatile uint32_t *>(va + offset) = value;
        asm volatile("dsb sy" ::: "memory");
    }
};

Window smemWindow, mutexWindow, ipcc, aoss, rsc;
QcomSmem smem;
QcomSmp2p p2p;
QcomQmp qmp;
QcomGlink glink;
QcomQrtr router;
QcomMdtImage image;
IOBufferMemoryDescriptor *metadata;
uint64_t metadataPa;
bool initialized, started, loaded, voted, preloaded, pasStopped;
int stopEntry;
unsigned irqActive;
bool ipccAttached, watchdogAttached;

bool reserved(uint64_t base, uint64_t size) {
    for (uint64_t pa = base; pa < base + size; pa += kPage)
        if (pmap_valid_page(ppnum_t(pa / kPage))) return false;
    return true;
}

void ring(uint32_t client, uint32_t signal) {
    asm volatile("dsb sy" ::: "memory");
    ipcc.write(QCOM_IPCC_SEND, qcom_ipcc_id(client, signal));
}

void kickSmp2p() { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P); }
void kickGlink(void *) { ring(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP); }
void kickAop(void *) { ring(QCOM_IPCC_CLIENT_AOP, QCOM_IPCC_SIGNAL_GLINK_QMP); }

void ipccInterrupt(void *) {
    // IPCC is a level summary. Leave a foreign doorbell for its owner.
    for (unsigned i = 0; i < 32; ++i) {
        const uint32_t id = ipcc.read(QCOM_IPCC_RECV_ID);
        if (id == QCOM_IPCC_NONE) break;
        if (id != qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P) &&
            id != qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP)) {
            armcpu_spi_mask(kIpccIrq, true);
            __atomic_store_n(&irqActive, 0u, __ATOMIC_RELEASE);
            break;
        }
        ipcc.write(QCOM_IPCC_RECV_CLEAR, id);
    }
    signalWorker();
}

void watchdogInterrupt(void *) {
    __atomic_store_n(&watchdog, 1u, __ATOMIC_RELEASE);
    signalWorker();
}

void doorbells(bool enable) {
    // ArmCpu keeps registered handlers for the lifetime of the kernel. Keep
    // only the IPCC page mapped across stops. A busy GIC route uses timed RX.
    if (enable) {
        __atomic_store_n(&watchdog, 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&irqActive, 1u, __ATOMIC_RELEASE);
        if (!ipccAttached)
            ipccAttached = !armcpu_spi_attach(kIpccIrq, false, ipccInterrupt, nullptr, nullptr, nullptr);
        if (!ipccAttached) __atomic_store_n(&irqActive, 0u, __ATOMIC_RELEASE);
        if (!watchdogAttached)
            watchdogAttached = !armcpu_spi_attach(kWatchdogIrq, true, watchdogInterrupt, nullptr, nullptr, nullptr);
    }
    if (watchdogAttached) armcpu_spi_mask(kWatchdogIrq, !enable);
    if (!ipccAttached) return;
    if (!enable) armcpu_spi_mask(kIpccIrq, true);
    const uint32_t reg = enable ? QCOM_IPCC_RECV_ENABLE : QCOM_IPCC_RECV_DISABLE;
    ipcc.write(reg, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P));
    ipcc.write(reg, qcom_ipcc_id(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_GLINK_QMP));
    if (enable && __atomic_load_n(&irqActive, __ATOMIC_ACQUIRE)) armcpu_spi_mask(kIpccIrq, false);
}

// Serialize partition walks with both allocators. The DSP publishes its
// inbound item and RX FIFO independently, often after the first interrupt.
int item(uint16_t id, uint32_t allocation, volatile uint8_t *&data, uint32_t &bytes) {
    for (unsigned tries = 0; tries < 1000; ++tries) {
        mutexWindow.write(0, 1);
        if (mutexWindow.read(0) != 1) {
            IODelay(10);
            continue;
        }
        asm volatile("dmb osh" ::: "memory");
        QcomSmemPartition part;
        uint32_t offset = 0;
        int rc = qcom_smem_partition(&smem, QCOM_SMEM_HOST_APPS, kPid, &part);
        if (!rc) rc = qcom_smem_find(&smem, &part, id, &offset, &bytes);
        if (rc == QcomSmemMissing && allocation) {
            rc = qcom_smem_alloc(&smem, &part, id, allocation);
            if (!rc) rc = qcom_smem_find(&smem, &part, id, &offset, &bytes);
        }
        asm volatile("dsb sy" ::: "memory");
        mutexWindow.write(0, 0);
        if (rc) return rc;
        if ((offset & 3) || bytes < allocation || offset > kSmemSize || bytes > kSmemSize - offset)
            return -EINVAL;
        data = smem.base + offset;
        return 0;
    }
    return -EBUSY;
}

int readSlave() {
    if (__atomic_load_n(&watchdog, __ATOMIC_ACQUIRE)) return -EIO;
    if (!p2p.in) {
        volatile uint8_t *data = nullptr;
        uint32_t size = 0;
        const int rc = item(kInbound, 0, data, size);
        if (rc == QcomSmemMissing) return 0;
        if (rc || size < QCOM_SMP2P_ITEM_BYTES) return rc ? rc : -EINVAL;
        p2p.in = reinterpret_cast<volatile uint32_t *>(data);
    }
    if (!p2p.in[0] || !(p2p.in[1] & 0xff)) return 0;
    if (qcom_smp2p_check_in(p2p.in, QCOM_SMEM_HOST_APPS, kPid)) return -EINVAL;
    uint32_t value = 0, changed = 0;
    if (!p2p.out) {
        const int index = qcom_smp2p_find_in(&p2p, "slave-kernel");
        if (index >= 0) value = qcom_smp2p_in_value(&p2p, index);
    } else if (qcom_smp2p_service(&p2p, "slave-kernel", &value, &changed)) {
        kickSmp2p();
    }
    __atomic_store_n(&status.slave, value, __ATOMIC_RELEASE);
    return (value & kFatal) ? -EIO : 0;
}

int startSmp2p() {
    smem = {smemWindow.va, kSmemSize};
    p2p = {};
    // A previous PAS shutdown can leave the last ready/stop-ack in SMEM.
    // On first attach, inspect the remote before writing the AP's item.
    int rc = pasStopped ? 0 : readSlave();
    const unsigned slave = __atomic_load_n(&status.slave, __ATOMIC_ACQUIRE);
    preloaded = slave != 0;
    if (rc) return rc;
    if (preloaded && (slave & (kReady | kStopAck)) != kReady) return -EBUSY;
    volatile uint8_t *out = nullptr;
    uint32_t bytes = 0;
    rc = item(kOutbound, QCOM_SMP2P_ITEM_BYTES, out, bytes);
    if (rc) return rc;
    auto *words = reinterpret_cast<volatile uint32_t *>(out);
    if (preloaded && words[0]) {
        // Keep existing AP entries and restart acknowledgement intact.
        if (qcom_smp2p_check_in(words, kPid, QCOM_SMEM_HOST_APPS)) return -EINVAL;
        p2p.out = words;
        p2p.remote_pid = kPid;
        p2p.ssr_acked = (words[4] & QCOM_SMP2P_FLAG_RESTART_ACK) != 0;
    } else {
        qcom_smp2p_init_out(&p2p, words, QCOM_SMEM_HOST_APPS, kPid);
        stopEntry = qcom_smp2p_add_entry(&p2p, "master-kernel");
        if (stopEntry < 0) return -EINVAL;
    }
    kickSmp2p();
    return 0;
}

int waitQmp() {
    while (qmp.state != QcomQmpOpen) {
        const int before = qmp.state;
        const uint64_t end = deadline(1000);
        while (qcom_qmp_step(&qmp) == before) {
            if (mach_absolute_time() >= end) {
                qcom_qmp_abandon(&qmp);
                return -ETIMEDOUT;
            }
            IOSleep(1);
        }
        if (qmp.state < 0) return qmp.state;
    }
    return 0;
}

int loadState(bool enable) {
    if (enable) {
        qcom_qmp_init(&qmp, reinterpret_cast<volatile uint32_t *>(aoss.va), 0x400, kickAop, nullptr);
        const int rc = waitQmp();
        if (rc) return rc;
    }
    const char *msg = enable ? "{class: image, res: load_state, name: adsp, val: on}"
                             : "{class: image, res: load_state, name: adsp, val: off}";
    const int result = qcom_qmp_send(&qmp, msg);
    if (result != QcomQmpSending) return result;
    const int rc = waitQmp();
    if (!rc) loaded = enable;
    return rc;
}

// apps_rsc DRV 2 has two active TCSs. Iris owns TCS 1. Poll TCS 0's
// acknowledged commands directly so neither driver races on IRQ_ENABLE.
uint32_t addresses[3], levels[3];

int readRails() {
    Window db = {};
    if (!db.open(kDb, kDbSize)) return -ENOMEM;
    auto *copy = static_cast<uint32_t *>(IOMallocData(kDbSize));
    if (copy)
        for (unsigned i = 0; i < kDbSize / 4; ++i) copy[i] = db.read(i * 4);
    db.close();
    if (!copy) return -ENOMEM;
    const char *names[] = {"lcx.lvl", "lmx.lvl", "xo.lvl"};
    int rc = 0;
    for (unsigned i = 0; i < 3; ++i) {
        QcomRpmhResource resource;
        rc = qcom_cmd_db_find(reinterpret_cast<uint8_t *>(copy), kDbSize, names[i], &resource);
        if (rc || (resource.address >> 16) != 3) {
            IOLog("[q8b-adsp] cmd-db %s rc=%d\n", names[i], rc);
            rc = -ENOENT;
            break;
        }
        addresses[i] = resource.address;
        if (i == 2) levels[i] = 3; // RPMH_CXO_CLK, the shared bi_tcxo
        else if (qcom_rpmh_level_index(&resource, UINT32_MAX, &levels[i]) || !levels[i]) {
            rc = -EINVAL;
            break;
        }
    }
    IOFreeData(copy, kDbSize);
    return rc;
}

int proxyVote(bool enable) {
    const auto layout = qcom_rsc_layout(rsc.read(0));
    if (rsc.read(kTcs + layout.cmd_enable) || (rsc.read(kTcs + layout.control) & (1u << 24)))
        return -EBUSY;
    // Retain the shared XO floor for the firmware-configured display and PCIe.
    const uint32_t off[] = {0, 0};
    const unsigned count = enable ? 3 : 2;
    QcomRpmhWrite writes[16];
    const unsigned n = qcom_rpmh_active_request(&layout, 0, addresses, enable ? levels : off, count, writes, 16);
    if (!n) return -EINVAL;
    for (unsigned i = 0; i < n; ++i) rsc.write(kTcs + writes[i].offset, writes[i].value);
    const uint64_t end = deadline(100);
    constexpr uint32_t done = (1u << 8) | (1u << 16);
    unsigned polls = 0;
    do {
        if (polls++ < 20) IODelay(10);
        else IOSleep(1);
        if (!(rsc.read(kTcs + layout.status) & 1)) continue;
        unsigned i = 0;
        for (; i < count; ++i) {
            const uint32_t value = rsc.read(kTcs + layout.cmd_data + 4 + layout.cmd_stride * i);
            if (value == UINT32_MAX || (value & done) != done) break;
        }
        if (i != count) continue;
        const unsigned m = qcom_rpmh_finish(&layout, 0, writes, 16);
        for (unsigned j = 0; j < m; ++j) rsc.write(kTcs + writes[j].offset, writes[j].value);
        voted = enable;
        return rsc.read(kTcs + layout.cmd_enable) ? -EIO : 0;
    } while (mach_absolute_time() < end);
    // An outstanding request must retain its programmed commands.
    IOLog("[q8b-adsp] TCS0 status=%x cmd=%x/%x/%x\n", rsc.read(kTcs + layout.status),
          rsc.read(kTcs + layout.cmd_data + 4), rsc.read(kTcs + layout.cmd_data + 4 + layout.cmd_stride),
          rsc.read(kTcs + layout.cmd_data + 4 + 2 * layout.cmd_stride));
    return -ETIMEDOUT;
}

// PAS 1 only. Serialize yielding calls with the video driver, including
// interrupted resumes on x6. Drop the SCM lock before a busy retry.
int pas(uint32_t command, uint32_t info, uint64_t a = 0, uint64_t b = 0) {
    int32_t monitor = 0, service = 0;
    for (unsigned tries = 0; tries < 20; ++tries) {
        uint64_t function = qcom_scm_fn(QCOM_SCM_SVC_PIL, command), session = 0;
        sheng_scm_lock();
        for (unsigned resume = 0; resume < 100000; ++resume) {
            register uint64_t x0 asm("x0") = function, x1 asm("x1") = info, x2 asm("x2") = kPas;
            register uint64_t x3 asm("x3") = a, x4 asm("x4") = b, x5 asm("x5") = 0;
            register uint64_t x6 asm("x6") = session, x7 asm("x7") = 0;
            asm volatile("dsb sy\n\tsmc #0\n\tisb"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :: "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory", "cc");
            monitor = int32_t(x0);
            service = int32_t(x1);
            if (monitor != QCOM_SCM_INTERRUPTED) break;
            function = QCOM_SCM_INTERRUPTED;
            session = x6;
        }
        sheng_scm_unlock();
        if (monitor != QCOM_SCM_V2_EBUSY) break;
        IOSleep(30);
    }
    if (monitor || service) IOLog("[q8b-adsp] PAS op=%u x0=%d x1=%x\n", command, monitor, unsigned(service));
    return monitor ? monitor : service;
}

int readImage(void *, uint64_t offset, void *to, size_t bytes) {
    if (offset > radxa_q8b_adsp_firmware_size || bytes > radxa_q8b_adsp_firmware_size - offset) return -EINVAL;
    memcpy(to, radxa_q8b_adsp_firmware + offset, bytes);
    return 0;
}

int prepareImage() {
    if (radxa_q8b_adsp_firmware_size > kImageSize) return -EINVAL;
    const int rc = qcom_mdt_parse(&image, radxa_q8b_adsp_firmware_size, readImage, nullptr);
    if (rc) return rc;
    const auto &hash = image.segment[image.hash];
    if (image.elf64 || !image.relocatable || qcom_mdt_span(&image) != kImageSize ||
        !hash.file_size || hash.file_size > kPage || qcom_mdt_metadata_size(&image) > kPage)
        return -EINVAL;
    for (unsigned i = 0; i < image.count; ++i) {
        uint64_t at;
        if (image.segment[i].load && qcom_mdt_place(&image, i, kImage, kImageSize, &at)) return -EINVAL;
    }
    constexpr IOOptionBits options = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryPhysicallyContiguous);
    auto *buffer = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, kPage, (1ull << 36) - kPage);
    if (!buffer) return -ENOMEM;
    if (buffer->prepare() != kIOReturnSuccess) {
        buffer->release();
        return -ENOMEM;
    }
    metadata = buffer;
    IOByteCount length = 0;
    metadataPa = buffer->getPhysicalSegment(0, &length, kIOMemoryMapperNone);
    auto *va = static_cast<uint8_t *>(buffer->getBytesNoCopy());
    if (!va || !metadataPa || length < kPage || (metadataPa & (kPage - 1))) return -EIO;
    bzero(va, kPage);
    if (qcom_mdt_metadata(&image, readImage, nullptr, va, kPage)) return -EINVAL;
    uint64_t ctr;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const unsigned line = 4u << ((ctr >> 16) & 15);
    for (unsigned i = 0; i < kPage; i += line) asm volatile("dc civac, %0" :: "r"(va + i) : "memory");
    asm volatile("dsb sy" ::: "memory");
    return 0;
}

void releaseMetadata() {
    if (!metadata) return;
    metadata->complete();
    OSSafeReleaseNULL(metadata);
}

int copyImage() {
    Window region = {};
    if (!region.open(kImage, kImageSize, kIOMapWriteCombineCache)) return -ENOMEM;
    int rc = 0;
    for (unsigned i = 0; i < image.count && running(); ++i) {
        const QcomMdtSegment &s = image.segment[i];
        if (!s.load) continue;
        uint64_t at = 0;
        rc = qcom_mdt_place(&image, i, kImage, kImageSize, &at);
        if (rc) break;
        auto *to = const_cast<uint8_t *>(region.va) + at;
        // The final BSS-only segment of qcadsp8280 has p_offset past EOF.
        if (s.file_size) memcpy(to, radxa_q8b_adsp_firmware + s.file_offset, s.file_size);
        if (s.memory_size > s.file_size) bzero(to + s.file_size, s.memory_size - s.file_size);
    }
    asm volatile("dsb sy" ::: "memory");
    region.close();
    return running() ? rc : -ECANCELED;
}

// Registrations live as long as their public handles. A single consumer
// removes messages, so a pending head is stable while sending without a lock.
IOLock *queueLock;
ShengAdspChannel clients[QCOM_GLINK_MAX_CHANNELS];
unsigned clientCount, consumers;
ShengAdspChannel *routerClient;
QcomGlinkChannel *audioLink;
uint32_t stoppedRxHead;

IOLock *getLock() {
    auto *lock = __atomic_load_n(&queueLock, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    auto *candidate = IOLockAlloc();
    if (!candidate) return nullptr;
    if (__atomic_compare_exchange_n(&queueLock, &lock, candidate, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return candidate;
    IOLockFree(candidate);
    return lock;
}

void flush(ShengAdspChannel &c) {
    IOLockLock(queueLock);
    c.head = c.pending = 0;
    IOLockUnlock(queueLock);
}

void clientState(void *context, QcomGlinkChannel *, int up) {
    auto &c = *static_cast<ShengAdspChannel *>(context);
    if (!up) flush(c);
    if (c.client.state) c.client.state(c.context, up);
}

void clientReceive(void *context, QcomGlinkChannel *, const uint8_t *data, uint32_t bytes) {
    auto &c = *static_cast<ShengAdspChannel *>(context);
    if (c.client.receive) c.client.receive(c.context, data, bytes);
}

// The ADSP queries the AP service locator before starting its protection
// domains. Advertise just the SC8280XP domain table on the IPCRTR channel.
int routerSend(void *, const uint8_t *data, uint32_t bytes) {
    return sheng_adsp_send(routerClient, data, bytes);
}

void locate(void *, QcomQrtr *q, uint32_t port, uint32_t node, uint32_t from,
            const uint8_t *request, uint32_t bytes) {
    const char *audio[] = {"avs/audio", nullptr};
    const char *root[] = {"tms/pdr_enabled", nullptr};
    const QcomPdDomain domains[] = {
        {"msm/adsp/audio_pd", 74, audio}, {"msm/adsp/root_pd", 74, root},
        {"msm/adsp/charger_pd", 74, nullptr}, {"msm/cdsp/root_pd", 76, nullptr}
    };
    uint8_t reply[256];
    const auto n = qcom_servloc_answer(domains, sizeof(domains) / sizeof(domains[0]), request, bytes, reply, sizeof reply);
    if (n && !qcom_qrtr_send_data(q, port, node, from, reply, n))
        __atomic_add_fetch(&status.replies, 1u, __ATOMIC_RELAXED);
}

void routerState(void *, int up) {
    if (!up) return;
    qcom_qrtr_init(&router, 1, routerSend, nullptr);
    qcom_qrtr_add_service(&router, QCOM_SERVLOC_SERVICE, QCOM_SERVLOC_INSTANCE, 1, locate, nullptr);
    qcom_qrtr_start(&router);
}

void routerReceive(void *, const uint8_t *data, uint32_t bytes) {
    qcom_qrtr_receive(&router, data, bytes);
}

int bindClients() {
    const QcomGlinkClient callbacks = {clientState, clientReceive};
    const unsigned count = __atomic_load_n(&clientCount, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i) {
        auto &c = clients[i];
        if (c.link) continue;
        if (!strcmp(c.name, "adsp_apps")) {
            // A passive OPEN may have arrived before AudioReach registered.
            // Publish its actual buffers before delivering the first up callback.
            c.link = audioLink;
            audioLink->storage = c.storage;
            audioLink->intent_size = c.size;
            audioLink->intent_count = c.count;
            audioLink->context = &c;
            audioLink->client = callbacks;
            audioLink->initiator = c.initiator;
            if (c.initiator && !audioLink->remote_open) audioLink->open_sent = 0;
            audioLink->up = 0;
        } else {
            c.link = qcom_glink_channel(&glink, c.name, c.size, c.count, c.storage, &callbacks, &c, c.initiator);
            if (!c.link) return -ENOSPC;
        }
    }
    return 0;
}

int startGlink() {
#ifdef QCOM_MACOS_BUILD_TYPEC
    radxa_q8b_typec_policy_start();
#endif
    if (!routerClient) {
        const ShengAdspClient client = {routerState, routerReceive};
        routerClient = sheng_adsp_channel("IPCRTR", 1200, 8, 0, &client, nullptr);
        if (!routerClient) return -ENOMEM;
    }
    volatile uint8_t *desc = nullptr, *fifo = nullptr;
    uint32_t size = 0;
    int rc = item(kDesc, 32, desc, size);
    if (rc || size != 32) return rc ? rc : -EINVAL;
    auto *d = reinterpret_cast<volatile uint32_t *>(desc);
    // The AP owns only tx.head and rx.tail. Never reset a live AP session.
    if (preloaded && (d[1] || d[2])) return -EBUSY;
    rc = item(kTx, 0x4000, fifo, size);
    if (rc || (size & 7)) return rc ? rc : -EINVAL;
    const QcomGlinkFifo tx = {d + 1, d, fifo, size};
    const QcomGlinkFifo rx = {d + 3, d + 2, nullptr, 0};
    qcom_glink_init(&glink, tx, rx, kickGlink, nullptr);
    // Reserve the remote-initiated GPR name even on a late client start.
    // Zero intents keep the peer from sending data before a receiver exists.
    const QcomGlinkClient empty = {};
    audioLink = qcom_glink_channel(&glink, "adsp_apps", 0, 0, nullptr, &empty, nullptr, 0);
    return audioLink ? bindClients() : -ENOSPC;
}

int pump(bool &retry) {
    const unsigned count = __atomic_load_n(&clientCount, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i) {
        auto &c = clients[i];
        if (!c.link || !c.link->up) continue;
        for (unsigned n = 0; n < kQueue && running(); ++n) {
            IOLockLock(queueLock);
            const auto *m = c.pending ? c.queue + c.head : nullptr;
            IOLockUnlock(queueLock);
            if (!m) break;
            const int rc = qcom_glink_send(&glink, c.link, m->bytes, m->length);
            if (rc == QcomGlinkAgain) {
                retry = true;
                break;
            }
            if (rc) return rc;
            IOLockLock(queueLock);
            c.head = (c.head + 1) % kQueue;
            --c.pending;
            IOLockUnlock(queueLock);
        }
    }
    return 0;
}

int serviceLink() {
#ifdef QCOM_MACOS_BUILD_TYPEC
    uint64_t policyAt = 0;
#endif
    const uint64_t end = deadline(5000);
    while (running()) {
        int rc = readSlave();
        if (rc) return rc;
        if (voted && (__atomic_load_n(&status.slave, __ATOMIC_ACQUIRE) & kHandover)) {
            rc = proxyVote(false);
            if (rc) return rc;
        }
        // SMEM survives PAS shutdown. Send VERSION immediately, but do not
        // replay the old FIFO while the peer still has its previous head.
        if (!glink.rx.data && (!stoppedRxHead || *glink.rx.head != stoppedRxHead)) {
            volatile uint8_t *fifo = nullptr;
            uint32_t size = 0;
            rc = item(kRx, 0, fifo, size);
            if (!rc) {
                if (size < 32 || (size & 7)) return -EINVAL;
                qcom_glink_set_rx(&glink, fifo, size);
            } else if (rc != QcomSmemMissing) {
                return rc;
            }
        }
        rc = bindClients();
        if (rc) return rc;
        if (*glink.tx.tail >= glink.tx.length || (glink.rx.data && *glink.rx.head >= glink.rx.length))
            return -EINVAL;
        asm volatile("dmb osh" ::: "memory");
        rc = qcom_glink_poll(&glink);
        if (rc < 0) return rc;
#ifdef QCOM_MACOS_BUILD_TYPEC
        // AUX training and synchronous IOKit termination can both sleep.
        // Keep the policy manager responsive on the GLINK worker itself.
        if (mach_absolute_time() >= policyAt) {
            radxa_q8b_typec_policy_poll();
            policyAt = deadline(100);
        }
#endif
        bool retry = false;
        rc = pump(retry);
        if (rc) return rc;
        const bool interrupt = __atomic_load_n(&irqActive, __ATOMIC_ACQUIRE);
        unsigned flags = glink.version_agreed ? VersionUp : 0;
        if (routerClient->link->up) flags |= RouterUp;
        if (audioLink->up && audioLink->context) flags |= AudioUp;
        if (preloaded) flags |= Preloaded;
        if (!interrupt) flags |= Polling;
        __atomic_store_n(&status.link, flags, __ATOMIC_RELEASE);
        __atomic_store_n(&status.rx, glink.rx_messages, __ATOMIC_RELAXED);
        __atomic_store_n(&status.tx, glink.tx_messages, __ATOMIC_RELAXED);
        if (glink.version_agreed) stage((flags & AudioUp) ? Audio : Version);
        else if (mach_absolute_time() >= end) return -ETIMEDOUT;
        waitForWork(!interrupt || retry || !glink.version_agreed ? 2 : 50);
    }
    return 0;
}

void disconnect() {
    const unsigned count = __atomic_load_n(&clientCount, __ATOMIC_ACQUIRE);
    for (unsigned i = 0; i < count; ++i) {
        auto &c = clients[i];
        if (c.link && c.link->up) clientState(&c, c.link, 0);
        else flush(c);
        c.link = nullptr;
    }
    __atomic_fetch_and(&status.link, ~(VersionUp | RouterUp | AudioUp), __ATOMIC_RELEASE);
}

int boot() {
    stage(Firmware);
    int rc = prepareImage();
    if (rc) return rc;
    stage(LoadState);
    if (!aoss.open(kAoss, 0x400) || !rsc.open(kRsc, 0x10000)) return -ENOMEM;
    if (!running()) return -ECANCELED;
    rc = loadState(true);
    if (rc) return rc;
    stage(Power);
    rc = readRails();
    if (!rc) rc = proxyVote(true);
    if (rc) return rc;
    if (!running()) return -ECANCELED;
    stage(InitImage);
    rc = pas(QCOM_SCM_PAS_INIT_IMAGE, qcom_scm_args(2, QCOM_SCM_VAL, QCOM_SCM_RW, 0), metadataPa);
    if (rc) return rc;
    initialized = true;
    pasStopped = false;
    stage(MemSetup);
    rc = pas(QCOM_SCM_PAS_MEM_SETUP, qcom_scm_args(3, 0, 0, 0), kImage, qcom_mdt_span(&image));
    if (rc) return rc;
    stage(Copy);
    rc = copyImage();
    if (rc) return rc;
    stage(AuthReset);
    rc = pas(QCOM_SCM_PAS_AUTH_AND_RESET, qcom_scm_args(1, 0, 0, 0));
    if (rc) return rc;
    started = true;
    stage(WaitReady);
    const uint64_t end = deadline(5000);
    while (running()) {
        rc = readSlave();
        if (rc) return rc;
        if ((__atomic_load_n(&status.slave, __ATOMIC_ACQUIRE) & (kReady | kStopAck)) == kReady) {
            releaseMetadata();
            return 0;
        }
        if (mach_absolute_time() >= end) return -ETIMEDOUT;
        waitForWork(5);
    }
    return -ECANCELED;
}

int run() {
    stage(Mapping);
    if (PAGE_SIZE != kPage || !reserved(kImage, kImageSize) || !reserved(kSmem, kSmemSize) || !reserved(kDb, kDbSize))
        return -EBUSY;
    if (!smemWindow.open(kSmem, kSmemSize) || !mutexWindow.open(kMutex, 4) ||
        (!ipcc.map && !ipcc.open(kIpcc, 0x1000))) return -ENOMEM;
    doorbells(true);
    stage(Smp2p);
    int rc = startSmp2p();
    if (rc) return rc;
    if (!preloaded) {
        rc = boot();
        if (rc) return rc;
    }
    if (!running()) return -ECANCELED;
    stage(Glink);
    rc = startGlink();
    return rc ? rc : serviceLink();
}

int shutdownDsp() {
    if (preloaded) return -EBUSY;
    if (started && (__atomic_load_n(&status.slave, __ATOMIC_ACQUIRE) & (kReady | kFatal)) == kReady) {
        if (qcom_smp2p_update(&p2p, stopEntry, 1, 1)) kickSmp2p();
        const uint64_t end = deadline(1000);
        while (!readSlave() && !(__atomic_load_n(&status.slave, __ATOMIC_ACQUIRE) & kStopAck)) {
            if (mach_absolute_time() >= end) {
                IOLog("[q8b-adsp] stop-ack timeout\n");
                break;
            }
            waitForWork(5);
        }
        if (qcom_smp2p_update(&p2p, stopEntry, 1, 0)) kickSmp2p();
    }
    if (initialized) {
        const int rc = pas(QCOM_SCM_PAS_SHUTDOWN, qcom_scm_args(1, 0, 0, 0));
        if (rc) return rc; // Retain protected memory and votes on failed shutdown.
        initialized = started = false;
        pasStopped = true;
        if (audioLink) {
            stoppedRxHead = *glink.rx.head;
            audioLink = nullptr;
        }
    }
    releaseMetadata();
    const int rails = voted ? proxyVote(false) : 0;
    const int state = loaded ? loadState(false) : 0;
    return rails ? rails : state;
}

void worker(void *, wait_result_t) {
    __atomic_store_n(&owner, current_thread(), __ATOMIC_RELEASE);
    int rc = running() ? run() : -ECANCELED;
    const int step = __atomic_load_n(&status.stage, __ATOMIC_ACQUIRE);
    if (rc == -ECANCELED && !running()) rc = 0;
    __atomic_store_n(&phase, Stopping, __ATOMIC_RELEASE);
    if (rc) {
        stage(-step, rc);
        IOLog("[q8b-adsp] stage=%d rc=%d slave=%x qmp=%d\n", step, rc,
              __atomic_load_n(&status.slave, __ATOMIC_ACQUIRE), qmp.state);
    } else stage(Shutdown);
    disconnect();
    const int cleanup = shutdownDsp();
    doorbells(false);
    if (!ipccAttached) ipcc.close();
    rsc.close();
    aoss.close();
    mutexWindow.close();
    smemWindow.close();
    if (cleanup) IOLog("[q8b-adsp] shutdown rc=%d\n", cleanup);
    if (!rc) stage(cleanup ? -Shutdown : Stopped, cleanup);
    __atomic_store_n(&owner, nullptr, __ATOMIC_RELEASE);
    __atomic_store_n(&phase, cleanup ? Quarantined : Idle, __ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

extern "C" ShengAdspChannel *sheng_adsp_channel(const char *name, uint32_t size, uint32_t count, int initiator,
                                                const ShengAdspClient *client, void *context) {
    if (!name || !*name || strnlen(name, QCOM_GLINK_NAME) == QCOM_GLINK_NAME || !client ||
        !size || size > 65536 || !count || count > QCOM_GLINK_MAX_LOCAL_INTENTS) return nullptr;
    auto *lock = getLock();
    if (!lock) return nullptr;
    auto *storage = static_cast<uint8_t *>(IOMallocData(size * count));
    auto *queue = static_cast<ShengAdspChannel::Message *>(IOMallocData(sizeof(ShengAdspChannel::Message) * kQueue));
    ShengAdspChannel *result = nullptr;
    IOLockLock(lock);
    const unsigned n = __atomic_load_n(&clientCount, __ATOMIC_RELAXED);
    bool duplicate = false;
    for (unsigned i = 0; i < n; ++i)
        if (!strcmp(clients[i].name, name)) duplicate = true;
    if (!duplicate && n < QCOM_GLINK_MAX_CHANNELS && storage && queue) {
        result = clients + n;
        strlcpy(result->name, name, sizeof result->name);
        result->client = *client;
        result->context = context;
        result->size = size;
        result->count = count;
        result->initiator = initiator != 0;
        result->storage = storage;
        result->queue = queue;
        __atomic_store_n(&clientCount, n + 1, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
    if (!result) {
        if (storage) IOFreeData(storage, size * count);
        if (queue) IOFreeData(queue, sizeof(ShengAdspChannel::Message) * kQueue);
    } else signalWorker();
    return result;
}

extern "C" int sheng_adsp_send(ShengAdspChannel *c, const void *data, uint32_t length) {
    if (!c || !data || !length) return -2;
    if (length > SHENG_ADSP_MAX_MESSAGE) return -1;
    IOLockLock(queueLock);
    if (!running() || c->pending == kQueue) {
        IOLockUnlock(queueLock);
        return -1;
    }
    auto &m = c->queue[(c->head + c->pending) % kQueue];
    memcpy(m.bytes, data, length);
    m.length = length;
    ++c->pending;
    IOLockUnlock(queueLock);
    signalWorker();
    return 0;
}

// USB-C policy and AudioReach are independent clients of one PAS image.
extern "C" void radxa_q8b_adsp_start(void) {
    auto *lock = getLock();
    if (!lock) return;
    IOLockLock(lock);
    ++consumers;
    unsigned expected = Idle;
    bool start = __atomic_compare_exchange_n(&phase, &expected, Running, false,
                                             __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    IOLockUnlock(lock);
    if (!start) return;
    stage(Thread);
    __atomic_store_n(&status.slave, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&status.link, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&status.rx, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&status.tx, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&status.replies, 0u, __ATOMIC_RELAXED);
    thread_t thread = nullptr;
    const auto rc = kernel_thread_start(worker, nullptr, &thread);
    if (rc == KERN_SUCCESS) thread_deallocate(thread);
    else {
        stage(-Thread, rc);
        __atomic_store_n(&phase, Idle, __ATOMIC_RELEASE);
    }
}

extern "C" void radxa_q8b_adsp_stop(void) {
    auto *lock = __atomic_load_n(&queueLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    bool last = consumers && --consumers == 0;
    unsigned expected = Running;
    bool stop = last && __atomic_compare_exchange_n(&phase, &expected, Stopping, false,
                                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    IOLockUnlock(lock);
    if (!last) return;
    if (stop) signalWorker();
    if (__atomic_load_n(&owner, __ATOMIC_ACQUIRE) == current_thread()) return;
    const uint64_t end = deadline(6000);
    while (__atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Stopping) {
        if (mach_absolute_time() >= end) {
            IOLog("[q8b-adsp] worker stop timeout\n");
            return;
        }
        IOSleep(5);
    }
}

// Check after stop and before releasing any buffer or SMMU translation.
// A stop request, a closed channel or a stop-ack alone cannot establish idle.
extern "C" bool radxa_q8b_adsp_idle(void) {
    return __atomic_load_n(&phase, __ATOMIC_ACQUIRE) == Idle;
}

// stage (negative on failure) / rc / slave-kernel / LinkBits / GLINK RX / TX / locator replies.
extern "C" void radxa_q8b_adsp_status(char *row, unsigned cap) {
    if (!row || !cap) return;
    snprintf(row, cap, "%d/%d/%u/%u/%u/%u/%u",
             __atomic_load_n(&status.stage, __ATOMIC_ACQUIRE), __atomic_load_n(&status.rc, __ATOMIC_RELAXED),
             __atomic_load_n(&status.slave, __ATOMIC_ACQUIRE), __atomic_load_n(&status.link, __ATOMIC_ACQUIRE),
             __atomic_load_n(&status.rx, __ATOMIC_RELAXED), __atomic_load_n(&status.tx, __ATOMIC_RELAXED),
             __atomic_load_n(&status.replies, __ATOMIC_RELAXED));
}
