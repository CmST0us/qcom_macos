// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// The UFS login experiment is opt-in and only resumes an initialized volume.
// Keep the ordinary persistent boot and the RAM-only traces separate.
static inline int qcom_macos_persistent_login(void) {
    unsigned mode = 0, persist = 0, fua = 0, duration = 0, other = 0;
    return PE_parse_boot_argn("q8b-login-trace", &mode, sizeof mode) && mode == 2 &&
           PE_parse_boot_argn("data-persist", &persist, sizeof persist) && persist == 2 &&
           PE_parse_boot_argn("data-fua", &fua, sizeof fua) && fua == 1 &&
           PE_parse_boot_argn("autoreset", &duration, sizeof duration) && duration >= 100 && duration <= 1440 &&
           !PE_parse_boot_argn("q8b-ram", &other, sizeof other) &&
           !PE_parse_boot_argn("data-reset", &other, sizeof other) &&
           !PE_parse_boot_argn("data-init-empty", &other, sizeof other);
}
