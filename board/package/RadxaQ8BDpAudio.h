// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Thread context. Keep MDSS0 and the firmware DP2 SST stream up through stop.
// Enable DP packets before LPASS GRAPH_START. Stop LPASS before restoring DP.
int radxa_q8b_dp_audio_start(void); // 0 or negative errno
int radxa_q8b_dp_audio_stop(void);

// No log tag or newline. Hex except rc, state, MHz and lane count.
// dp=HW_VERSION/rc/state/failed_LINK_offset (0 idle, 1 on, 2 retry stop)
// clk=mask/HSCLK_SEL/symbol_MHz/lanes (bits 0..7: MDSS, AHB, AUX, LINK,
// LINK_INTF, PIXEL0, MDP, PLL). rb=CTRL/READY/AUDIO_CFG/STATUS/ACR/SDP/SDP2/LEVELS
// Samples live while owned. When idle returns the last operation's snapshot.
void radxa_q8b_dp_audio_status(char *row, unsigned cap);

#ifdef __cplusplus
}
#endif
