// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../../third_party/UniXNU/kits/AdrenoFirmware/AdrenoHfiStartup.h"

#ifdef __cplusplus
extern "C" {
#endif

// HFI index 0 is off. Index 1 requests 270 MHz once at boot.
enum { Q8BGmuInitialPerf = 1, Q8BGmuInitialBandwidth = 0 };
AdrenoHfiStartupStatus q8b_gmu_votes(AdrenoHfiStartupConfig *config);

#ifdef __cplusplus
}
#endif
