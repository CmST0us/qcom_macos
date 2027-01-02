// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Run on a sleeping worker, serialized with the other board GCC probes.
// The returned DBI VA covers 8 KiB including iATU at +0x1000. Mappings
// live until reboot. Busy or failed probes return zero. After handoff,
// another probe just checks the link, even if the caller has enabled DMA.
uintptr_t radxa_q8b_lan_link_start();

// Non-sleeping live check. False before successful handoff or on link loss.
bool radxa_q8b_lan_link_up();
// Static stage name for the bridge worker after a failed start.
const char *radxa_q8b_lan_link_failure();
