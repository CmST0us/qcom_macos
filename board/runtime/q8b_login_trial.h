// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <string.h>
#include <sys/sysctl.h>

// Read the RAM gate and optional lab flag from a single bootargs snapshot.
// Missing required keys, malformed values and duplicate keys fail closed.
static unsigned q8b_login_trial_options(bool *lab)
{
    char args[2048];
    size_t length = sizeof(args);
    if (sysctlbyname("kern.bootargs", args, &length, NULL, 0) || !length ||
        length > sizeof(args) || strnlen(args, length) != length - 1)
        return 0;

    static const char *const keys[] = {"q8b-ram", "data-persist", "q8b-login-trace", "lab"};
    static const char *const values[] = {"1", "0", "1", "1"};
    bool seen[4] = {false};
    unsigned seconds = 0;
    char *cursor = args, *value;
    while ((value = strsep(&cursor, " \t\r\n")) != NULL) {
        const char *key = strsep(&value, "=");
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
            if (seen[i] || !value || strcmp(value, values[i]))
                return 0;
            seen[i] = true;
        }
    }
    if (!seen[0] || !seen[1] || !seen[2] || !seconds)
        return 0;
    if (lab)
        *lab = seen[3];
    return seconds;
}

static inline unsigned q8b_login_trial_seconds(void)
{
    return q8b_login_trial_options(NULL);
}
