// SPDX-License-Identifier: MIT
#pragma once

#include <signal.h>

#ifdef __cplusplus
extern "C" {
#endif

// Run on separate daemon workers. The caller owns the cancellation flag until
// both return and supplies q8b_radio_note(const char *, ...).
void q8b_radio_net(const volatile sig_atomic_t *cancel);
void q8b_lan_net(const volatile sig_atomic_t *cancel);
// Bounded, pre-login setup for a persistent NVMe installation.
void q8b_lan_commission(const volatile sig_atomic_t *cancel);
// Observe the system-managed wireless lease without refreshing or configuring it.
void q8b_wifi_commission(const volatile sig_atomic_t *cancel);

#ifdef __cplusplus
}
#endif
