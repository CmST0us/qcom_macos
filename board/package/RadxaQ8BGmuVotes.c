// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "RadxaQ8BGmuVotes.h"
#include "../../third_party/UniXNU/kits/AdrenoFirmware/AdrenoHfiVotes.h"

// Q8B cmd-db ARC levels in little-endian halfwords. Keep retention entries
// in the index space. GMU MIN_SVS (0x30) rounds up to CX level 0x40.
static const uint16_t gfx[] = {0, 0x40, 0x80, 0xc0, 0xe0, 0x100, 0x140, 0x180, 0x1a0};
static const uint16_t cx[] = {0, 0x10, 0x40, 0x80, 0xc0, 0x100, 0x180, 0x1a0, 0x1e0};
static const uint16_t mx[] = {0, 0x10, 0x80, 0xc0, 0xe0, 0x100, 0x140, 0x180, 0x1a0, 0x1e0};

AdrenoHfiStartupStatus radxa_q8b_gmu_votes(AdrenoHfiStartupConfig *config)
{
    static const uint32_t gpuMHz[] = {0, 270, 410, 500, 547, 606, 640, 655, 690};
    static const uint32_t gmuMHz[] = {0, 200, 500};
    static const uint32_t gmuLevels[] = {0, 0x30, 0x80};
    enum { gpuCount = sizeof(gpuMHz) / sizeof(gpuMHz[0]),
           gmuCount = sizeof(gmuMHz) / sizeof(gmuMHz[0]) };
    _Static_assert(sizeof(gfx) / sizeof(gfx[0]) == gpuCount, "SC8280XP GPU levels");
    if (!config) return AdrenoHfiStartupInvalid;

    // Linux a6xx_hfi.c a690_build_bw_table. The host holds the real
    // gfx-mem interconnect vote throughout startup and GPU use.
    *config = (AdrenoHfiStartupConfig){
        .gpu_count = gpuCount, .gmu_count = gmuCount,
        .bandwidth_count = 1, .cnoc_count = 1, .ddr_count = 3,
        .cnoc_wait_mask = 1, .ddr_wait_mask = 1,
        .cnoc_addresses = {0x5003c},
        .cnoc_data = {{0x40000000}, {0x60000001}},
        .ddr_addresses = {0x50004, 0x50000, 0x500ac},
        .ddr_data = {{0x40000000, 0x40000000, 0x40000000}}
    };

    uint32_t gpuLevels[gpuCount], votes[gpuCount];
    for (unsigned i = 0; i < gpuCount; ++i) gpuLevels[i] = gfx[i];
    if (AdrenoHfiArcVotes(gpuLevels, gpuCount, (const uint8_t *)gfx, sizeof(gfx),
                          (const uint8_t *)mx, sizeof(mx), votes, gpuCount))
        return AdrenoHfiStartupInvalid;
    for (unsigned i = 0; i < gpuCount; ++i)
        config->gpu[i] = (AdrenoHfiPerformanceLevel){gpuMHz[i] * 1000000ULL, votes[i]};
    if (AdrenoHfiArcVotes(gmuLevels, gmuCount, (const uint8_t *)cx, sizeof(cx),
                          (const uint8_t *)mx, sizeof(mx), votes, gpuCount))
        return AdrenoHfiStartupInvalid;
    for (unsigned i = 0; i < gmuCount; ++i)
        config->gmu[i] = (AdrenoHfiPerformanceLevel){gmuMHz[i] * 1000000ULL, votes[i]};
    return AdrenoHfiStartupValidate(config);
}
