// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "../../third_party/UniXNU/kits/AdrenoFirmware/AdrenoHfi.h"

#ifdef __cplusplus
extern "C" {
#endif

enum RadxaQ8BGmuError {
    RadxaQ8BGmuOK, RadxaQ8BGmuInvalid, RadxaQ8BGmuFirmware, RadxaQ8BGmuBusy, RadxaQ8BGmuFault,
    RadxaQ8BGmuTimeout, RadxaQ8BGmuReadback, RadxaQ8BGmuProtocol, RadxaQ8BGmuClock
};

// Zero-initialize once per cold boot. The caller serializes start/stop, owns CX,
// clocks, gfx-mem and SID 5, and verifies the firmware digest before start.
// Map the full GMU (0x34000, including GPUCC), RSCC/PDC (0x10000 each)
// and GPU (0x40000) windows. Keep HFI/GMU IRQs reserved for polling.
typedef struct RadxaQ8BGmu {
    volatile uint32_t *gmu, *rscc, *pdc, *gpu;
    const uint8_t *firmware;
    size_t firmwareBytes;
    // NativeAdrenoGmuContextPayloads order: icache, dummy, debug, log, HFI.
    // Coherent CPU views of 0xffc000, 0x4000, 0x7000, 0x4000, 0x4000 bytes.
    volatile uint32_t *cpu[5];
    uint32_t iova[5];
    void (*point)(unsigned);
    // ready/hfi are the sampled status registers, ack counts startup + DCVS
    // responses (5), gx is true only while the verified GPU_SET is held.
    uint32_t stage, ready, hfi, ack, gx, error;
    uint32_t bootReset, bootHfi;
    uint32_t coreVersion, hfiVersion, gxStatus, oobAck, aoStatus, irqInfo;
    uint32_t cxPower, gxPower, gxStop, rscSleep, rscAck, rscBusy, rscStop, hfiStages;
    uint32_t command, firmwareError, transportError, errorStage, stopError;
    uint32_t resetVerified, retain, state;
    AdrenoHfi transport;
    // Snapshots for the owner after stop. slumberAck counts only a verified
    // PREPARE_SLUMBER response. slumberError covers release through AO idle,
    // coreError the separate CM3 reset, RSCC sleep and GX off checks.
    uint32_t slumberError, slumberAck, slumberIrq, slumberReply, slumberEcho;
    uint32_t stopPower, stopBusy, stopBusy2;
    uint32_t coreError, rscStopReq, rscStopBusy;
} RadxaQ8BGmu;

// Returns zero or a negative RadxaQ8BGmuError. Success hands the caller a powered
// GX for CP initialization. Drain GPU work before stop. Keep all mappings and
// power votes while retain is set. The owner must also drain the SMMU before
// reusing memory. A failed attempt must not be replayed on live hardware.
int radxa_q8b_gmu_start(struct RadxaQ8BGmu *device);
int radxa_q8b_gmu_stop(struct RadxaQ8BGmu *device);

#ifdef __cplusplus
}
#endif
