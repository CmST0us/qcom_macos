// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/QcomMacosWifiUserRequest.h"
#include <cassert>

using namespace QcomMacosWifi;

int main()
{
    UserRequest scan{};
    scan.command = Set;
    scan.sent = 0x14e8;
    scan.payload[0x200] = 3;
    scan.request.type = 86;
    scan.request.address = UINT64_MAX;
    scan.request.reserved = 1;
    assert(scan.prepare(0));
    assert(scan.request.length == scan.sent && scan.payload[0x200] == 3);
    assert(!scan.request.address && !scan.request.reserved);
    --scan.sent;
    assert(!scan.prepare(0));
    scan.sent = sizeof scan.payload + 1;
    assert(!scan.prepare(0));

    UserRequest result{};
    result.command = Get;
    result.request.type = 11;
    memset(result.payload, 0x5a, sizeof result.payload);
    assert(result.prepare(0x8e8));
    assert(result.request.length == 0x8e8);
    for (const auto byte : result.payload) assert(!byte);
    assert(result.prepare(0x200));
    assert(result.request.length == 0x200);
    result.request.length = 0;
    assert(result.prepare(UINT32_MAX));
    assert(result.request.length == sizeof result.payload);
    ++result.request.length;
    assert(!result.prepare(UINT32_MAX));

    UserRequest scalar{};
    scalar.command = Get;
    scalar.request.type = 563;
    assert(scalar.prepare(4) && scalar.request.length == 0);
    assert(!scalar.prepare(0) && !scalar.prepare(3));
    scalar.sent = 4;
    assert(scalar.prepare(4) && scalar.request.length == 4);
    UserRequest country{};
    country.command = Get;
    country.request.type = 51;
    country.sent = 3;
    assert(country.prepare(3) && country.request.length == 3);
    country.request.length = 0;
    assert(country.prepare(16) && country.request.length == 3);
    scalar.command = 0;
    assert(!scalar.prepare(4));
}
