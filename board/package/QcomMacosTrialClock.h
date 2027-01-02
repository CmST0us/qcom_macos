// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Q8BStart samples POSIX UTC and CNTPCT / CNTFRQ in the same EFI call.
// XNU scales mach_absolute_time to 24 MHz. Use the physical counter here,
// just as in the loader, to include elapsed time up to calendar startup.
static inline int qcom_macos_trial_utc(uint64_t stamp, uint64_t ticks, uint64_t frequency, uint64_t *seconds) {
    const uint64_t utc = stamp >> 32;
    const uint64_t then = (uint32_t)stamp;
    if (!frequency || utc < 1735689600ULL || utc >= 4102444800ULL) return 1;
    const uint64_t now = ticks / frequency;
    if (now < then || now - then >= 4102444800ULL - utc) return 1;
    *seconds = utc + (now - then);
    return 0;
}
