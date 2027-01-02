// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../../third_party/UniXNU/kits/AdrenoFirmware/AdrenoHfiStartup.h"

#ifdef __cplusplus
extern "C" {
#endif

// HFI index 0 is off. Index 1 requests 270 MHz once at boot.
enum { RadxaQ8BGmuInitialPerf = 1, RadxaQ8BGmuInitialBandwidth = 0 };
AdrenoHfiStartupStatus radxa_q8b_gmu_votes(AdrenoHfiStartupConfig *config);

#ifdef __cplusplus
}
#endif
