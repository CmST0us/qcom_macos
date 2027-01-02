// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#ifndef __cplusplus
#include <stdbool.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

// Local roles. A sink can be a USB host. host is the xHCI decision,
// including the USB data flag. A DP-only adapter can still set dfp.
typedef struct RadxaQ8BTypeCState {
    bool connected;
    bool host;             // connected && dfp && usbData
    bool source;
    unsigned powerMode;    // UCSI power operation mode, 3 = negotiated PD
    unsigned request;      // PD Request Data Object, zero when unavailable
    bool powerReading;     // UCSI 2.1 reports measured values independently of the RDO
    unsigned vbusMv, averageMa, peakMa;
    bool flipped;          // CC2 when orientationKnown. Q8B CC_DIR high = CC2
    bool hpd;
    bool hpdIrq;           // pending IRQ_HPD, consumed by one successful get()
    unsigned dpLanes;      // 0, 2 (DP + USB3) or 4 (DP only), independent of HPD
    unsigned dpPin;        // SC8280XP PAN assignment, C=3, D=4, E=5, F=6
    bool orientationKnown;
    bool dataRoleKnown;
    bool usbData;
    bool hpdDropped;       // HPD fell since last get(), even if already high again
    bool linkUp;           // GLINK transport state, valid also when get() returns false
    bool dfp;              // UFP partner, including a powered cable with UFP
    unsigned generation;   // discard the previous session on change, even if get() fails
} RadxaQ8BTypeCState;

// Register once before the first GLINK poll. The handle survives ADSP
// restarts. Call poll every 100 ms, preferably just before the GLINK pump
// so that queueing a retry is ordered with channel down and queue flush.
void radxa_q8b_typec_policy_start(void);
void radxa_q8b_typec_policy_poll(void);
bool radxa_q8b_typec_policy_online(void); // GLINK up, independent of UCSI readiness

// One consumer per port, in thread context. Index 0/1 selects USB0/DP0
// or USB1/DP1. False returns only linkUp and generation for a valid index.
// Retire old resources on !linkUp or generation change, including a rapid
// reconnect between polls. A confirmed unplug returns true with connected
// false. Stop the old stream on hpdDropped before using the current hpd.
bool radxa_q8b_typec_policy_get(unsigned index, RadxaQ8BTypeCState *out);

#ifdef __cplusplus
}
#endif
