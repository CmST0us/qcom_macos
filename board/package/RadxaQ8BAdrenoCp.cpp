// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "RadxaQ8BAdrenoCp.h"
#include "RadxaQ8BAdrenoRegs.h"
#include "NativeAdrenoGpuContext.h"
#include "AdrenoPM4.h"
#include <IOKit/IOLib.h>
#if defined(KERNEL)
#include <kern/clock.h>
#endif

namespace {
using namespace RadxaQ8BA690;

constexpr uint32_t GpuWords = 0x40000 / 4;
constexpr uint32_t GxOff = (1u << 6) | (1u << 7);
constexpr uint32_t SmmuStalled = 1u << 24;
constexpr uint32_t RbbmErrors = 0x03c00242; // UCHE trap/OOB, hang, ATB, CP HW/AHB
constexpr uint32_t CpErrors = 0xf7;
constexpr uint32_t InitTimeoutUs = 2000000;
constexpr uint32_t WriteTimeoutUs = 200000;
constexpr size_t SqeImageBytes = 43292;
static_assert(SqeImageBytes - 4 <= GpuSqeBytes);
static_assert(sizeof(ClockGating) / sizeof(ClockGating[0]) == 50);
static_assert(sizeof(Protection) / sizeof(Protection[0]) == 35);

#if defined(KERNEL)
uint64_t nowUs(void *) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000;
}

int pollDelay(void *) {
    IODelay(10);
    return 0;
}
#endif

// Normal non-cacheable GPU mappings and CPU write-combined aliases.
void synchronize() {
#if defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}

int barrier(void *) {
    synchronize();
    return 0;
}

int publish(void *, const volatile uint32_t *, size_t) {
    synchronize();
    return 0;
}

int acquire(void *, volatile uint32_t *, size_t) {
    synchronize();
    return 0;
}

int writeReg(void *cookie, uint32_t reg, uint32_t value) {
    if (reg >= GpuWords) return 1;
    static_cast<RadxaQ8BAdrenoCp *>(cookie)->gpu[reg] = value;
    return 0;
}

int readReg(void *cookie, uint32_t reg, uint32_t *value) {
    if (reg >= GpuWords || !value) return 1;
    *value = static_cast<RadxaQ8BAdrenoCp *>(cookie)->gpu[reg];
    return 0;
}

int fenceStatus(void *cookie, int clear, uint32_t *value) {
    auto &cp = *static_cast<RadxaQ8BAdrenoCp *>(cookie);
    if (clear) {
        cp.gmu[GMU_AHB_FENCE_STATUS_CLR] = 1;
        synchronize();
    } else {
        *value = cp.gmu[GMU_AHB_FENCE_STATUS];
        cp.ahb = *value;
    }
    return 0;
}

void write64(volatile uint32_t *gpu, uint32_t reg, uint64_t value) {
    gpu[reg] = static_cast<uint32_t>(value);
    gpu[reg + 1] = static_cast<uint32_t>(value >> 32);
}

void clockGating(volatile uint32_t *gpu, volatile uint32_t *gmu) {
    gmu[GPU_GMU_AO_GMU_CGC_MODE_CNTL] = 0x20200;
    gmu[GPU_GMU_AO_GMU_CGC_DELAY_CNTL] = 0x10111;
    gmu[GPU_GMU_AO_GMU_CGC_HYST_CNTL] = 0x5555;
    if (gpu[RBBM_CLOCK_CNTL] == 0x8aa8aa82) return;

    auto &sp = gmu[GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL];
    sp = sp & ~1u;
    synchronize();
    for (const auto &entry : ClockGating) gpu[entry.reg] = entry.value;
    synchronize();
    sp = sp | 1u;
    gpu[RBBM_CLOCK_CNTL] = 0x8aa8aa82;
}

// drm/msm hw_init(), A690 (6xx gen4). The board owns GPU_SET and GPU SMMU.
bool initializeGx(volatile uint32_t *gpu, volatile uint32_t *gmu) {
    gpu[GBIF_HALT] = 0;
    if (gpu[GBIF_HALT]) return false;
    gpu[RBBM_GBIF_HALT] = 0;
    if (gpu[RBBM_GBIF_HALT]) return false;
    constexpr uint32_t addressModes[] = {
        CP_ADDR_MODE_CNTL, VSC_ADDR_MODE_CNTL, GRAS_ADDR_MODE_CNTL,
        RB_ADDR_MODE_CNTL, PC_ADDR_MODE_CNTL, HLSQ_ADDR_MODE_CNTL,
        VFD_ADDR_MODE_CNTL, VPC_ADDR_MODE_CNTL, UCHE_ADDR_MODE_CNTL,
        SP_ADDR_MODE_CNTL, TPL1_ADDR_MODE_CNTL, RBBM_SECVID_TSB_ADDR_MODE_CNTL
    };
    for (uint32_t reg : addressModes) gpu[reg] = 1;
    clockGating(gpu, gmu);
    synchronize();
    if (gpu[RBBM_CLOCK_CNTL] != 0x8aa8aa82) return false;
    for (unsigned reg = GBIF_QSB_SIDE0; reg <= GBIF_QSB_SIDE3; ++reg)
        gpu[reg] = 0x00071620;
    gpu[RBBM_GBIF_CLIENT_QOS_CNTL] = 3;
    gpu[RBBM_PERFCTR_GPU_BUSY_MASKED] = 0xffffffff;
    constexpr uint64_t trap = 0x1fffffffff000ull;
    write64(gpu, UCHE_WRITE_RANGE_MAX, trap + 0xfc0);
    write64(gpu, UCHE_TRAP_BASE, trap);
    write64(gpu, UCHE_WRITE_THRU_BASE, trap);
    gpu[UCHE_FILTER_CNTL] = 0x804;
    gpu[UCHE_CACHE_WAYS] = 4;
    gpu[CP_ROQ_THRESHOLDS_2] = 0x02000140;
    gpu[CP_ROQ_THRESHOLDS_1] = 0x8040362c;
    gpu[CP_LPAC_PROG_FIFO_SIZE] = 0x20;
    gpu[CP_MEM_POOL_SIZE] = 128;
    gpu[PC_DBG_ECO_CNTL] = 0x00800200;
    gpu[CP_AHB_CNTL] = 1;
    gpu[RBBM_PERFCTR_CNTL] = 1;
    gpu[CP_PERFCTR_CP_SEL] = 0;

    // SC8280XP UBWC 4.0, highest bank bit 16, 32-byte access, 8 channels.
    constexpr uint32_t bank = 16 - 13;
    gpu[RB_NC_MODE_CNTL] = (1u << 11) | (1u << 4) | (bank << 1);
    gpu[TPL1_NC_MODE_CNTL] = bank << 1;
    gpu[SP_NC_MODE_CNTL] = (2u << 4) | (bank << 1);
    gpu[UCHE_MODE_CNTL] = bank << 21;
    gpu[RBBM_NC_MODE_CNTL] = 1;
    gpu[RBBM_INTERFACE_HANG_INT_CNTL] = (1u << 30) | 0x4fffff;
    gpu[UCHE_CLIENT_PF] = 0x81;
    constexpr uint32_t weights[] = {0, 0x3fe05ff4, 0x3fa0ebee, 0x3f5193ed, 0x3f0243f0};
    for (unsigned i = 0; i < 5; ++i) gpu[TPL1_BICUBIC_WEIGHTS_TABLE + i] = weights[i];

    gmu[GPU_GMU_AO_GPU_CX_BUSY_MASK] = 0xff000000;
    auto &counter0 = gmu[GMU_CX_GMU_POWER_COUNTER_SELECT_0];
    auto &counter1 = gmu[GMU_CX_GMU_POWER_COUNTER_SELECT_1];
    counter0 = (counter0 & ~0xffu) | 0x20;
    counter1 = (counter1 & ~0xffu) | 4;
    gmu[GMU_CX_GMU_POWER_COUNTER_ENABLE] = 1;

    gpu[CP_PROTECT_CNTL] = 0xb;
    for (const auto &entry : Protection) gpu[entry.reg] = entry.value;
    synchronize();
    if (gpu[CP_PROTECT_CNTL] != 0xb) return false;
    for (const auto &entry : Protection)
        if (gpu[entry.reg] != entry.value) return false;
    gpu[CP_CHICKEN_DBG] = 0x00028801;
    gpu[RBBM_GBIF_CLIENT_QOS_CNTL] = 0;
    gpu[UCHE_CMDQ_CONFIG] = 0x90;
    gpu[CP_APRIV_CNTL] = 0x6e;
    // Completion is polled at memptrs+4. The parent owns interrupt delivery.
    gpu[RBBM_INT_0_MASK] = 0;
    synchronize();
    return gpu[CP_APRIV_CNTL] == 0x6e && gpu[RB_NC_MODE_CNTL] == 0x816 &&
           gpu[RBBM_NC_MODE_CNTL] == 1;
}

uint32_t imageWord(const uint8_t *p) {
    uint32_t word;
    __builtin_memcpy(&word, p, sizeof(word));
    return word;
}

bool loadSqe(const uint8_t *image, size_t bytes, void *view) {
    // adreno_fw_create_bo skips the on-disk header word. Keep the IOVA aligned.
    auto *out = static_cast<volatile uint32_t *>(view);
    for (size_t i = 4; i < bytes; i += 4) out[i / 4 - 1] = imageWord(image + i);
    synchronize();
    for (size_t i = 4; i < bytes; i += 4)
        if (out[i / 4 - 1] != imageWord(image + i)) return false;
    return true;
}

void sample(RadxaQ8BAdrenoCp &cp) {
    synchronize();
    cp.rptr = cp.gpu[CP_RB_RPTR];
    cp.wptr = cp.gpu[CP_RB_WPTR];
    cp.status = cp.gpu[RBBM_STATUS];
    cp.status3 = cp.gpu[RBBM_STATUS3];
    cp.irq = cp.gpu[RBBM_INT_0_STATUS];
    cp.fault = cp.gpu[CP_HW_FAULT];
    cp.cpIrq = cp.gpu[CP_INTERRUPT_STATUS];
    cp.protect = cp.gpu[CP_PROTECT_STATUS];
    cp.scratch = *static_cast<volatile uint32_t *>(cp.cpu[4]);
}

bool checked(RadxaQ8BAdrenoCp &cp, IOReturn result) {
    cp.error = result;
    if (cp.gmu[GMU_SPTPRAC_PWR_CLK_STATUS] & GxOff) {
        cp.error = kIOReturnNotReady;
    } else {
        sample(cp);
        if (result == kIOReturnSuccess &&
            (cp.fault || (cp.irq & RbbmErrors) || (cp.cpIrq & CpErrors) || (cp.status3 & SmmuStalled)))
            cp.error = kIOReturnIOError;
    }
    if (cp.error != kIOReturnSuccess) cp.ring.abortA6xxStart();
    return cp.error == kIOReturnSuccess;
}

void progress(RadxaQ8BAdrenoCp &cp, unsigned code) {
    cp.stage = code;
    if (cp.point) cp.point(code);
}

bool writeProbe(RadxaQ8BAdrenoCp &cp, bool indirect, uint32_t expected) {
    auto *scratch = static_cast<volatile uint32_t *>(cp.cpu[4]);
    scratch[0] = ~expected;
    scratch[1] = 0x739ca52b;
    // CP_MEM_WRITE(addr64, data), CP_WAIT_MEM_WRITES.
    uint32_t words[] = {0, uint32_t(GpuScratchIova), uint32_t(GpuScratchIova >> 32), expected, 0};
    if (AdrenoPM4Type7(0x3d, 3, words) || AdrenoPM4Type7(0x12, 0, words + 4))
        return checked(cp, kIOReturnInternalError);

    cp.fence = cp.seen = 0;
    IOReturn result;
    if (indirect) {
        // A690's eight-word ME_INIT leaves the pwrup page unused. Exercise
        // the same IB fetch and framed submit path as NativeAdrenoSubmit.
        auto *ib = static_cast<volatile uint32_t *>(cp.cpu[3]);
        for (unsigned i = 0; i < 5; ++i) ib[i] = words[i];
        uint32_t call[] = {0, uint32_t(GpuPwrupIova), uint32_t(GpuPwrupIova >> 32), 5};
        if (AdrenoPM4Type7(0x3f, 3, call)) return checked(cp, kIOReturnInternalError);
        synchronize();
        result = cp.ring.submitFramed(call, 4, &cp.fence);
    } else {
        synchronize();
        result = cp.ring.submit(words, 5, &cp.fence);
    }
    if (!checked(cp, result)) return false;
    progress(cp, indirect ? 81 : 76);
    const auto wait = cp.ring.wait(cp.fence, &cp.clock, WriteTimeoutUs, &cp.seen);
    if (wait != NativeAdrenoRingFenceComplete)
        return checked(cp, wait == NativeAdrenoRingFenceTimeout ? kIOReturnTimeout : kIOReturnIOError);
    progress(cp, indirect ? 82 : 77);
    if (!checked(cp, cp.ring.idle(&cp.clock, WriteTimeoutUs))) return false;
    if (!cp.fence || cp.seen != cp.fence || cp.scratch != expected || scratch[1] != 0x739ca52b ||
        cp.rptr != cp.wptr || cp.wptr != cp.ring.writePointer())
        return checked(cp, kIOReturnIOError);
    return true;
}
} // namespace

bool RadxaQ8BAdrenoCp::start() {
    using namespace RadxaQ8BA690;
    if (stage) return false;
    progress(*this, 60);
#if defined(KERNEL)
    if (!clock.now_us) clock = {nullptr, nowUs, pollDelay};
#endif
    error = kIOReturnBadArgument;
    if (!gpu || !gmu || !loadZap || !clock.now_us || !sqe || sqeBytes != SqeImageBytes ||
        imageWord(sqe) != 0 || imageWord(sqe + 4) != 0x016dc112) return false;
    for (void *view : cpu)
        if (!view || (reinterpret_cast<uintptr_t>(view) & 3)) return false;

    progress(*this, 61);
    if (gmu[GMU_SPTPRAC_PWR_CLK_STATUS] & GxOff) {
        error = kIOReturnNotReady;
        return false;
    }
    // Only claim an unused ring. Preserve any pre-existing trusted allocation.
    ahb = gmu[GMU_AHB_FENCE_STATUS];
    if (ahb || gpu[CP_RB_RPTR] || gpu[CP_RB_WPTR] || gpu[RBBM_SECVID_TSB_CNTL] ||
        gpu[RBBM_SECVID_TSB_TRUSTED_SIZE])
        return checked(*this, kIOReturnBusy);
    progress(*this, 62);
    if (!loadSqe(sqe, sqeBytes, cpu[0])) return checked(*this, kIOReturnIOError);
    progress(*this, 63);
    if (!initializeGx(gpu, gmu)) return checked(*this, kIOReturnIOError);
    if (!checked(*this, kIOReturnSuccess)) return false;
    progress(*this, 64);
    write64(gpu, CP_SQE_INSTR_BASE, GpuSqeIova);
    synchronize();
    if (gpu[CP_SQE_INSTR_BASE] != uint32_t(GpuSqeIova) ||
        gpu[CP_SQE_INSTR_BASE + 1] != uint32_t(GpuSqeIova >> 32))
        return checked(*this, kIOReturnIOError);
    const NativeAdrenoRingIo io{this, writeReg, readReg, barrier, this, fenceStatus};
    const NativeAdrenoRingCache cache{this, publish, acquire};
    ring.useA6xxFence();
    if (!checked(*this, ring.attach(&io, &cache, cpu[1], GpuRingBytes, GpuRingIova,
                                   cpu[2], GpuPageBytes, GpuMemptrsIova))) return false;
    progress(*this, 65);
    synchronize();
    ahb = gmu[GMU_AHB_FENCE_STATUS];
    if (ahb || gpu[CP_RB_BASE] != uint32_t(GpuRingIova) ||
        gpu[CP_RB_BASE + 1] != uint32_t(GpuRingIova >> 32) ||
        gpu[CP_RB_CNTL] != ring.controlValue() ||
        gpu[CP_RB_RPTR_ADDR] != uint32_t(GpuMemptrsIova) ||
        gpu[CP_RB_RPTR_ADDR + 1] != uint32_t(GpuMemptrsIova >> 32))
        return checked(*this, kIOReturnIOError);
    gpu[CP_SQE_CNTL] = 1;
    synchronize();

    // Linux a6xx_cp_init and hw_init drain both packets before any fenced IB.
    progress(*this, 66);
    uint32_t init[] = {0, 0x2f, 3, 0x20000000, 0, 0, 0, 0, 0};
    if (AdrenoPM4Type7(0x48, 8, init)) return checked(*this, kIOReturnInternalError);
    if (!checked(*this, ring.submitUnfenced(init, 9))) return false;
    progress(*this, 67);
    if (!checked(*this, ring.idle(&clock, InitTimeoutUs))) return false;

    progress(*this, 68);
    if (!loadZap()) return checked(*this, kIOReturnNotPermitted);
    if (!checked(*this, kIOReturnSuccess)) return false;
    progress(*this, 69);
    uint32_t secure[] = {0, 0};
    if (AdrenoPM4Type7(0x66, 1, secure)) return checked(*this, kIOReturnInternalError);
    if (!checked(*this, ring.submitUnfenced(secure, 2))) return false;
    progress(*this, 70);
    if (!checked(*this, ring.idle(&clock, InitTimeoutUs))) return false;

    progress(*this, 75);
    if (!writeProbe(*this, false, 0x0690c001)) return false;
    progress(*this, 80);
    if (!writeProbe(*this, true, 0x0690c002)) return false;
    progress(*this, 89);
    return true;
}
