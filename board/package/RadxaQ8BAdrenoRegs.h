// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

// SC8280XP, chip 0x06090000. Dword offsets from Mesa 26.3.1 a6xx.xml
// and a6xx_gmu.xml. GMU offsets below are relative to its own MMIO window.
namespace RadxaQ8BA690 {
enum GpuRegister : uint32_t {
    GBIF_HALT = 0x3c45,
    RBBM_GBIF_HALT = 0x0016,
    CP_ADDR_MODE_CNTL = 0x0842,
    VSC_ADDR_MODE_CNTL = 0x0c01,
    GRAS_ADDR_MODE_CNTL = 0x8601,
    RB_ADDR_MODE_CNTL = 0x8e05,
    PC_ADDR_MODE_CNTL = 0x9e01,
    HLSQ_ADDR_MODE_CNTL = 0xbe05,
    VFD_ADDR_MODE_CNTL = 0xa601,
    VPC_ADDR_MODE_CNTL = 0x9601,
    UCHE_ADDR_MODE_CNTL = 0x0e00,
    SP_ADDR_MODE_CNTL = 0xae01,
    TPL1_ADDR_MODE_CNTL = 0xb601,
    RBBM_SECVID_TSB_ADDR_MODE_CNTL = 0xf810,
    RBBM_SECVID_TSB_TRUSTED_SIZE = 0xf802,
    RBBM_SECVID_TSB_CNTL = 0xf803,
    RBBM_CLOCK_CNTL = 0x00ae,
    GBIF_QSB_SIDE0 = 0x3c03,
    GBIF_QSB_SIDE1 = 0x3c04,
    GBIF_QSB_SIDE2 = 0x3c05,
    GBIF_QSB_SIDE3 = 0x3c06,
    RBBM_GBIF_CLIENT_QOS_CNTL = 0x0011,
    RBBM_PERFCTR_GPU_BUSY_MASKED = 0x050b,
    UCHE_WRITE_RANGE_MAX = 0x0e05,
    UCHE_TRAP_BASE = 0x0e09,
    UCHE_WRITE_THRU_BASE = 0x0e07,
    UCHE_FILTER_CNTL = 0x0e18,
    UCHE_CACHE_WAYS = 0x0e17,
    CP_ROQ_THRESHOLDS_2 = 0x08c2,
    CP_ROQ_THRESHOLDS_1 = 0x08c1,
    CP_LPAC_PROG_FIFO_SIZE = 0x0b34,
    CP_MEM_POOL_SIZE = 0x08c3,
    PC_DBG_ECO_CNTL = 0x9e00,
    CP_AHB_CNTL = 0x098d,
    RBBM_PERFCTR_CNTL = 0x0500,
    CP_PERFCTR_CP_SEL = 0x08d0,
    RB_NC_MODE_CNTL = 0x8e08,
    TPL1_NC_MODE_CNTL = 0xb604,
    SP_NC_MODE_CNTL = 0xae02,
    UCHE_MODE_CNTL = 0x0e01,
    RBBM_NC_MODE_CNTL = 0x0534,
    RBBM_INTERFACE_HANG_INT_CNTL = 0x001f,
    UCHE_CLIENT_PF = 0x0e19,
    TPL1_BICUBIC_WEIGHTS_TABLE = 0xb608,
    CP_PROTECT_CNTL = 0x084f,
    CP_PROTECT = 0x0850,
    CP_CHICKEN_DBG = 0x0841,
    UCHE_CMDQ_CONFIG = 0x0e3c,
    CP_APRIV_CNTL = 0x0844,
    RBBM_INT_0_MASK = 0x0038,
    CP_SQE_INSTR_BASE = 0x0830,
    CP_SQE_CNTL = 0x0808,
    CP_RB_RPTR = 0x0806,
    CP_RB_WPTR = 0x0807,
    CP_RB_CNTL = 0x0802,
    CP_RB_BASE = 0x0800,
    CP_RB_RPTR_ADDR = 0x0804,
    RBBM_STATUS = 0x0210,
    RBBM_STATUS3 = 0x0213,
    RBBM_INT_0_STATUS = 0x0201,
    CP_HW_FAULT = 0x0821,
    CP_PROTECT_STATUS = 0x0824,
    CP_INTERRUPT_STATUS = 0x0823,
};

constexpr uint32_t GmuBase = 0x6a000 / 4;
enum GmuRegister : uint32_t {
    GPU_GMU_AO_GMU_CGC_MODE_CNTL = 0x23b09 - GmuBase,
    GPU_GMU_AO_GMU_CGC_DELAY_CNTL = 0x23b0a - GmuBase,
    GPU_GMU_AO_GMU_CGC_HYST_CNTL = 0x23b0b - GmuBase,
    GPU_GMU_GX_SPTPRAC_CLOCK_CONTROL = 0x1a880 - GmuBase,
    GMU_CX_GMU_POWER_COUNTER_SELECT_1 = 0x1f842 - GmuBase,
    GPU_GMU_AO_GPU_CX_BUSY_MASK = 0x23b0e - GmuBase,
    GMU_CX_GMU_POWER_COUNTER_SELECT_0 = 0x1f841 - GmuBase,
    GMU_CX_GMU_POWER_COUNTER_ENABLE = 0x1f840 - GmuBase,
    GMU_AHB_FENCE_STATUS = 0x23b13 - GmuBase,
    GMU_AHB_FENCE_STATUS_CLR = 0x23b14 - GmuBase,
    GMU_SPTPRAC_PWR_CLK_STATUS = 0x1f8d0 - GmuBase,
};

struct RegisterValue {
    uint32_t reg;
    uint32_t value;
};

// Linux drm/msm a6xx_catalog.c, a690_hwcg. GMU CGC uses the GMU window.
constexpr RegisterValue ClockGating[] = {
    {0x00b0, 0x02222222}, // RBBM_CLOCK_CNTL_SP0
    {0x00b4, 0x02222220}, // RBBM_CLOCK_CNTL2_SP0
    {0x00b8, 0x00000080}, // RBBM_CLOCK_DELAY_SP0
    {0x00bc, 0x0000f3cf}, // RBBM_CLOCK_HYST_SP0
    {0x00c0, 0x22222222}, // RBBM_CLOCK_CNTL_TP0
    {0x00c4, 0x22222222}, // RBBM_CLOCK_CNTL2_TP0
    {0x00c8, 0x22222222}, // RBBM_CLOCK_CNTL3_TP0
    {0x00cc, 0x00022222}, // RBBM_CLOCK_CNTL4_TP0
    {0x00d0, 0x11111111}, // RBBM_CLOCK_DELAY_TP0
    {0x00d4, 0x11111111}, // RBBM_CLOCK_DELAY2_TP0
    {0x00d8, 0x11111111}, // RBBM_CLOCK_DELAY3_TP0
    {0x00dc, 0x00011111}, // RBBM_CLOCK_DELAY4_TP0
    {0x00e0, 0x77777777}, // RBBM_CLOCK_HYST_TP0
    {0x00e4, 0x77777777}, // RBBM_CLOCK_HYST2_TP0
    {0x00e8, 0x77777777}, // RBBM_CLOCK_HYST3_TP0
    {0x00ec, 0x00077777}, // RBBM_CLOCK_HYST4_TP0
    {0x00f0, 0x22222222}, // RBBM_CLOCK_CNTL_RB0
    {0x00f4, 0x01002222}, // RBBM_CLOCK_CNTL2_RB0
    {0x00f8, 0x00002220}, // RBBM_CLOCK_CNTL_CCU0
    {0x0100, 0x00040f00}, // RBBM_CLOCK_HYST_RB_CCU0
    {0x0104, 0x25222022}, // RBBM_CLOCK_CNTL_RAC
    {0x0105, 0x00005555}, // RBBM_CLOCK_CNTL2_RAC
    {0x0106, 0x00000011}, // RBBM_CLOCK_DELAY_RAC
    {0x0107, 0x00445044}, // RBBM_CLOCK_HYST_RAC
    {0x0108, 0x04222222}, // RBBM_CLOCK_CNTL_TSE_RAS_RBBM
    {0x0111, 0x00002222}, // RBBM_CLOCK_MODE_VFD
    {0x0114, 0x00222222}, // RBBM_CLOCK_MODE_GPC
    {0x0117, 0x00000002}, // RBBM_CLOCK_DELAY_HLSQ_2
    {0x011b, 0x00002222}, // RBBM_CLOCK_MODE_HLSQ
    {0x0109, 0x00004000}, // RBBM_CLOCK_DELAY_TSE_RAS_RBBM
    {0x0112, 0x00002222}, // RBBM_CLOCK_DELAY_VFD
    {0x0115, 0x00000200}, // RBBM_CLOCK_DELAY_GPC
    {0x011c, 0x00000000}, // RBBM_CLOCK_DELAY_HLSQ
    {0x010a, 0x00000000}, // RBBM_CLOCK_HYST_TSE_RAS_RBBM
    {0x0113, 0x00000000}, // RBBM_CLOCK_HYST_VFD
    {0x0116, 0x04104004}, // RBBM_CLOCK_HYST_GPC
    {0x011d, 0x00000000}, // RBBM_CLOCK_HYST_HLSQ
    {0x0120, 0x00000222}, // RBBM_CLOCK_CNTL_TEX_FCHE
    {0x0121, 0x00000111}, // RBBM_CLOCK_DELAY_TEX_FCHE
    {0x0122, 0x00000000}, // RBBM_CLOCK_HYST_TEX_FCHE
    {0x010b, 0x22222222}, // RBBM_CLOCK_CNTL_UCHE
    {0x0110, 0x00000004}, // RBBM_CLOCK_HYST_UCHE
    {0x010f, 0x00000002}, // RBBM_CLOCK_DELAY_UCHE
    {0x00ae, 0x8aa8aa82}, // RBBM_CLOCK_CNTL
    {0x0533, 0x00000182}, // RBBM_ISDB_CNT
    {0x0044, 0x00000000}, // RBBM_RAC_THRESHOLD_CNT
    {0x0042, 0x00000000}, // RBBM_SP_HYST_CNT
    {0x0118, 0x00000222}, // RBBM_CLOCK_CNTL_GMU_GX
    {0x0119, 0x00000111}, // RBBM_CLOCK_DELAY_GMU_GX
    {0x011a, 0x00000555}, // RBBM_CLOCK_HYST_GMU_GX
};

// CP_PROTECT encodes the inclusive span length minus one in bits 30:18.
// Linux a690_protect_regs uses slots 0..33 and 47, the final open-ended span.
constexpr uint32_t readOnly(uint32_t start, uint32_t lengthMinusOne) {
    return start | (lengthMinusOne << 18);
}

constexpr uint32_t noAccess(uint32_t start, uint32_t lengthMinusOne) {
    return (1u << 31) | readOnly(start, lengthMinusOne);
}

constexpr RegisterValue Protection[] = {
    {CP_PROTECT + 0, readOnly(0x00000, 0x04ff)},
    {CP_PROTECT + 1, readOnly(0x00501, 0x0001)},
    {CP_PROTECT + 2, readOnly(0x0050b, 0x02f4)},
    {CP_PROTECT + 3, noAccess(0x0050e, 0x0000)},
    {CP_PROTECT + 4, noAccess(0x00510, 0x0000)},
    {CP_PROTECT + 5, noAccess(0x00534, 0x0000)},
    {CP_PROTECT + 6, noAccess(0x00800, 0x0082)},
    {CP_PROTECT + 7, noAccess(0x008a0, 0x0008)},
    {CP_PROTECT + 8, noAccess(0x008ab, 0x0024)},
    {CP_PROTECT + 9, readOnly(0x008de, 0x00ae)},
    {CP_PROTECT + 10, noAccess(0x00900, 0x004d)},
    {CP_PROTECT + 11, noAccess(0x0098d, 0x0272)},
    {CP_PROTECT + 12, noAccess(0x00e00, 0x0001)},
    {CP_PROTECT + 13, noAccess(0x00e03, 0x000c)},
    {CP_PROTECT + 14, noAccess(0x03c00, 0x00c3)},
    {CP_PROTECT + 15, readOnly(0x03cc4, 0x1fff)},
    {CP_PROTECT + 16, noAccess(0x08630, 0x01cf)},
    {CP_PROTECT + 17, noAccess(0x08e00, 0x0000)},
    {CP_PROTECT + 18, noAccess(0x08e08, 0x0007)},
    {CP_PROTECT + 19, noAccess(0x08e50, 0x001f)},
    {CP_PROTECT + 20, noAccess(0x08e80, 0x027f)},
    {CP_PROTECT + 21, noAccess(0x09624, 0x01db)},
    {CP_PROTECT + 22, noAccess(0x09e60, 0x0011)},
    {CP_PROTECT + 23, noAccess(0x09e78, 0x0187)},
    {CP_PROTECT + 24, noAccess(0x0a630, 0x01cf)},
    {CP_PROTECT + 25, noAccess(0x0ae02, 0x0000)},
    {CP_PROTECT + 26, noAccess(0x0ae50, 0x012f)},
    {CP_PROTECT + 27, noAccess(0x0b604, 0x0000)},
    {CP_PROTECT + 28, noAccess(0x0b608, 0x0006)},
    {CP_PROTECT + 29, noAccess(0x0be02, 0x0001)},
    {CP_PROTECT + 30, noAccess(0x0be20, 0x015f)},
    {CP_PROTECT + 31, noAccess(0x0d000, 0x05ff)},
    {CP_PROTECT + 32, noAccess(0x0f000, 0x0bff)},
    {CP_PROTECT + 33, readOnly(0x0fc00, 0x1fff)},
    {CP_PROTECT + 47, noAccess(0x11c00, 0x0000)},
};
} // namespace RadxaQ8BA690
