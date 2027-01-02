// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP A690, one cold start per boot. Once the translation unit
// references a page, its backing survives even an interrupted startup.
#include "RadxaQ8BAdreno.h"
#include "RadxaQ8BAdrenoPower.h"
#include "RadxaQ8BAdrenoSmmu.h"
#include "RadxaQ8BAdrenoZap.h"
#include "RadxaQ8BAdrenoCp.h"
#include "RadxaQ8BGmu.h"
#include "NativeAdrenoGpuContext.h"
#include <kern/thread.h>
#include <pexpert/pexpert.h>

extern "C" {
extern const uint8_t radxa_q8b_a690_gmu[], radxa_q8b_a690_sqe[], radxa_q8b_a690_zap[];
extern const uint64_t radxa_q8b_a690_gmu_size, radxa_q8b_a690_sqe_size, radxa_q8b_a690_zap_size;
extern volatile uint32_t native_adreno_kernel_alloc_fail[6];
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
IOReturn armcpu_spi_mask(uint32_t, bool);
bool qcom_macos_metal_init();
const char *radxa_q8b_gpu_shutdown_failure();
void radxa_q8b_dpu_quiesce();
}

namespace {
using Words = volatile uint32_t *;
unsigned mode, stage, finished, faultIrq, online, stopping, stopped;
unsigned probe, exited, waitStatus;
int failure;
RadxaQ8BAdrenoPower clocks;
RadxaQ8BAdrenoSmmu lease;
RadxaQ8BGmu gmu;
RadxaQ8BAdrenoCp cp;
RadxaQ8BAdrenoZap zap;
NativeAdrenoGmuContextReport micro, graphics;
unsigned reset, hfiState, busy, gfsr, cb0, cb1, bits;
// The second global line (INTID 705) is not writable from Q8B EL1.
// Use the non-secure global line and both owned CBs, and also poll GFSR.
uint32_t interrupts[] = {704, 712, 713, 336, 337};
unsigned attached, lastIrq, lastConfig;
IOReturn lastAttach;

void barrier() { asm volatile("dsb sy" ::: "memory"); }

void point(unsigned value) {
    __atomic_store_n(&stage, value, __ATOMIC_RELEASE);
    if ((value == 55 || value == 59) && __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) return;
    radxa_q8b_gpu_point(value);
}

struct Window {
    IOMemoryMap *map;
    Words words;
    bool open(uint64_t pa, unsigned bytes) {
        IODeviceMemory *range = IODeviceMemory::withRange(pa, bytes);
        if (!range) return false;
        map = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        if (!map || map->getLength() != bytes) return false;
        words = reinterpret_cast<Words>(map->getVirtualAddress());
        return words != nullptr;
    }

    uint32_t read(unsigned off) const {
        const uint32_t value = words[off / 4];
        barrier();
        return value;
    }
    uint64_t read64(unsigned off) const {
        const uint64_t value = *reinterpret_cast<volatile uint64_t *>(words + off / 4);
        barrier();
        return value;
    }
    void write(unsigned off, uint32_t value) {
        words[off / 4] = value;
        barrier();
    }
    bool set(unsigned off, uint32_t value) {
        write(off, value);
        return read(off) == value;
    }
};
Window pll, bus, gpu, controller, rsc, pdc, iommu;

struct ClockIO {
    void point(unsigned value) { ::point(value); }
    void delay() { IODelay(10); }
    uint32_t read(unsigned which, unsigned offset) {
        if (which) return controller.read(0x26000 + offset);
        return offset == 0x52000 ? pll.read(0) : bus.read(offset - 0x71000);
    }
    void write(unsigned which, unsigned offset, uint32_t value) {
        if (which) controller.write(0x26000 + offset, value);
        else if (offset == 0x52000) pll.write(0, value);
        else bus.write(offset - 0x71000, value);
    }
    bool quiet() {
        reset = controller.read(0x5000 * 4);
        hfiState = controller.read(0x5180 * 4);
        busy = rsc.read(0x101 * 4);
        return reset == 1 && !(hfiState & 1) && !busy && !(read(1, 0x100c) >> 31);
    }
};

// Only fatal lines are routed. Completion lives in the DMA fence, and
// polling owns the HFI messages. Never touch a fenced GX register in an ISR.
void fault(void *arg) {
    const unsigned irq = *static_cast<const uint32_t *>(arg);
    unsigned expected = 0;
    __atomic_compare_exchange_n(&faultIrq, &expected, irq, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    armcpu_spi_mask(irq, true);
}

bool routes(unsigned count) {
    while (attached < count) {
        auto *irq = &interrupts[attached];
        lastIrq = *irq;
        lastConfig = 0;
        lastAttach = armcpu_spi_attach(*irq, false, fault, irq, &lastConfig, nullptr);
        if (lastAttach) return false;
        ++attached;
        // IGROUPR is RAZ/WI to non-secure EL1 on this GIC. Check the
        // observable ISENABLER and level-triggered ICFGR fields (gaokun3).
        if ((lastConfig & 6u) != 2 || __atomic_load_n(&faultIrq, __ATOMIC_ACQUIRE)) return false;
    }
    return true;
}

bool checkFaults() {
    gfsr = iommu.read(0x48);
    cb0 = iommu.read(0x10058);
    cb1 = iommu.read(0x11058);
    return !gfsr && !((cb0 | cb1) & 0xc00001feu) && !__atomic_load_n(&faultIrq, __ATOMIC_ACQUIRE);
}

bool connectBuffers() {
    NativeAdrenoGmuPayload payloads[5];
    NativeAdrenoGpuBuffer buffers[GpuBufferCount];
    auto *gc = NativeAdrenoGmuContextObject();
    auto *ac = NativeAdrenoGpuContextObject();
    if (!gc || !ac || NativeAdrenoGmuContextPayloads(payloads) ||
        NativeAdrenoGpuContextBuffers(buffers)) return false;
    auto &a = gc->allocator();
    const NativeAdrenoMemory *memory[] = {&a.icache(), &a.dummy(), &a.debug(), &a.log(), &a.hfi()};
    for (unsigned i = 0; i < 5; ++i) {
        const auto &buf = ac->buffer(i);
        if (!memory[i]->writeCombined() || !buf.writeCombined() ||
            !memory[i]->mapping() || !buf.mapping() || payloads[i].iova > UINT32_MAX ||
            payloads[i].bytes != memory[i]->bytes() || buffers[i].bytes != buf.bytes()) return false;
        gmu.cpu[i] = static_cast<Words>(memory[i]->mapping());
        gmu.iova[i] = uint32_t(payloads[i].iova);
        cp.cpu[i] = buf.mapping();
    }
    return true;
}

bool authenticate() {
    return checkFaults() && zap.load(radxa_q8b_a690_zap, radxa_q8b_a690_zap_size) && checkFaults();
}

int start() {
    point(1);
    if (!pll.open(0x152000, 0x1000) || !bus.open(0x171000, 0x1000) ||
        !gpu.open(0x03d00000, 0x40000) || !controller.open(0x03d6a000, 0x34000) ||
        !rsc.open(0x03de0000, 0x10000) || !pdc.open(0x0b290000, 0x10000) ||
        !iommu.open(0x03da0000, 0x20000)) return -1;
    ClockIO io;
    if (!clocks.start(io)) return -2;
    point(7);
    if (!routes(3)) return -3;
    point(8);
    if (!lease.claim(iommu)) return -4;
    point(9);
    if (!io.quiet() || !checkFaults()) return -5;
    auto *base = reinterpret_cast<volatile uint8_t *>(iommu.words);
    if (NativeAdrenoGmuContextBringup(base, 0x20000, 1, lease.asid[1], lease.slot[2], 5,
                                      [](uint32_t n) { point(10 + n); }, &micro) ||
        !checkFaults()) return -6;
    if (NativeAdrenoGpuContextBringup(base, 0x20000, 0, lease.asid[0], lease.slot[0], 0,
                                      lease.slot[1], 1, [](uint32_t n) { point(20 + n); }, &graphics) ||
        !checkFaults()) return -7;
    point(28);
    bits = NativeAdrenoGpuContextInputBits();
    if (!bits || !connectBuffers() || !io.quiet()) return -8;
    point(29);
    if (mode == 1) return 0;
    if (!routes(5)) return -9;
    gmu.gmu = controller.words;
    gmu.rscc = rsc.words;
    gmu.pdc = pdc.words;
    gmu.gpu = gpu.words;
    gmu.firmware = radxa_q8b_a690_gmu;
    gmu.firmwareBytes = radxa_q8b_a690_gmu_size;
    gmu.point = point;
    if (radxa_q8b_gmu_start(&gmu) || !checkFaults()) return -10;
    cp.gpu = gpu.words;
    cp.gmu = controller.words;
    cp.sqe = radxa_q8b_a690_sqe;
    cp.sqeBytes = radxa_q8b_a690_sqe_size;
    cp.point = point;
    cp.loadZap = authenticate;
    if (!cp.start() || !checkFaults()) return -11;
    if (mode == 2) return 0;
    point(90);
    __atomic_store_n(&online, 1u, __ATOMIC_RELEASE);
    if (!radxa_q8b_gpu_publish(cp, mode, bits)) {
        __atomic_store_n(&online, 0u, __ATOMIC_RELEASE);
        return -12;
    }
    point(91);
    if (mode == 4 && !qcom_macos_metal_init()) {
        __atomic_store_n(&online, 0u, __ATOMIC_RELEASE);
        return -14;
    }
    point(92);
    return 0;
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "q8b-adreno");
    failure = start();
    if (failure && lease.phase == 5) checkFaults();
    __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
    IOLog("[Q8B] A690 setup mode=%u rc=%d\n", mode, failure);
    thread_terminate(current_thread());
}

void report(char *row, unsigned cap) {
    const auto &ctx = micro.step == 7 ? graphics : micro;
    const auto &p = clocks;
    const auto &s = lease;
    if (failure && graphics.step < 7) {
        const auto *alloc = native_adreno_kernel_alloc_fail;
        snprintf(row, cap,
            "clk=%u/%x/%x/%x/%x/%x/%x/%x quiet=%x/%x/%x smmu=%u/%x/%x/%x/%x/%x"
            " slot=%u/%x/%x/%x ctx=%u/%x/%u/%u/%u/%u/%x/%x/%x banks=%u/%u/%u/%x/%x"
            " alloc=%u/%u/%x/%x/%u/%u",
            p.state, p.initialCx, p.initialGx, p.cx, p.rootGmu, p.rootHub, p.branch, p.value,
            reset, hfiState, busy, s.phase, s.id, s.id1, s.id2, s.control, s.fault,
            s.index, s.match, s.route, s.kept, ctx.step, ctx.status, ctx.program_phase,
            ctx.program_status, ctx.route_phase, ctx.route_status, ctx.mismatch, ctx.smr, ctx.s2cr,
            micro.step, graphics.step, ctx.spans, ctx.cbar, ctx.sctlr,
            alloc[0], alloc[1], alloc[2], alloc[3], alloc[4], alloc[5]);
    } else if (failure) {
        snprintf(row, cap,
            "ctx=%u/%x/%u/%u/%u/%u/%x/%x/%x gmu=%u/%u/%u/%x/%x/%u/%x/%x/%x/%x"
            " boot=%x/%x hfi=%u/%u/%u/%u/%u rsc=%x/%x/%x zap=%u/%d/%d"
            " cp=%u/%x/%u/%u/%x/%x/%x/%x/%x/%x/%x/%x/%x",
            ctx.step, ctx.status, ctx.program_phase, ctx.program_status, ctx.route_phase, ctx.route_status,
            ctx.mismatch, ctx.smr, ctx.s2cr, gmu.stage, gmu.errorStage, gmu.error, gmu.ready, gmu.hfi,
            gmu.gx, gmu.gxStatus, gmu.aoStatus, gmu.irqInfo, gmu.oobAck, gmu.bootReset, gmu.bootHfi,
            gmu.ack, gmu.command,
            gmu.firmwareError, gmu.transportError, gmu.stopError, gmu.rscSleep, gmu.rscAck, gmu.rscBusy,
            zap.stage, zap.monitor, zap.service, cp.stage, cp.error, cp.rptr, cp.wptr,
            cp.fence, cp.seen, cp.scratch, cp.status, cp.fault, cp.irq, cp.cpIrq, cp.status3, cp.ahb);
    } else {
        RadxaQ8BGpuClients clients{};
        if (mode >= 3) radxa_q8b_gpu_clients(clients);
        const unsigned ended = __atomic_load_n(&exited, __ATOMIC_ACQUIRE);
        snprintf(row, cap,
            "id=%x/%x/%x va=%u routes=%u/%u boot=%x/%x ack=%u gx=%u zap=%u cp=%u"
            " fence=%u/%u scratch=%x rb=%u/%u fault=%x open=%u/%u jobs=%u/%u"
            " err=%u/%u/%x test=%u/%u/%u probe=%u/%u/%u ws=%u/%u apps=%u",
            s.id, s.id1, s.id2, bits, micro.routes_verified, graphics.routes_verified,
            gmu.bootReset, gmu.bootHfi, gmu.ack, gmu.gx,
            zap.stage, cp.stage, cp.fence, cp.seen, cp.scratch, cp.rptr, cp.wptr, cp.fault,
            clients.opens, clients.closes, clients.submit, clients.done, clients.failed, clients.method,
            clients.result, __atomic_load_n(&probe, __ATOMIC_ACQUIRE), ended,
            __atomic_load_n(&waitStatus, __ATOMIC_RELAXED), clients.probePid, clients.probeSubmit,
            clients.probeDone, clients.compositor, clients.compositeDone, clients.appDone);
    }
}
}

bool radxa_q8b_gpu_healthy() {
    return __atomic_load_n(&online, __ATOMIC_ACQUIRE) && !__atomic_load_n(&faultIrq, __ATOMIC_ACQUIRE) &&
           !__atomic_load_n(&stopping, __ATOMIC_ACQUIRE);
}

bool radxa_q8b_gpu_native() { return radxa_q8b_gpu_healthy() && mode == 4; }

extern "C" void radxa_q8b_gpu_test_process(int pid, int activated, unsigned status) {
    if (!radxa_q8b_gpu_healthy()) return;
    if (activated) {
        unsigned expected = 0;
        if (!__atomic_compare_exchange_n(&probe, &expected, unsigned(pid), false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    } else {
        if (__atomic_load_n(&probe, __ATOMIC_ACQUIRE) != unsigned(pid)) return;
        __atomic_store_n(&waitStatus, status, __ATOMIC_RELAXED);
        __atomic_store_n(&exited, 1u, __ATOMIC_RELEASE);
    }
    radxa_q8b_gpu_client_probe(pid, activated != 0);
}

extern "C" unsigned radxa_q8b_gpu_status(char *row, unsigned cap) {
    if (!row || cap < 2) return 0;
    if (const char *failed = radxa_q8b_gpu_shutdown_failure())
        return unsigned(snprintf(row, cap, "%s", failed));
    const unsigned last = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (!last) return 0;
    if (!__atomic_load_n(&finished, __ATOMIC_ACQUIRE))
        return unsigned(snprintf(row, cap, "[q8b-gpu] mode=%u stage=%u", mode, last));
    if (__atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        const unsigned terminal = __atomic_load_n(&stopped, __ATOMIC_ACQUIRE);
        if (!terminal)
            return unsigned(snprintf(row, cap, "[q8b-gpu] mode=%u stage=%u stopping=1", mode, last));
        RadxaQ8BGpuClients clients{};
        if (mode >= 3) radxa_q8b_gpu_clients(clients);
        return unsigned(snprintf(row, cap,
            "[q8b-gpu] mode=%u stage=%u stop=%u/%u/%u/%u ack=%u irq=%x reply=%x/%x"
            " power=%x/%x/%x rsc=%x/%x/%x reset=%u gxstop=%x retain=%u drained=%u/%u errors=%u last=%u/%x",
            mode, terminal, gmu.stopError, gmu.errorStage, gmu.slumberError, gmu.coreError,
            gmu.slumberAck, gmu.slumberIrq, gmu.slumberReply, gmu.slumberEcho, gmu.stopPower,
            gmu.stopBusy, gmu.stopBusy2, gmu.rscStopReq, gmu.rscStopBusy, gmu.rscStop,
            gmu.resetVerified, gmu.gxStop, gmu.retain, clients.submit, clients.done, clients.failed,
            clients.method, clients.result));
    }
    const int n = snprintf(row, cap, "[q8b-gpu] mode=%u stage=%u rc=%d irq=%u fsr=%x/%x/%x spi=%u/%u/%x/%x ",
                           mode, last, failure, __atomic_load_n(&faultIrq, __ATOMIC_ACQUIRE), gfsr, cb0, cb1,
                           attached, lastIrq, lastConfig, lastAttach);
    if (n < 0 || unsigned(n) >= cap) return 0;
    report(row + n, cap - unsigned(n));
    return unsigned(strlen(row));
}

extern "C" void radxa_q8b_gpu_init() {
    auto arg = [](const char *name, unsigned want) {
        unsigned value = 0;
        return PE_parse_boot_argn(name, &value, sizeof value) && value == want;
    };
    unsigned selected = 0, seconds = 0, unused = 0;
    if (!PE_parse_boot_argn("q8b-gpu", &selected, sizeof selected) || selected < 1 || selected > 4 ||
        !arg("q8b-metal", selected == 4 ? 2 : 1) || !arg("gpu-addon", 1) ||
        PE_parse_boot_argn("q8s", &unused, sizeof unused) ||
        PE_parse_boot_argn("data-reset", &unused, sizeof unused)) return;
    if (PE_parse_boot_argn("q8b-ram", &unused, sizeof unused)) {
        if (unused != 1 || !arg("q8b-uart", 1) || !arg("data-persist", 0) ||
            !PE_parse_boot_argn("autoreset", &seconds, sizeof seconds) ||
            seconds < 100 || seconds > 1440) return;
    } else if (selected != 4 || !arg("data-persist", 2) || !arg("q8b-apfs", 1) ||
               PE_parse_boot_argn("autoreset", &seconds, sizeof seconds) ||
               PE_parse_boot_argn("q8b-uart", &unused, sizeof unused) ||
               PE_parse_boot_argn("q8b-login-trace", &unused, sizeof unused)) {
        return;
    }
    unsigned empty = 0;
    if (!__atomic_compare_exchange_n(&mode, &empty, selected, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
    thread_t thread = nullptr;
    if (kernel_thread_start(worker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        failure = -13;
        __atomic_store_n(&stage, 1u, __ATOMIC_RELEASE);
        __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
    }
}

extern "C" unsigned radxa_q8b_gpu_clients_stopped() {
    if (!__atomic_load_n(&finished, __ATOMIC_ACQUIRE) ||
        __atomic_exchange_n(&stopping, 1u, __ATOMIC_ACQ_REL)) return 0;
    for (unsigned i = 0; i < attached; ++i) armcpu_spi_mask(interrupts[i], true);
    // Mode 2 has already drained its final fence. In hardware Metal modes
    // only the owning service can establish quiescence during shutdown.
    if (mode < 2 || failure || __atomic_load_n(&faultIrq, __ATOMIC_ACQUIRE)) return 0;
    const int rc = radxa_q8b_gmu_stop(&gmu);
    IOLog("[Q8B] A690 slumber rc=%d\n", rc);
    const unsigned last = __atomic_load_n(&stage, __ATOMIC_ACQUIRE);
    if (last != 59 && (last != 55 || rc)) return 0;
    __atomic_store_n(&stopped, last, __ATOMIC_RELEASE);
    radxa_q8b_gpu_point(last);
    return last;
}

extern "C" void radxa_q8b_gpu_shutdown() {
    if (mode < 3 || !__atomic_load_n(&online, __ATOMIC_ACQUIRE)) {
        radxa_q8b_gpu_clients_stopped();
        return;
    }
    // Timed reboot has retired USB. Let the console finish its current
    // packet before systemWillShutdown needs the final GPU/DPU receipts.
    radxa_q8b_gpu_request_uart();
    // reboot_kernel can tear down WindowServer before systemWillShutdown.
    // Drain the async queue while its validated head still belongs to IOMFB.
    if (mode == 4) radxa_q8b_dpu_quiesce();
}
