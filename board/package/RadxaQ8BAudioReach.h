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

// One control worker serializes graph commands. After START, a single PCM
// worker can WRITE to that route until it hands it back for STOP. Other
// routes may be opened or closed concurrently with those writes. Supply the
// same 64 KiB SID 0xc01 noncached allocation and low IOVA, both 16 KiB
// aligned, for all three routes. Each has a disjoint ring and OOB lease.
int qcom_macos_reach_open_port(unsigned index, void *dma, uint32_t iova);
int qcom_macos_reach_start_port(unsigned index);
int qcom_macos_reach_write_port(unsigned index, const int16_t *samples, unsigned frames);
int qcom_macos_reach_wait_port(unsigned index, unsigned timeout_ms);
int qcom_macos_reach_stop_port(unsigned index);
int qcom_macos_reach_close_port(unsigned index);
// Control worker only. Reports GLINK loss even on an idle graph.
int qcom_macos_reach_error_port(unsigned index);
uint32_t qcom_macos_reach_completed_port(unsigned index);
// Cumulative non-silent periods with a matching, successful DSP WRITE_DONE.
uint32_t qcom_macos_reach_played_port(unsigned index);
void qcom_macos_reach_status_port(unsigned index, char *row, unsigned cap);

// Original HDMI entry points (DP2).
int qcom_macos_reach_init(void *dma, uint32_t iova);
int qcom_macos_reach_start(void);
// 480 interleaved S16_LE stereo frames at 48 kHz. 0 queued, 1 retry, <0 fault.
int qcom_macos_reach_write(const int16_t *samples, unsigned frames);
// After submitting silence, wait for the first successful WRITE_DONE of this
// run. Returns 0 on completion or a negative error (including timeout).
int qcom_macos_reach_wait_done(unsigned timeout_ms);
int qcom_macos_reach_stop(void); // Keep the graph and DMA mapping for restart.
// Final close of every port, including after failed init. Keep the DMA and
// IOVA until all mappings have been returned and the ADSP is idle.
int qcom_macos_reach_shutdown(void);

// May run concurrently. Counters start at zero for each successful start.
uint32_t qcom_macos_reach_completed(void);
// Decimal stage/result/DSP-status/queued/completed.
void qcom_macos_reach_status(char *row, unsigned cap);

#ifdef __cplusplus
}
#endif
