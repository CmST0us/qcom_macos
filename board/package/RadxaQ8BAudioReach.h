// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Build RadxaQ8BAudioReach.cpp with -Ithird_party/UniXNU-sheng/package and link
// ShengGpr.c + ShengAudioReach.c from that directory as C. ShengAudioStream.h
// and ShengAudioOob.h are inline. RadxaQ8BAdsp.cpp provides the ShengAdsp.h API.
#ifdef __cplusplus
extern "C" {
#endif

// Register after the ADSP client table is ready, before the first GLINK poll.
// Idempotent. init also registers if called early enough to see the DSP OPEN.
int qcom_macos_reach_register(void);

// Serialize these calls on one sleepable worker. Supply 64 KiB noncached DMA,
// both addresses 16 KiB aligned, mapped for SID 0xc01. Pass only the low IOVA.
int qcom_macos_reach_init(void *dma, uint32_t iova);
int qcom_macos_reach_start(void);
// 480 interleaved S16_LE stereo frames at 48 kHz. 0 queued, 1 retry, <0 fault.
int qcom_macos_reach_write(const int16_t *samples, unsigned frames);
// After submitting silence, wait for the first successful WRITE_DONE of this
// run. Returns 0 on completion or a negative error (including timeout).
int qcom_macos_reach_wait_done(unsigned timeout_ms);
int qcom_macos_reach_stop(void); // Keep the graph and DMA mapping for restart.
// Final close, including after failed init. Keep the DMA and IOVA until 0.
int qcom_macos_reach_shutdown(void);

// May run concurrently. Counters start at zero for each successful start.
uint32_t qcom_macos_reach_completed(void);
// Decimal stage/result/DSP-status/queued/completed.
void qcom_macos_reach_status(char *row, unsigned cap);

#ifdef __cplusplus
}
#endif
