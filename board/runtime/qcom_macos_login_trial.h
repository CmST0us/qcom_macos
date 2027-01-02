// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <string.h>
#include <sys/sysctl.h>

enum qcom_macos_login_volume { QCOM_MACOS_EMPTY_RAM, QCOM_MACOS_LAB_RAM, QCOM_MACOS_RESUME_UFS };

// Read all selectors from one bootargs snapshot. Only a timed resume may
// materialize templates or run observers on persistent Data.
static unsigned qcom_macos_login_trial_options(enum qcom_macos_login_volume *volume)
{
    char args[2048];
    size_t length = sizeof(args);
    if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) || !length ||
        length > sizeof(args) || strnlen(args, length) != length - 1)
        return 0;

    enum { RAM, PERSIST, TRACE, LAB, FUA, COUNT };
    static const char *const keys[COUNT] = {"q8b-ram", "data-persist", "q8b-login-trace", "lab", "data-fua"};
    char seen[COUNT] = {0};
    unsigned seconds = 0;
    char *cursor = args, *value;
    while ((value = strsep(&cursor, " \t\r\n")) != NULL) {
        const char *key = strsep(&value, "=");
        if (!strcmp(key, "data-reset") || !strcmp(key, "data-init-empty"))
            return 0;
        if (!strcmp(key, "autoreset")) {
            if (seconds || !value || !*value || *value == '0')
                return 0;
            for (; *value; ++value) {
                if (*value < '0' || *value > '9')
                    return 0;
                seconds = seconds * 10 + (unsigned)(*value - '0');
                if (seconds > 1440)
                    return 0;
            }
            if (seconds < 100)
                return 0;
        }
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
            if (strcmp(key, keys[i]))
                continue;
            if (seen[i] || !value || !value[0] || value[1])
                return 0;
            seen[i] = value[0];
        }
    }
    enum qcom_macos_login_volume mode;
    if (seen[TRACE] == '1' && seen[RAM] == '1' && seen[PERSIST] == '0' &&
        !seen[FUA] && (!seen[LAB] || seen[LAB] == '1'))
        mode = seen[LAB] ? QCOM_MACOS_LAB_RAM : QCOM_MACOS_EMPTY_RAM;
    else if (seen[TRACE] == '2' && !seen[RAM] && seen[PERSIST] == '2' && seen[FUA] == '1' && !seen[LAB])
        mode = QCOM_MACOS_RESUME_UFS;
    else
        return 0;
    if (volume)
        *volume = mode;
    return seconds;
}

static inline unsigned qcom_macos_login_trial_seconds(void)
{
    return qcom_macos_login_trial_options(NULL);
}
