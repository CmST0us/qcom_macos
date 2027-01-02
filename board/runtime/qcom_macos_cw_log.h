// SPDX-License-Identifier: MIT
#pragma once

#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

// At most one boot-local snapshot per helper process (4 s, 30000 entries).
// deadline is absolute CLOCK_UPTIME_RAW seconds. The caller owns cancel until
// return and supplies qcom_macos_radio_note. Only fixed labels and counts are emitted.
// Counts describe log entries, not unique requests or successful operations.
// Denials are attributed to the emitting service, never to a client identity.
void qcom_macos_cw_log(const volatile sig_atomic_t *cancel, unsigned deadline);

#ifdef __cplusplus
}
#endif
