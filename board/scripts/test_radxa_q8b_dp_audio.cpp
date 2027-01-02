// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO peer for the actual DP2 entry points, including 16 KiB page bias.
#include <algorithm>
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace peer {
constexpr unsigned base = 0x0ae98000, phy = 0x0aec2000, cc = 0x0af00000;
constexpr unsigned hw = 0x0ae9a000, tx = 0x0ae9a400;
std::array<uint32_t, (cc + 0x4000 - base) / 4> regs, original;
unsigned maps, failPage, writes, drop, dpReads, phyReads;
constexpr unsigned allowed[] = {0x228, 0x22c, 0x240, 0x244, 0x230, 0x234, 0x2a8, 0x2ac,
                                0x278, 0x27c, 0x290, 0x294, 0x210, 0x044, 0x200};
uint32_t &reg(unsigned addr) {
    assert(addr >= base && addr < cc + 0x4000 && !(addr & 3));
    return regs[(addr - base) / 4];
}

void fixture(unsigned divider = 1, unsigned lanes = 4) {
    assert(!maps);
    regs.fill(0);
    drop = failPage = writes = dpReads = phyReads = 0;
    reg(cc + 0x3000) = 0x80000000;
    for (unsigned offset : {0x20bc, 0x20a4, 0x2090, 0x2094, 0x207c, 0x200c}) reg(cc + offset) = 1;
    reg(phy + 0x178) = 1;
    reg(phy + 0x158) = divider;
    reg(hw) = 0x10020000;
    reg(tx) = 0x01800001;
    reg(tx + 8) = 0x4147 | ((lanes - 1) << 4);
    reg(tx + 0x40) = 1;
    reg(tx + 0x44) = 0x80000c0a;
    reg(tx + 0x200) = 0x40;
    reg(tx + 0x204) = 4;
    reg(tx + 0x210) = 0x1080;
    reg(tx + 0x228) = 0x20000;
    reg(tx + 0x22c) = 0x10003;
    reg(tx + 0x294) = 0x005a0000;
    original = regs;
}
} // namespace peer

using IOLock = std::mutex;
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *lock) { delete lock; }
void IOLockLock(IOLock *lock) { lock->lock(); }
void IOLockUnlock(IOLock *lock) { lock->unlock(); }
constexpr unsigned kIOMapAnywhere = 1, kIOMapInhibitCache = 2;
struct IOMemoryMap {
    unsigned page;
    unsigned getLength() const { return 0x4000; }
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(&peer::reg(page)); }
    void release() { assert(peer::maps); --peer::maps; delete this; }
};
void OSSafeReleaseNULL(IOMemoryMap *&p) {
    if (p) p->release();
    p = nullptr;
}
struct IODeviceMemory {
    unsigned page;
    static IODeviceMemory *withRange(unsigned address, unsigned bytes) {
        assert(bytes == 0x4000);
        assert(address == peer::base || address == 0x0aec0000 || address == peer::cc);
        return new IODeviceMemory{address};
    }
    IOMemoryMap *map(unsigned options) {
        assert(options == (kIOMapAnywhere | kIOMapInhibitCache));
        if (page == peer::failPage) return nullptr;
        ++peer::maps;
        return new IOMemoryMap{page};
    }
    void release() { delete this; }
};

uint32_t testRead(volatile uint32_t *p) {
    using namespace peer;
    unsigned addr = base + 4 * (p - regs.data());
    if (addr < phy) {
        assert(addr == hw || (addr >= tx && addr <= tx + 0x2ac));
        ++dpReads;
    } else if (addr < cc) {
        assert(addr == phy + 0x158 || addr == phy + 0x178);
        ++phyReads;
    }
    return *p;
}

void testWrite(volatile uint32_t *p, uint32_t value) {
    using namespace peer;
    unsigned off = base + 4 * (p - regs.data()) - tx;
    assert(std::find(std::begin(allowed), std::end(allowed), off) != std::end(allowed));
    assert(off == 0x200 || !(reg(tx + 0x200) & 1));
    ++writes;
    if (off != drop) *p = value;
}

#define RADXA_Q8B_DP_AUDIO_TEST
#include "../package/RadxaQ8BDpAudio.cpp"

static void rejected(int error) {
    assert(radxa_q8b_dp_audio_start() == -error);
    radxa_q8b_dp_audio_stop();
    assert(!peer::writes && !peer::maps);
}

int main() {
    using namespace peer;
    char row[128];
    radxa_q8b_dp_audio_stop();
    radxa_q8b_dp_audio_status(nullptr, 0);
    char small[] = "abc";
    radxa_q8b_dp_audio_status(small, 0);
    assert(!strcmp(small, "abc"));
    radxa_q8b_dp_audio_status(small, 2);
    assert(small[0] == 'd' && small[1] == 0 && small[2] == 'c');

    fixture();
    std::thread opener([] { assert(radxa_q8b_dp_audio_start() == 0); });
    assert(radxa_q8b_dp_audio_start() == 0);
    opener.join();
    assert(writes == 15 && maps == 3);
    // Independent packed header vectors, including parity on ISRC HB3 = 0x5a.
    assert(reg(tx + 0x240) == 0xce020000 && reg(tx + 0x244) == 0x67010000);
    assert(reg(tx + 0x230) == 0x67010000 && reg(tx + 0x234) == 0x33443517);
    assert(reg(tx + 0x2a8) == 0x84840000 && reg(tx + 0x2ac) == 0x3344d71b);
    assert(reg(tx + 0x278) == 0xd8050000 && reg(tx + 0x27c) == 0x00004b0f);
    assert(reg(tx + 0x290) == 0x71060000 && reg(tx + 0x294) == 0x3c5a4b0f);
    reg(tx + 0x204) = 0x55;
    radxa_q8b_dp_audio_status(row, sizeof(row));
    assert(!strcmp(row, "dp=10020000/0/1/0 clk=ff/1/540/4 rb=1800001/1/41/55/80004120/120066/10000/80000c05"));
    puts(row);
    reg(tx + 0x228) |= 0x40000;
    reg(tx + 0x44) ^= 0x80000000;
    reg(tx + 0x200) |= 0x80;
    radxa_q8b_dp_audio_stop();
    assert(reg(tx + 0x228) == 0x60000 && reg(tx + 0x44) == 0xc0a && reg(tx + 0x200) == 0xc0);
    assert(!maps);

    constexpr unsigned dividers[] = {5, 3, 1, 0};
    for (unsigned i = 0; i < 4; ++i) {
        for (unsigned lanes : {1, 2, 4}) {
            fixture(dividers[i], lanes);
            assert(radxa_q8b_dp_audio_start() == 0);
            assert(reg(tx + 0x210) == 0x80004100 + 16 * i);
            assert((reg(tx + 0x44) & 31) == (lanes == 1 ? 14u : lanes == 2 ? 8u : 5u));
            radxa_q8b_dp_audio_stop();
            radxa_q8b_dp_audio_stop();
            assert(!maps && regs == original);
        }
    }

    for (unsigned page : {cc, base, 0x0aec0000u}) {
        fixture();
        failPage = page;
        rejected(ENOMEM);
    }
    for (unsigned off : {0x3000, 0x20bc, 0x20a4, 0x2090, 0x2094, 0x207c, 0x200c}) {
        fixture();
        reg(cc + off) = off == 0x3000 ? 0 : 0x80000001;
        rejected(EAGAIN);
        assert(!dpReads && !phyReads);
    }
    fixture();
    reg(phy + 0x178) = 0;
    rejected(EAGAIN);
    assert(!dpReads);
    fixture();
    reg(hw) = ~0u;
    rejected(ENODEV);
    for (unsigned ctrl : {0, 3, 0x101}) {
        fixture();
        reg(tx) = ctrl;
        rejected(ENXIO);
    }
    fixture();
    reg(tx + 0x40) = 0;
    rejected(ENXIO);
    fixture(2);
    rejected(EINVAL);
    fixture(1, 3);
    rejected(EINVAL);
    fixture();
    reg(tx + 0x200) |= 1;
    rejected(EBUSY);

    for (unsigned offset : allowed) {
        fixture();
        drop = offset;
        assert(radxa_q8b_dp_audio_start() == -EIO);
        assert(!maps && regs == original);
        radxa_q8b_dp_audio_status(row, sizeof(row));
        char prefix[48];
        snprintf(prefix, sizeof(prefix), "dp=10020000/%d/0/%x ", -EIO, offset);
        assert(strncmp(row, prefix, strlen(prefix)) == 0);
    }
    fixture();
    assert(radxa_q8b_dp_audio_start() == 0);
    drop = 0x200;
    assert(radxa_q8b_dp_audio_stop() == -EIO);
    radxa_q8b_dp_audio_status(row, sizeof(row));
    assert(maps == 3 && strstr(row, "/2/200 clk="));
    assert(radxa_q8b_dp_audio_start() == -EBUSY);
    drop = 0;
    reg(cc + 0x2090) = 0x80000000;
    unsigned reads = dpReads;
    assert(radxa_q8b_dp_audio_stop() == -EAGAIN);
    radxa_q8b_dp_audio_status(row, sizeof(row));
    assert(dpReads == reads && maps == 3);
    assert(strstr(row, "clk=77/0/0/0 rb=0/0/0/0/0/0/0/0"));
    reg(cc + 0x2090) = 1;
    assert(!radxa_q8b_dp_audio_stop());
    assert(!maps && regs == original);
    radxa_q8b_dp_audio_status(row, sizeof(row));
    assert(strstr(row, "dp=10020000/0/0/0 "));
    puts("PASS DP2 MMIO, 12 link modes, SDP parity, clock guards, 15 write faults and stop retries");
}
