// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Sleepable USB worker, one ordered event stream per connector. index 0/1
// selects MDSS0 DP0/DP1. flipped means CC2. lanes is the Alt Mode allocation
// (2 for USB3+DP, 4 for DP-only). HPD and IRQ_HPD come from PD Attention.
// Hold USB GDSC, QMP supplies, reference/AUX clocks, common mux/reset and SBU
// in the selected mode across this call and the lifetime of the stream.
// Keep the HDMI scanout and MDSS votes live during mirroring. SC8280XP
// requires MMCX SVS for HBR and SVS_L1 for the single-lane HBR2 fallback.
// The board video power coordinator retains a NOM idle floor.
//
// Pass lanes=0 or hpd=false BEFORE changing the mux, removing power or
// detaching the scanout. Returns 0 or negative errno. Retry failed stops
// with the resources held. An active update can be repeated after failure.
int radxa_q8b_typec_dp_update(unsigned index, bool flipped, unsigned lanes,
                              bool hpd, bool hpdIrq);

// Lock-free snapshot. True only for live video and a validated CTA claim
// for stereo LPCM, 48 kHz, 16-bit. Serialize audio packet I/O with update
// and quiesce it before detach/retrain. A snapshot does not pin clocks.
bool radxa_q8b_typec_dp_audio_capable(unsigned index);

#ifdef __cplusplus
}
#endif
