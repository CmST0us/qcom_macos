// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO peer for the three DP packetizers, including 16 KiB page bias.
#include <algorithm>
#include <array>
#include <cassert>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

namespace peer {
constexpr unsigned base = 0x0ae98000, phy = 0x0aec2000, cc = 0x0af00000;
constexpr unsigned hw = 0x0ae9a000, tx = 0x0ae9a400;
constexpr unsigned dp0 = 0x0ae90000, dp1 = 0x0ae98000;
constexpr unsigned phy0 = 0x088ed000, phy1 = 0x08905000;
constexpr std::array<unsigned, 6> pages = {dp0, base, 0x088ec000, 0x08904000, 0x0aec0000, cc};
constexpr unsigned pageWords = 0x4000 / 4;
std::array<uint32_t, pages.size() * pageWords> regs, original;
unsigned maps, failPage, writes, drop, dpReads, phyReads;
constexpr unsigned allowed[] = {0x228, 0x22c, 0x240, 0x244, 0x230, 0x234, 0x2a8, 0x2ac,
                                0x278, 0x27c, 0x290, 0x294, 0x210, 0x044, 0x200};
uint32_t &reg(unsigned addr) {
    const auto page = std::find(pages.begin(), pages.end(), addr & ~0x3fffu);
    assert(page != pages.end() && !(addr & 3));
    return regs[(page - pages.begin()) * pageWords + (addr & 0x3fff) / 4];
}

unsigned address(volatile uint32_t *p) {
    const unsigned word = unsigned(p - regs.data());
    return pages.at(word / pageWords) + 4 * (word % pageWords);
}

void stream(unsigned hw, unsigned phy, unsigned divider, unsigned lanes) {
    const unsigned tx = hw + 0x400;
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
}

void fixture(unsigned divider = 1, unsigned lanes = 4) {
    assert(!maps);
    regs.fill(0);
    drop = failPage = writes = dpReads = phyReads = 0;
    reg(cc + 0x3000) = 0x80000000;
    for (unsigned offset : {0x20bc, 0x200c, 0x20a4, 0x2090, 0x2094, 0x207c,
                            0x206c, 0x205c, 0x2060, 0x2070, 0x20a0, 0x2084, 0x2088, 0x2078})
        reg(cc + offset) = 1;
    stream(hw, phy, divider, lanes);
    stream(dp0, phy0, 3, 2);
    stream(dp1, phy1, 0, 4);
    original = regs;
}
} // namespace peer

using IOLock = std::mutex;
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *lock) { delete lock; }
void IOLockLock(IOLock *lock) { lock->lock(); }
void IOLockUnlock(IOLock *lock) { lock->unlock(); }
std::condition_variable_any portStopped;
constexpr unsigned THREAD_UNINT = 0;
void IOLockSleep(IOLock *lock, void *, unsigned) { portStopped.wait(*lock); }
void IOLockWakeup(IOLock *, void *, bool) { portStopped.notify_all(); }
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
        assert(std::find(peer::pages.begin(), peer::pages.end(), address) != peer::pages.end());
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
    const unsigned addr = address(p);
    if (addr >= cc) return *p;
    for (unsigned controller : {dp0, dp1, hw}) {
        if (addr == controller || (addr >= controller + 0x400 && addr <= controller + 0x6ac)) {
            ++dpReads;
            return *p;
        }
    }
    for (unsigned pll : {phy0, phy1, phy}) {
        if (addr == pll + 0x158 || addr == pll + 0x178) {
            ++phyReads;
            return *p;
        }
    }
    assert(false);
    return *p;
}

void testWrite(volatile uint32_t *p, uint32_t value) {
    using namespace peer;
    const unsigned addr = address(p);
    const unsigned tx = (addr < dp1 ? dp0 : addr < hw ? dp1 : hw) + 0x400;
    const unsigned off = addr - tx;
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

static void checksum(uint8_t *block) {
    block[127] = 0;
    for (unsigned i = 0; i < 127; ++i) block[127] -= block[i];
}

static void sinkCapabilities() {
    uint8_t edid[384] = {0, 255, 255, 255, 255, 255, 255, 0};
    edid[126] = 2;
    checksum(edid);
    uint8_t *cta = edid + 256;
    cta[0] = 2;
    cta[1] = 3;
    cta[2] = 4;
    checksum(cta);
    assert(!radxa_q8b_dp_audio_supported(nullptr, 0));
    assert(!radxa_q8b_dp_audio_supported(edid, sizeof edid));
    cta[3] = 0x40;
    checksum(cta);
    assert(radxa_q8b_dp_audio_supported(edid, sizeof edid));
    assert(!radxa_q8b_dp_audio_supported(edid, 383));
    cta[3] = 0;
    cta[2] = 11;
    cta[4] = 0x26;
    cta[5] = 0x15; // AC-3, followed by a stereo PCM SAD.
    cta[6] = 4;
    cta[7] = 1;
    cta[8] = 0x09;
    cta[9] = 4;
    cta[10] = 1;
    checksum(cta);
    assert(radxa_q8b_dp_audio_supported(edid, sizeof edid));
    for (unsigned i : {8, 9, 10}) {
        uint8_t saved = cta[i];
        cta[i] = 0;
        checksum(cta);
        assert(!radxa_q8b_dp_audio_supported(edid, sizeof edid));
        cta[i] = saved;
    }
    cta[2] = 10; // SAD crosses the detailed timing boundary.
    checksum(cta);
    assert(!radxa_q8b_dp_audio_supported(edid, sizeof edid));
    cta[2] = 11; // Bad CTA checksum.
    assert(!radxa_q8b_dp_audio_supported(edid, sizeof edid));
    checksum(cta);
    edid[126] = 1;
    checksum(edid);
    assert(!radxa_q8b_dp_audio_supported(edid, sizeof edid));
}

static void hotplug() {
    using namespace peer;
    fixture();
    radxa_q8b_dp_audio_link(2, false);
    radxa_q8b_dp_audio_link(3, true);
    assert(!radxa_q8b_dp_audio_connection(3));
    assert(radxa_q8b_dp_audio_start_port(3, 1) == -EINVAL);
    assert(radxa_q8b_dp_audio_stop_port(3) == -EINVAL);
    for (unsigned i : {0, 1}) {
        assert(radxa_q8b_dp_audio_start_port(i, 1) == -ENOTCONN);
        radxa_q8b_dp_audio_link(i, true);
        const unsigned connection = radxa_q8b_dp_audio_connection(i);
        radxa_q8b_dp_audio_link(i, true);
        assert(connection && connection == radxa_q8b_dp_audio_connection(i));
        const unsigned branch = i ? 0x2084 : 0x205c;
        reg(cc + branch) = 0;
        assert(radxa_q8b_dp_audio_start_port(i, connection) == -EAGAIN);
        assert(!dpReads && !phyReads && !writes && !maps);
        reg(cc + branch) = 1;
    }
    const unsigned first = radxa_q8b_dp_audio_connection(0);
    assert(!radxa_q8b_dp_audio_start());
    assert(!radxa_q8b_dp_audio_start_port(0, first));
    assert(!radxa_q8b_dp_audio_start_port(1, radxa_q8b_dp_audio_connection(1)));
    assert(maps == 9 && writes == 45);
    assert(reg(dp0 + 0x610) == 0x80004110 && (reg(dp0 + 0x444) & 31) == 8);
    assert(reg(dp1 + 0x610) == 0x80004130 && (reg(dp1 + 0x444) & 31) == 5);
    assert(reg(hw + 0x610) == 0x80004120);

    // The display thread must not regain the clocks while LPASS is active.
    std::thread unplug([] { radxa_q8b_dp_audio_link(0, false); });
    while (radxa_q8b_dp_audio_connection(0)) std::this_thread::yield();
    assert(radxa_q8b_dp_audio_start_port(0, first) == -ENOTCONN);
    assert(!radxa_q8b_dp_audio_stop_port(0));
    unplug.join();
    assert(maps == 6 && reg(dp0 + 0x600) == 0x40);
    assert(reg(dp1 + 0x600) == 0x41 && reg(hw + 0x600) == 0x41);
    const unsigned reads = dpReads;
    char row[160];
    radxa_q8b_dp_audio_status_port(0, row, sizeof row);
    radxa_q8b_dp_audio_link(0, true);
    assert(radxa_q8b_dp_audio_start_port(0, first) == -ENOTCONN && dpReads == reads);
    assert(!radxa_q8b_dp_audio_start_port(0, radxa_q8b_dp_audio_connection(0)));
    assert(!radxa_q8b_dp_audio_stop_port(0));
    radxa_q8b_dp_audio_link(0, false);
    assert(!radxa_q8b_dp_audio_stop_port(1));
    radxa_q8b_dp_audio_link(1, false);
    assert(!radxa_q8b_dp_audio_stop());
    assert(!maps && regs == original);

    // A failed unwind cannot leak a saved header into the next attachment.
    fixture();
    radxa_q8b_dp_audio_link(1, true);
    assert(!radxa_q8b_dp_audio_start_port(1, radxa_q8b_dp_audio_connection(1)));
    reg(cc + 0x2088) = 0;
    assert(radxa_q8b_dp_audio_stop_port(1) == -EAGAIN);
    radxa_q8b_dp_audio_link(1, false);
    assert(!maps);
    fixture();
    reg(dp1 + 0x640) = 0x1234;
    radxa_q8b_dp_audio_link(1, true);
    assert(!radxa_q8b_dp_audio_start_port(1, radxa_q8b_dp_audio_connection(1)));
    assert(!radxa_q8b_dp_audio_stop_port(1));
    radxa_q8b_dp_audio_link(1, false);
    assert(!maps && reg(dp1 + 0x640) == 0x1234);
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
    sinkCapabilities();
    hotplug();
    puts("PASS DP0/1/2 coexistence, hotplug, EDID, 12 HDMI modes, SDP parity, clock guards and write faults");
}
