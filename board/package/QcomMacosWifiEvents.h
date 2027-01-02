// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

// Call on the radio worker, outside the WTL gate and port lock. Supply the
// attached Wi-Fi interface's verified BSD name. Return the first KEV post errno.

// Pass the published GET 19 state at registration, on actual power changes
// and after each accepted SET 19 (including a reassertion).
int qcom_macos_wifi_power_event(const char *name, bool on);

// Report radio usability on each new airportd PID's first successful GET 19
// and on subsequent usability changes, independently of association.
int qcom_macos_wifi_available_event(const char *name, bool available);

// Once per newly published, current scan cache, before its SCAN_DONE if any.
// Mark the publication notified only after a successful post.
int qcom_macos_wifi_cache_event(const char *name);

// One successful WTL scan_done (status == 0), including an empty result set.
int qcom_macos_wifi_scan_event(const char *name);

// Complete a pending SET 20 using its request format and published GET 21
// result (1 success, 2 failed, 9 timeout, 21 bad key). Success requires the
// associated AP's unicast BSSID. Pass nullptr for an unknown failed candidate.
int qcom_macos_wifi_association_event(const char *name, unsigned result, const uint8_t bssid[6], bool modern);

// Autonomous WTL reportLink transitions only (linkUp && portOpen && ifEnabled).
// Up needs a measured RSSI in dBm (-127 means unavailable). Down ignores it.
// Attempt all three posts (up 2/3/4, down 4/2/3) even on a post error.
int qcom_macos_wifi_link_event(const char *name, bool up, int rssi);
