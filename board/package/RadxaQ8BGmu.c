// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP A690 cold boot. Register semantics follow Linux v7.3 a6xx_gmu.c,
// a6xx_catalog.c and a6xx_gmu.xml. GMU register numbers are GPU dwords.
#include "RadxaQ8BGmu.h"
#include "RadxaQ8BGmuVotes.h"
#include "../../third_party/UniXNU/kits/AdrenoFirmware/AdrenoFirmware.h"

#if !defined(__aarch64__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error Q8B GMU requires little-endian AArch64
#endif

#define GMU(word) ((word) - 0x1a800u)
enum {
    Itcm = GMU(0x1b400), Dtcm = GMU(0x1c400),
    IcacheConfig = GMU(0x1f400), DcacheConfig = GMU(0x1f401), SysBusConfig = GMU(0x1f40f),
    SysReset = GMU(0x1f800), BootConfig = GMU(0x1f801), InitResult = GMU(0x1f81c),
    Cm3Config = GMU(0x1f82d), CounterEnable = GMU(0x1f840),
    InterFrame = GMU(0x1f8c0), PowerClock = GMU(0x1f8d0), RpmhControl = GMU(0x1f8e8),
    PowerState = GMU(0x1f8ec), Fal = GMU(0x1f8f0), FalNext = GMU(0x1f8f1),
    LogAddress = GMU(0x1f900), LogPointer = GMU(0x1f901),
    HfiStatus = GMU(0x1f980), ChipId = GMU(0x1f982), QueueInfo = GMU(0x1f984),
    QueueAddress = GMU(0x1f985), HfiInit = GMU(0x1f986),
    InterruptClear = GMU(0x1f991), InterruptInfo = GMU(0x1f992),
    InterruptMask = GMU(0x1f993), HostInterrupt = GMU(0x1f994), Retention = GMU(0x1f9cc),
    AoClear = GMU(0x23b04), AoStatus = GMU(0x23b05), AoMask = GMU(0x23b06),
    RsccRequest = GMU(0x23b07), RsccAck = GMU(0x23b08), CxBusy = GMU(0x23b0c),
    CxBusy2 = GMU(0x23b0d),
    FenceControl = GMU(0x23b10), FenceRange = GMU(0x23b11),
    // GPUCC starts 0x26000 bytes into the GMU window.
    GxPower = (0x26000 + 0x100c) / 4, CxPower = (0x26000 + 0x1540) / 4,
    GbifSide0 = 0x3c03, GbifHalt = 0x3c45, GbifAck = 0x3c46,
    RsccStatus = 0x004, RsccStart = 0x008, RsccMatchLow = 0x009, RsccMatchHigh = 0x00a,
    RsccSlave = 0x00b, RsccHiddenAddress = 0x00d, RsccHiddenData = 0x00e,
    RsccOverride = 0x100, RsccBusy = 0x101, RsccSequence = 0x180,
    PdcEnable = 0x1140, PdcStart = 0x1148
};
enum { Cold, Configuring, Awake, Booted, Requested, Running, Stopped, Quarantined };
enum { Cache = 0, Log = 3, Hfi = 4 };
enum { AoFaults = 0x29, Cm3Fault = 1u << 23, GxOff = 0xc0, GpuSet = 1u << 30 };
enum { Dcvs = 30, PrepareSlumber = 33, MessageQueue = 1, AckId = 126 };
enum { ResponseHeader = 6 + 12, CxGxCpuBusyIgnAhb = 1u << 30 };
#define GPU_ACK (1u << 31)
#define POWER_ON (1u << 31)

static const size_t payloadBytes[] = {0xffc000, 0x4000, 0x7000, 0x4000, 0x4000};

static void point(RadxaQ8BGmu *d, unsigned stage)
{
    d->stage = stage;
    if (d->point) d->point(stage);
}

static void barrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static void write_reg(volatile uint32_t *reg, uint32_t value)
{
    *reg = value;
    barrier();
}

static uint64_t ticks(void)
{
    uint64_t value;
    __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(value) :: "memory");
    return value;
}

static int cx_on(RadxaQ8BGmu *d)
{
    d->cxPower = d->gmu[CxPower];
    return d->cxPower != UINT32_MAX && (d->cxPower & POWER_ON);
}

static int gx_on(RadxaQ8BGmu *d)
{
    d->gxPower = d->gmu[GxPower];
    d->gxStatus = d->gmu[PowerClock];
    return d->gxPower != UINT32_MAX && (d->gxPower & POWER_ON) && !(d->gxStatus & GxOff);
}

static int health(RadxaQ8BGmu *d)
{
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    d->aoStatus = d->gmu[AoStatus];
    d->irqInfo = d->gmu[InterruptInfo];
    if ((d->aoStatus & AoFaults) || (d->irqInfo & Cm3Fault)) return RadxaQ8BGmuFault;
    // Firmware can enter the NMI/reset handler with the ready bit still set.
    if (d->state >= Booted && d->state <= Running && (d->gmu[InitResult] & 0xe00))
        return RadxaQ8BGmuFault;
    return RadxaQ8BGmuOK;
}

// Both bounds apply even if the architectural counter stops advancing.
static int poll_reg(RadxaQ8BGmu *d, volatile uint32_t *reg, uint32_t mask,
                    uint32_t expected, unsigned us, uint32_t *sample)
{
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    if (hz < 1000000 || hz > UINT32_MAX) return RadxaQ8BGmuClock;
    const uint64_t start = ticks();
    const uint64_t timeout = hz * us / 1000000;
    const uint64_t interval = hz / 10000; // 100 us
    volatile uint32_t *slumberQueue = NULL;
    if (reg == d->gmu + InterruptInfo && mask == MessageQueue && d->command == PrepareSlumber)
        slumberQueue = d->transport.shared + ResponseHeader;
    for (unsigned i = 0; i <= us / 100; ++i) {
        const uint64_t now = ticks();
        if (now - start > timeout) break;
        // During an RSCC transition only GPUCC and the handshake words are
        // needed. Do not sample CM3 registers before wake or after reset.
        if (d->state == Configuring ? !cx_on(d) : health(d)) return RadxaQ8BGmuFault;
        if (reg == d->gpu + GbifAck && !gx_on(d)) return RadxaQ8BGmuFault;
        uint32_t value = *reg;
        if (sample) *sample = value;
        if (value == UINT32_MAX) return RadxaQ8BGmuReadback;
        if ((value & mask) == expected) {
            barrier();
            // A pending MSGQ interrupt can precede the slumber response.
            // Keep the same deadline and command until a packet is visible.
            if (!slumberQueue || slumberQueue[10] != slumberQueue[11]) return RadxaQ8BGmuOK;
        }
        unsigned spins = 100000;
        while (ticks() - now < interval) {
            if (!--spins) return RadxaQ8BGmuClock;
            __asm__ volatile("yield");
        }
    }
    return RadxaQ8BGmuTimeout;
}

static int valid_layout(const RadxaQ8BGmu *d)
{
    static const uint32_t fixed[] = {0x4000, 0x60000000, 0x60400000};
    if (d->firmwareBytes != 55252) return 0;
    struct Span { uintptr_t base; size_t bytes; };
    struct Span spans[11] = {
        {(uintptr_t)d, sizeof(*d)}, {(uintptr_t)d->firmware, d->firmwareBytes},
        {(uintptr_t)d->gmu, 0x34000}, {(uintptr_t)d->rscc, 0x10000},
        {(uintptr_t)d->pdc, 0x10000}, {(uintptr_t)d->gpu, 0x40000}
    };
    if (((uintptr_t)d->gmu | (uintptr_t)d->rscc | (uintptr_t)d->pdc | (uintptr_t)d->gpu) & 3)
        return 0;
    for (unsigned i = 0; i < 5; ++i) {
        size_t bytes = payloadBytes[i];
        uint32_t va = d->iova[i];
        if (((uintptr_t)d->cpu[i] & 4095) || (va & 4095) ||
            va > 0x80000000u - bytes || (i < Log ? va != fixed[i] : va < 0x60004000))
            return 0;
        spans[6 + i] = (struct Span){(uintptr_t)d->cpu[i], bytes};
        for (unsigned j = 0; j < i; ++j)
            if (va < d->iova[j] + payloadBytes[j] && d->iova[j] < va + bytes) return 0;
    }
    for (unsigned i = 0; i < sizeof(spans) / sizeof(spans[0]); ++i) {
        struct Span a = spans[i];
        if (!a.base || a.base > UINTPTR_MAX - a.bytes) return 0;
        for (unsigned j = 0; j < i; ++j) {
            struct Span b = spans[j];
            if (a.base < b.base + b.bytes && b.base < a.base + a.bytes) return 0;
        }
    }
    return 1;
}

static uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static int doorbell(void *cookie)
{
    RadxaQ8BGmu *d = cookie;
    write_reg(&d->gmu[HostInterrupt], 1);
    return 0;
}

static int rsc_sleep(RadxaQ8BGmu *d, unsigned stage, uint32_t *status)
{
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    if (d->gmu[RsccRequest] || d->rscc[RsccBusy]) return RadxaQ8BGmuBusy;
    write_reg(&d->gmu[RsccRequest], 1);
    point(d, stage);
    int error = poll_reg(d, &d->rscc[RsccStatus], 1u << 16, 1u << 16, 10000, status);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    write_reg(&d->gmu[RsccRequest], 0);
    return error;
}

static int rsc_init(RadxaQ8BGmu *d)
{
    // The GPU RSCC is independent of the owner's APPS RSC DRV2. Program
    // the sequencer before its first sleep. AOP owns the PDC code and TCS.
    point(d, 32);
    volatile uint32_t *r = d->rscc;
    r[RsccStatus] = 1u << 24;
    r[RsccSlave] = 1;
    for (unsigned i = 0; i < 3; ++i) {
        r[RsccHiddenData + 2 * i] = i == 2 ? 0x80000000u : 0;
        r[RsccHiddenAddress + 2 * i] = 0;
    }
    r[RsccOverride] = 0;
    r[RsccStart] = 0x4520;
    r[RsccMatchLow] = 0x4510;
    r[RsccMatchHigh] = 0x4514;
    static const uint32_t sequence[] = {
        0xeaaae5a0, 0xe1a1ebab, 0xa2e0a581, 0xecac82e2, 0x0020edad
    };
    for (unsigned i = 0; i < 5; ++i) r[RsccSequence + i] = sequence[i];
    barrier();
    d->pdc[PdcStart] = 0;
    write_reg(&d->pdc[PdcEnable], 0x80000001);

    // Require a completed sleep before asking the sequencer to wake.
    int error = rsc_sleep(d, 33, &d->rscSleep);
    if (error) return error;
    volatile uint32_t *g = d->gmu;
    g[FalNext] = 1;
    g[Fal] = 1;
    write_reg(&g[Retention], 1);
    d->rscAck = g[RsccAck];
    if (d->rscAck & 2) return RadxaQ8BGmuReadback;
    write_reg(&g[RsccRequest], 2);
    point(d, 34);
    error = poll_reg(d, &g[RsccAck], 2, 2, 10000, &d->rscAck);
    if (!error) error = poll_reg(d, &r[RsccBusy], UINT32_MAX, 0, 10000, &d->rscBusy);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    write_reg(&g[RsccRequest], 0);
    if (error) return error;
    d->state = Awake;
    if (g[SysReset] != 1 || (g[HfiStatus] & 1)) return RadxaQ8BGmuBusy;
    return health(d);
}

static int prepare(RadxaQ8BGmu *d)
{
    // GMU addresses in the Linux a660_gmu.bin v3.1.10 block stream.
    enum { Code, External, Data };
    static const AdrenoFirmwareRegion regions[] = {
        {0, 0x4000, Code}, {0x4000, 0xffc000, External}, {0x10004000, 0x4000, Data}
    };
    AdrenoFirmwareBlock blocks[16];
    size_t count;
    if (AdrenoFirmwarePlanGmu(d->firmware, d->firmwareBytes, regions, 3, blocks, 16, &count)
        != AdrenoFirmwareSuccess || count != 15) return RadxaQ8BGmuFirmware;
    const AdrenoFirmwareBlock *version = &blocks[count - 1];
    if (version->address != 0x10007fdc || version->bytes != 24 ||
        le32(d->firmware + version->payload_offset + 4) != 0x3001000a)
        return RadxaQ8BGmuFirmware;

    point(d, 31);
    volatile uint32_t *g = d->gmu;
    if (!cx_on(d)) return RadxaQ8BGmuBusy;
    d->gxPower = g[GxPower];
    if ((d->gxPower & POWER_ON) || g[SysReset] != 1 || (g[HfiStatus] & 1) ||
        d->rscc[RsccBusy] || g[RsccRequest]) return RadxaQ8BGmuBusy;
    d->state = Configuring;
    d->retain = 1;
    d->resetVerified = 1;
    g[AoClear] = UINT32_MAX;
    g[AoMask] = ~(uint32_t)AoFaults;
    g[InterruptMask] = UINT32_MAX;
    write_reg(&g[InterruptClear], UINT32_MAX);
    if (health(d)) return RadxaQ8BGmuFault;
    int error = rsc_init(d);
    if (error) return error;

    point(d, 35);
    for (unsigned i = 0; i < Hfi; ++i)
        for (size_t j = 0; j < payloadBytes[i] / 4; ++j) d->cpu[i][j] = 0;
    if (AdrenoHfiInitializeStopped(&d->transport, d->cpu[Hfi], payloadBytes[Hfi],
                                   d->iova[Hfi], d, doorbell)) return RadxaQ8BGmuProtocol;

    volatile uint32_t *destinations[] = {g + Itcm, d->cpu[Cache], g + Dtcm};
    for (size_t i = 0; i < count; ++i) {
        const AdrenoFirmwareBlock *block = &blocks[i];
        if (!block->bytes) continue; // preallocation metadata
        unsigned region = block->region_identifier;
        volatile uint32_t *dst = destinations[region] + (block->address - regions[region].address) / 4;
        const uint8_t *src = d->firmware + block->payload_offset;
        for (size_t j = 0; j < block->bytes / 4; ++j) dst[j] = le32(src + j * 4);
        barrier();
        for (size_t j = 0; j < block->bytes / 4; ++j)
            if (dst[j] != le32(src + j * 4)) return RadxaQ8BGmuReadback;
    }
    d->coreVersion = g[Dtcm + 0xff8];
    d->hfiVersion = g[Dtcm + 0xffc];
    if (d->coreVersion != 0x3001000a || d->hfiVersion != 0x20010000) return RadxaQ8BGmuReadback;
    return health(d);
}

static int boot(RadxaQ8BGmu *d)
{
    volatile uint32_t *g = d->gmu;
    point(d, 36);
    g[InitResult] = 0;
    g[BootConfig] = 2;
    g[QueueAddress] = d->iova[Hfi];
    g[QueueInfo] = 1;
    g[FenceRange] = 0x802800a0;
    g[Cm3Config] = 0x4052;
    g[ChipId] = 0x06090000;
    g[LogAddress] = d->iova[Log] | 3u;
    barrier();

    // These GBIF registers belong to CX. No GX or RBBM access before GPU_SET.
    point(d, 37);
    for (unsigned i = 0; i < 4; ++i) d->gpu[GbifSide0 + i] = 0x71620;
    barrier();
    g[SysBusConfig] = 1;
    g[IcacheConfig] = 1;
    g[DcacheConfig] = 1;
    g[InterFrame] = 0x09c40400;
    g[RpmhControl] |= 0xf11;
    barrier();
    if (g[SysReset] != 1 || g[InitResult] || (g[HfiStatus] & 1) ||
        g[BootConfig] != 2 || g[QueueAddress] != d->iova[Hfi] || g[QueueInfo] != 1 ||
        g[FenceRange] != 0x802800a0 || g[Cm3Config] != 0x4052 || g[ChipId] != 0x06090000 ||
        g[LogAddress] != (d->iova[Log] | 3u) || g[SysBusConfig] != 1 || g[IcacheConfig] != 1 ||
        g[DcacheConfig] != 1 || g[InterFrame] != 0x09c40400 || (g[RpmhControl] & 0xf11) != 0xf11)
        return RadxaQ8BGmuReadback;
    if (health(d)) return RadxaQ8BGmuFault;

    g[SysReset] = 1;
    write_reg(&g[LogPointer], 0);
    d->state = Booted;
    d->resetVerified = 0;
    write_reg(&g[SysReset], 0);
    point(d, 38);
    int error = poll_reg(d, &g[InitResult], 0x1ff, 0x100, 100000, &d->ready);
    if (error) return error;
    // Firmware may assert CTRL_STATUS as soon as the table is visible.
    // Issue CTRL_INIT after FW_INIT_RESULT as in a6xx_gmu_hfi_start, and
    // require fresh, correlated HFI replies before considering GX ready.
    d->bootReset = g[SysReset];
    d->bootHfi = g[HfiStatus];
    if (d->bootReset || d->bootHfi == UINT32_MAX) return RadxaQ8BGmuReadback;
    write_reg(&g[HfiInit], 1);
    point(d, 39);
    return poll_reg(d, &g[HfiStatus], 1, 1, 10000, &d->hfi);
}

static int exchange(RadxaQ8BGmu *d, unsigned stage, unsigned id, const uint32_t *payload, size_t words)
{
    d->command = id;
    if (health(d)) return RadxaQ8BGmuFault;
    if (d->gmu[SysReset] || !(d->gmu[HfiStatus] & 1)) return RadxaQ8BGmuReadback;
    uint32_t header;
    d->transportError = AdrenoHfiSend(&d->transport, id, payload, words, &header);
    if (d->transportError) return RadxaQ8BGmuProtocol;
    point(d, stage);
    int error = poll_reg(d, &d->gmu[InterruptInfo], MessageQueue, MessageQueue, 1000000,
                         id == PrepareSlumber ? &d->slumberIrq : NULL);
    if (error) return error;
    write_reg(&d->gmu[InterruptClear], MessageQueue);

    // Accept a dedicated ACK or an A690 reply bearing the request ID.
    // In both formats the entire second word must echo the pending request.
    volatile uint32_t *response = d->transport.shared + ResponseHeader;
    uint32_t read = response[10];
    if (read >= 1024 || (read & 3) || read == response[11]) return RadxaQ8BGmuProtocol;
    barrier();
    volatile uint32_t *reply = d->transport.shared + 2048 + read;
    uint32_t ack = reply[0];
    uint32_t echo = reply[1];
    if (id == PrepareSlumber) {
        d->slumberReply = ack;
        d->slumberEcho = echo;
    }
    if ((ack & 0xff) != AckId && (ack & 0xff) != id) return RadxaQ8BGmuProtocol;
    if (echo != header) return RadxaQ8BGmuProtocol;
    uint32_t output[16];
    size_t returned;
    d->transportError = AdrenoHfiPoll(&d->transport, output, 16, &returned, &d->firmwareError);
    if (d->transportError || d->transport.skipped) return RadxaQ8BGmuProtocol;
    if (id == PrepareSlumber) d->slumberAck = 1;
    if (health(d)) return RadxaQ8BGmuFault;
    if (id != PrepareSlumber) ++d->ack;
    return RadxaQ8BGmuOK;
}

static int start_gx(RadxaQ8BGmu *d, const AdrenoHfiStartupConfig *votes)
{
    // Same transport and deadlines for table uploads, DCVS and slumber.
    static const AdrenoHfiStartupStage steps[] = {
        AdrenoHfiStagePerformance, AdrenoHfiStageBandwidth, AdrenoHfiStageCoreStart, AdrenoHfiStageStart
    };
    for (unsigned i = 0; i < sizeof(steps) / sizeof(steps[0]); ++i) {
        uint32_t id, payload[159];
        size_t words;
        if (AdrenoHfiStartupEncode(votes, steps[i], &id, payload, 159, &words))
            return RadxaQ8BGmuProtocol;
        int error = exchange(d, 40 + i, id, payload, words);
        if (error) return error;
        d->hfiStages |= 1u << steps[i];
    }
    volatile uint32_t *g = d->gmu;
    if (health(d)) return RadxaQ8BGmuFault;
    g[InterruptClear] = UINT32_MAX;
    write_reg(&g[InterruptMask], ~(uint32_t)Cm3Fault);
    const uint32_t vote[] = {1, RadxaQ8BGmuInitialPerf, RadxaQ8BGmuInitialBandwidth};
    int error = exchange(d, 44, Dcvs, vote, 3);
    if (error) return error;

    if (g[InterruptInfo] & GPU_ACK) return RadxaQ8BGmuReadback;
    d->state = Requested;
    write_reg(&g[HostInterrupt], GpuSet);
    point(d, 45);
    error = poll_reg(d, &g[InterruptInfo], GPU_ACK, GPU_ACK, 10000, &d->oobAck);
    if (error) return error;
    write_reg(&g[InterruptClear], GPU_ACK);
    point(d, 46);
    error = poll_reg(d, &g[PowerClock], GxOff, 0, 10000, &d->gxStatus);
    if (error) return error;
    error = poll_reg(d, &g[GxPower], POWER_ON, POWER_ON, 10000, &d->gxPower);
    if (error) return error;
    if (health(d) || !gx_on(d) || g[SysReset] || !(g[HfiStatus] & 1)) return RadxaQ8BGmuFault;
    d->state = Running;
    d->gx = 1;
    point(d, 47);
    return RadxaQ8BGmuOK;
}

static void release_gpu(RadxaQ8BGmu *d)
{
    // OOB release goes to HOST2GMU_SET, distinct from clearing the reply.
    write_reg(&d->gmu[HostInterrupt], GPU_ACK);
    d->gx = 0;
    d->state = Booted;
}

static int slumber(RadxaQ8BGmu *d)
{
    volatile uint32_t *g = d->gmu;
    if (health(d) || !gx_on(d)) return RadxaQ8BGmuFault;
    release_gpu(d);
    point(d, 48);
    int error = poll_reg(d, &g[PowerState], UINT32_MAX, 0, 100000, &d->stopPower);
    if (error) return error;
    for (unsigned i = 0; i < 2; ++i) {
        if (!cx_on(d) || !gx_on(d)) return RadxaQ8BGmuFault;
        const uint32_t mask = 1u << i;
        write_reg(&d->gpu[GbifHalt], mask);
        point(d, 49 + i);
        error = poll_reg(d, &d->gpu[GbifAck], mask, mask, 10000, NULL);
        if (error) break;
    }
    if (!cx_on(d) || !gx_on(d)) return RadxaQ8BGmuFault;
    write_reg(&d->gpu[GbifHalt], 0);
    if (error) return error;
    write_reg(&g[CounterEnable], 0);
    const uint32_t payload[] = {0, 0};
    error = exchange(d, 51, PrepareSlumber, payload, 2);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    write_reg(&g[FenceControl], 0);
    if (error) return error;
    point(d, 52);
    // Linux 575c09d24b6b and KGSL a6xx_gmu_wait_for_idle: wait for the
    // whole subsystem. Bit 23 alone can clear while the GMU is still busy.
    error = poll_reg(d, &g[CxBusy], CxGxCpuBusyIgnAhb, 0, 100000, &d->stopBusy);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    d->stopBusy2 = g[CxBusy2];
    return error;
}

static int stop_core(RadxaQ8BGmu *d)
{
    d->resetVerified = 0;
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    if (d->state == Requested || d->state == Running) release_gpu(d);
    volatile uint32_t *g = d->gmu;
    g[InterruptMask] = UINT32_MAX;
    g[AoMask] = UINT32_MAX;
    write_reg(&g[SysReset], 1);
    point(d, 53);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    d->resetVerified = g[SysReset] == 1;
    if (!d->resetVerified) return RadxaQ8BGmuReadback;
    if (d->state == Configuring) return RadxaQ8BGmuOK;
    d->state = Configuring;
    // Allow the last transition to finish without taking over a live request.
    d->rscStopReq = g[RsccRequest];
    if (d->rscStopReq) return RadxaQ8BGmuBusy;
    int error = poll_reg(d, &d->rscc[RsccBusy], UINT32_MAX, 0, 10000, &d->rscStopBusy);
    if (error) return error;
    error = rsc_sleep(d, 54, &d->rscStop);
    if (!cx_on(d)) return RadxaQ8BGmuFault;
    d->rscStopReq = g[RsccRequest];
    // Linux a6xx_rpmh_stop and KGSL a6xx_rscc_sleep_sequence complete on
    // STATUS0[16]. SEQ_BUSY can stay set in sleep. Wait for zero on wake.
    d->rscStopBusy = d->rscc[RsccBusy];
    if (error) return error;
    if (d->rscStopReq || d->rscStopBusy == UINT32_MAX) return RadxaQ8BGmuReadback;
    return poll_reg(d, &g[GxPower], POWER_ON, 0, 10000, &d->gxStop);
}

static int finish(RadxaQ8BGmu *d, int error)
{
    if (error) d->errorStage = d->stage;
    d->coreError = (uint32_t)stop_core(d);
    if (!error && d->coreError) d->errorStage = d->stage;
    d->stopError = d->coreError ? d->coreError : (uint32_t)error;
    // error and errorStage describe the first failure even if cleanup fails.
    if (!d->error) d->error = error ? (uint32_t)error : d->coreError;
    d->transport.poisoned = 1;
    d->gx = 0;
    d->retain = d->stopError != 0;
    d->state = d->retain ? Quarantined : Stopped;
    point(d, d->stopError ? 59 : 55);
    if (d->errorStage) d->stage = d->errorStage;
    return -(int)d->stopError;
}

int radxa_q8b_gmu_start(RadxaQ8BGmu *d)
{
    if (!d) return -RadxaQ8BGmuInvalid;
    if (d->state != Cold || d->stage) return -RadxaQ8BGmuBusy;
    point(d, 30);
    AdrenoHfiStartupConfig votes;
    int error = RadxaQ8BGmuInvalid;
    if (valid_layout(d) && radxa_q8b_gmu_votes(&votes) == AdrenoHfiStartupSuccess)
        error = prepare(d);
    if (!error) error = boot(d);
    if (!error) error = start_gx(d, &votes);
    if (!error) return 0;

    d->error = (uint32_t)error;
    d->errorStage = d->stage;
    if (d->state != Cold) {
        // An uncertain sequencer or CM3 handshake cannot prove quiescence.
        finish(d, error);
    } else if (error == RadxaQ8BGmuBusy || error == RadxaQ8BGmuFault) {
        d->state = Quarantined;
        d->retain = 1;
        d->stopError = (uint32_t)error;
    }
    return -error;
}

int radxa_q8b_gmu_stop(RadxaQ8BGmu *d)
{
    if (!d) return -RadxaQ8BGmuInvalid;
    if (d->state == Cold || d->state == Stopped || d->state == Quarantined)
        return -(int)d->stopError;
    if (d->state != Running) return -RadxaQ8BGmuBusy;
    int error = slumber(d);
    d->slumberError = (uint32_t)error;
    return finish(d, error);
}
