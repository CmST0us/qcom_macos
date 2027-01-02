// SPDX-License-Identifier: MIT
// Fixed-size record shared with the BootLog reader. The tag occupies exactly 12 bytes.
#pragma once

#include <stdbool.h>
#include <string.h>

#define QCOM_MACOS_SNAPSHOT_MARKER_NAME ".q8b-snapshot-v1"
#define QCOM_MACOS_SNAPSHOT_MARKER_MAGIC "Q8B1 "

struct qcom_macos_snapshot_marker {
    char magic[5];
    char tag[12];
    char newline;
};

_Static_assert(sizeof(struct qcom_macos_snapshot_marker) == 18, "Q8B snapshot marker ABI");

static inline bool qcom_macos_snapshot_marker_valid(const struct qcom_macos_snapshot_marker *marker)
{
    if (memcmp(marker->magic, QCOM_MACOS_SNAPSHOT_MARKER_MAGIC, sizeof(marker->magic)) ||
        memcmp(marker->tag, "q8b-", 4) || marker->newline != '\n')
        return false;
    for (unsigned i = 4; i < sizeof(marker->tag); ++i) {
        char digit = marker->tag[i];
        if (!(digit >= '0' && digit <= '9') && !(digit >= 'a' && digit <= 'f'))
            return false;
    }
    return true;
}
