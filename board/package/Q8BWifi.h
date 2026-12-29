// SPDX-License-Identifier: BSD-2-Clause-Patent
// Apple80211 ioctl ABI on 26C5035r. Adapted from UniXNU-sheng (2840883f),
// package/WifiNet.cpp. Copyright (c) 2026, UniXNU contributors.
// See ../UNIXNU-LICENSE.
#pragma once

#include "Q8BWifiWire.h"

class WTLWireless;

namespace Q8BWifi {
constexpr unsigned long Set = 0x802869c8UL;
constexpr unsigned long Get = 0xc02869c9UL;

struct Request {
    char name[16];
    int32_t type;
    int32_t value;
    uint32_t length;
    uint32_t reserved;
    uint64_t address;
};
static_assert(sizeof(Request) == 40 && offsetof(Request, address) == 32);

enum {
    Ssid = 1, AuthType = 2, CurrentChannel = 4, Rate = 8, Bssid = 9,
    Scan = 10, Result = 11, Capabilities = 12, State = 13, Phy = 14, OpMode = 15,
    Rssi = 16, Power = 19, SupportedChannels = 27, Driver = 43, Hardware = 44,
    Country = 51, Mcs = 57, ScanMultiple = 86, CurrentNetwork = 103, ChannelsInfo = 207,
    HardwareChannels = 254,
    InfraEnumerated = 512, DhcpDeviceTypeAllowed = 552, ConnectionId = 563,
};

struct ChannelList {
    uint32_t version;
    uint32_t count;
    Channel entries[401];
    uint32_t reserved;
};
static_assert(sizeof(ChannelList) == 4824);

union Reply {
    uint8_t bytes[sizeof(ChannelList)];
    uint32_t words[sizeof(ChannelList) / sizeof(uint32_t)];
    ChannelList channels;
    ScanRequest scan;
    ScanResult result;
};

// No user pointers are dereferenced on the station work loop.
struct Query {
    int32_t type;
    int32_t pid;
    uint32_t capacity;
    bool set;
    bool cached;
    bool powerOn;
    uint64_t nowNs;
    uint32_t length;
    uint32_t value;
    bool bytes;
    int error;
    Reply reply; // SET 10/86 uses scan as bounded copy-in space only.
};

// Each system client walks the cache independently. Access is serialized
// with the hardware scan and receive callbacks by the station work loop.
struct Cursor {
    int32_t pid;
    uint32_t index;
    uint64_t lastNs;
};

struct Frontend {
    Cursor readers[8];
    Cursor &reader(int32_t pid, uint64_t nowNs);
    int process(Query &query, const mtk_core_ops_v6 &ops, WTLWireless *device, const char country[3]);
};
} // namespace Q8BWifi

int q8b_wifi_ioctl(WTLWireless *device, unsigned long command, void *data);
