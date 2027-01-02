// SPDX-License-Identifier: MIT
#pragma once

#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

// Worker entry point. seconds is an absolute CLOCK_UPTIME_RAW deadline.
// The caller owns cancel until return and supplies qcom_macos_radio_note.
// Sample on entry and 15 seconds after each report. cw=1 denotes a unique
// transport match whose registry identity survived the entire observation.
void qcom_macos_radio_cw(const volatile sig_atomic_t *cancel, unsigned seconds);
// On the NVMe commissioning image, repeat a successful scan on the same adapter.
void qcom_macos_wifi_scan_commission(const volatile sig_atomic_t *cancel, unsigned seconds);

#ifdef __cplusplus
}
#endif
