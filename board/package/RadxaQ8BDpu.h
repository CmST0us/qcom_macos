// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

class IOService;
class IOMemoryDescriptor;
class OSObject;

// The closed queue declined a new request after the last flip retired.
// IOMFB still owns the request. Neither present nor retire it.
constexpr int kRadxaQ8BDpuQuiesced = -2;

extern "C" {
void radxa_q8b_dpu_init(IOService *);
unsigned radxa_q8b_dpu_status(char *, unsigned, char *vblank = nullptr, unsigned capacity = 0);
unsigned radxa_q8b_dpu_generation();
bool radxa_q8b_dpu_vblank_active();
bool radxa_q8b_dpu_shutdown();

// Sleepable DP worker, index 0 or 1. Train SST, configure 1080p60 RGB888,
// wide bus (PIXEL0 = 74.25 MHz) and request SEND_VIDEO before enabling.
// Disable before losing LINK, PIXEL0 or MDSS power, including on failed
// enable. A false disable retains ownership and requires a clocked retry.
bool radxa_q8b_typec_mirror(unsigned index, bool enable);

// Called under the display work loop for a validated full-screen swap.
// 1 confirmed, 2 queued on INTF6, 0 permits the firmware presenter.
// kRadxaQ8BDpuQuiesced declines the request. Other negatives are errors and
// keep both buffers held while DMA ownership is uncertain.
int radxa_q8b_dpu_present(OSObject *, IOMemoryDescriptor *, uint64_t stride, uint32_t format,
                    uint32_t planes, bool fullscreen);
void radxa_q8b_display_shutdown_refused(bool prepared);
// Work-loop only. A successful return reports the confirmed release edge
// and, separately, the first unambiguous presentation of the same request.
int radxa_q8b_dpu_complete(uint64_t *confirmed, uint64_t *presented = nullptr);
void radxa_q8b_dpu_retired(bool success = true);
bool radxa_q8b_dpu_cancel(bool timeout);
void radxa_q8b_dpu_disconnect(void *owner);

// Diagnostic readers hold the current frame only while sampling pixels.
const volatile uint32_t *radxa_q8b_dpu_begin_read(unsigned *generation);
void radxa_q8b_dpu_end_read(bool captured);
}
