// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { RADXA_Q8B_DP_HDMI = 2, RADXA_Q8B_DP_OUTPUTS = 3 };

#ifdef __cplusplus
extern "C" {
#endif

// Display owner, in sleepable thread context. Supply the EDID base block
// followed by its CTA extensions, in bytes. Notify true only after SST video
// is ready and the current sink supports stereo 48 kHz S16. Serialize events
// for each USB-C port (0, 1). Call false before retraining, PHY reset or clock
// removal, including on HPD loss. It waits for the audio worker to release
// LINK. Keep ADSP/GLINK processing runnable during the call.
bool radxa_q8b_dp_audio_supported(const uint8_t *edid, unsigned bytes);
void radxa_q8b_dp_audio_link(unsigned index, bool active);

// Audio worker. A new connection invalidates all previous start requests.
// Enable packets before LPASS GRAPH_START, stop LPASS before restoring LINK.
unsigned radxa_q8b_dp_audio_connection(unsigned index); // 0 when disconnected
int radxa_q8b_dp_audio_start_port(unsigned index, unsigned connection);
int radxa_q8b_dp_audio_stop_port(unsigned index);
void radxa_q8b_dp_audio_status_port(unsigned index, char *row, unsigned cap);

// The original entry points address the inherited DP2 -> HDMI stream.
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
