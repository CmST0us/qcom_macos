// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple80211 ABI on 26C5035r. Adapted from UniXNU-sheng (d2310ee),
// package/{WifiNet,ShengEthernet}.cpp. Copyright (c) 2026, UniXNU contributors.
// See ../UNIXNU-LICENSE.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace QcomMacosWifi {
constexpr unsigned long Set = 0x802869c8UL;
constexpr unsigned long Get = 0xc02869c9UL;
constexpr int Result = 11;

// Driver-only state, never embedded in either form of the wire request.
struct Cursor {
    int32_t pid;
    uint32_t index;
    uint64_t lastNs;
};

struct Request {
    char name[16];
    int32_t type;
    int32_t value;
    uint32_t length;
    uint32_t reserved;
    uint64_t address;
};
static_assert(sizeof(Request) == 40 && offsetof(Request, address) == 32);
} // namespace QcomMacosWifi

extern "C" int qcom_macos_wireless_kernel_request(unsigned long, void *, void *, QcomMacosWifi::Cursor *);
