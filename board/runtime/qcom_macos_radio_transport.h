// SPDX-License-Identifier: MIT
#pragma once

#include <CoreFoundation/CoreFoundation.h>
#include <stdbool.h>

static inline bool qcom_macos_is_wifi_transport(CFTypeRef tag)
{
    return tag && CFGetTypeID(tag) == CFStringGetTypeID() &&
           (CFEqual(tag, CFSTR("MT7925-PCIe")) || CFEqual(tag, CFSTR("AX210-PCIe")));
}
