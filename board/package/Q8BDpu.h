// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

class IOService;
class IOMemoryDescriptor;
class OSObject;

extern "C" {
void q8b_dpu_init(IOService *);
unsigned q8b_dpu_status(char *, unsigned);
unsigned q8b_dpu_generation();
bool q8b_dpu_shutdown();

// Called under the display work loop for a validated full-screen swap.
// Positive means confirmed. Zero permits the firmware presenter. A negative
// return keeps both buffers held while the display's DMA target is uncertain.
int q8b_dpu_present(OSObject *, IOMemoryDescriptor *, uint64_t stride, uint32_t format,
                    uint32_t planes, bool fullscreen);

// Diagnostic readers hold the current frame only while sampling pixels.
const volatile uint32_t *q8b_dpu_begin_read(unsigned *generation);
void q8b_dpu_end_read(bool captured);
}
