// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The wired worker owns this bridge and calls these operations serially.
// prepare() establishes memory decoding, but leaves bus mastering disabled.
struct RadxaQ8BLanBridge {
    uintptr_t sfr[2];
    bool prepare();
    bool master(unsigned portMask);
    const char *failure() const;
};
