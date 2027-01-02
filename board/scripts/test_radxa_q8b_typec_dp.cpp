// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host peer for the production controller, PHY, AUX FIFO and hotplug entry points.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include "../package/RadxaQ8BDpu.h"
#include "../package/RadxaQ8BTypeCDp.h"

namespace peer {
constexpr unsigned gcc = 0x100000, cc = 0xaf00000;
constexpr unsigned dp[] = {0xae90000, 0xae98000}, phy[] = {0x88eb000, 0x8903000};
constexpr unsigned gates[][4] = {{0x206c, 0x205c, 0x2060, 0x2070},
                                 {0x20a0, 0x2084, 0x2088, 0x2078}};
constexpr unsigned roots[][3] = {{0x2238, 0x21a4, 0x21d8}, {0x22d0, 0x2268, 0x2250}};
uint32_t gccMem[0xc0000 / 4], ccMem[0x4000 / 4], tx[2][0x4000 / 4], qmp[2][0x8000 / 4];
struct Range { unsigned base, bytes; uint32_t *data; };
const Range ranges[] = {
    {gcc, sizeof(gccMem), gccMem}, {cc, sizeof(ccMem), ccMem},
    {dp[0], sizeof(tx[0]), tx[0]}, {dp[1], sizeof(tx[1]), tx[1]},
    {phy[0] - 0x3000, sizeof(qmp[0]), qmp[0]}, {phy[1] - 0x3000, sizeof(qmp[1]), qmp[1]}
};
unsigned maps, failMap, writes, stuckClock;

uint32_t &reg(unsigned addr) {
    for (const auto &r : ranges)
        if (addr >= r.base && addr - r.base < r.bytes) return r.data[(addr - r.base) / 4];
    assert(false);
    return gccMem[0];
}

struct Monitor {
    uint8_t dpcd[0x2300], edid[384], command[20], reply[16];
    unsigned used, cursor, offset, segment, requests, trainings, eqPattern, changes;
    unsigned defers, mirrorOn, mirrorOff, activePairs;
    bool badIndex, timeout, refuseMirror, refuseStop, failFour, failVideo, noAlignment;
    bool mirrored, linkReset, stallFirstStatus;
};
Monitor sinks[2];

void checksum(uint8_t *block) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 127; ++i) sum += block[i];
    block[127] = uint8_t(0 - sum);
}

void monitor(unsigned i, bool reversed, unsigned allocation) {
    Monitor &s = sinks[i];
    s = {};
    s.activePairs = allocation == 4 ? 3 : (reversed ? 1 : 2);
    s.dpcd[0] = 0x14;
    s.dpcd[1] = 0x1e;
    s.dpcd[2] = 0xc4;
    s.dpcd[3] = 0x80;
    s.dpcd[6] = 1;
    s.dpcd[0x200] = 1;
    s.dpcd[0x600] = 0xa2;
    memset(s.edid + 1, 255, 6);
    s.edid[18] = 1;
    s.edid[19] = 4;
    s.edid[20] = 0xa5;
    s.edid[126] = 1;
    checksum(s.edid);
    const uint8_t cta[] = {2, 3, 10, 0, 0x41, 0x90, 0x23, 9, 4, 1};
    memcpy(s.edid + 128, cta, sizeof(cta));
    checksum(s.edid + 128);
    const unsigned usb = i ? 0x10000 : 0xf000;
    reg(gcc + usb + 4) = 0x80000000;
    reg(gcc + usb + 0x54) = reg(gcc + usb + 0x58) = 1;
    reg(gcc + (i ? 0x8c010 : 0x8c02c)) = 1;
    for (unsigned offset : gates[i]) reg(cc + offset) = 0x80000000;
    reg(dp[i]) = 0x10020000;
    reg(phy[i]) = allocation == 4 ? 2 : 3;
    reg(phy[i] + 8) = 1;
    reg(phy[i] + 0x10) = reversed ? 3 : 2;
    reg(phy[i] + 0x2178) = 1;
    reg(phy[i] + 0x2140) = 3;
    reg(phy[i] + 0x22dc) = 3;
}

void fixture() {
    assert(!maps);
    assert(!radxa_q8b_typec_dp_audio_capable(0) && !radxa_q8b_typec_dp_audio_capable(1));
    writes = failMap = stuckClock = 0;
    for (const auto &r : ranges) memset(r.data, 0, r.bytes);
    reg(gcc + 0x27004) = reg(gcc + 0x27028) = 1;
    reg(cc + 0x3000) = 0x80000000;
    reg(cc + 0x20bc) = reg(cc + 0x200c) = 1;
    monitor(0, false, 2);
    monitor(1, true, 4);
}

void train(Monitor &s, unsigned address) {
    unsigned lanes = s.dpcd[0x101] & 31;
    if (address == 0x102) {
        unsigned pattern = s.dpcd[0x102];
        if (pattern == 0x21) {
            ++s.trainings;
            memset(s.dpcd + 0x202, 0, 6);
        } else if (pattern) {
            assert(pattern == 7 || pattern == 0x22 || pattern == 0x23);
            s.eqPattern = pattern;
            s.dpcd[0x202] = s.dpcd[0x203] = 0x77;
            s.dpcd[0x204] = s.noAlignment ? 0 : 1;
        }
    }
    if (address != 0x103 || s.dpcd[0x102] != 0x21) return;
    assert(lanes == 1 || lanes == 2 || lanes == 4);
    for (unsigned i = 1; i < lanes; ++i) assert(s.dpcd[0x103 + i] == s.dpcd[0x103]);
    const unsigned last = lanes - 1;
    if (s.failFour && lanes == 4) {
        s.dpcd[0x207] = 0x30;
    } else if (!s.dpcd[0x103]) {
        // Only the last lane requests swing 1 / pre-emphasis 1.
        s.dpcd[0x206 + last / 2] = uint8_t(5u << (4 * (last % 2)));
    } else {
        assert(s.dpcd[0x103] == 9);
        ++s.changes;
        s.dpcd[0x202] = s.dpcd[0x203] = 0x11;
    }
}

void issue(unsigned i, unsigned control) {
    Monitor &s = sinks[i];
    auto &event = reg(dp[i] + 0x20);
    assert(!event && s.used >= 4);
    const bool read = s.command[0] & 16;
    unsigned addr = ((s.command[0] & 15u) << 16) | (s.command[1] << 8) | s.command[2];
    unsigned count = s.command[3] + 1;
    assert(count <= 16 && s.used == (read ? 4 : 4 + count));
    ++s.requests;
    if (s.timeout) return;
    if (addr == 0x202 && s.stallFirstStatus) {
        s.stallFirstStatus = false;
        event = 1 << 9;
        return;
    }
    if (s.defers) {
        --s.defers;
        event = 1 << 12;
        return;
    }
    if (control & 0x100) {
        assert(control == (read ? 0x700u : 0xf00u));
        if (read) {
            assert(addr == 0x50 && count == 16);
            unsigned start = s.segment * 256 + s.offset;
            assert(start + count <= sizeof(s.edid));
            memcpy(s.reply, s.edid + start, count);
            s.segment = 0;
            s.offset = 0;
        } else {
            assert(count == 1 && (addr == 0x50 || addr == 0x30));
            if (addr == 0x50) s.offset = s.command[4];
            else s.segment = s.command[4];
        }
    } else {
        assert(control == 0x200 && addr + count <= sizeof(s.dpcd));
        if (read) memcpy(s.reply, s.dpcd + addr, count);
        else if (addr == 0x201) s.dpcd[addr] &= ~s.command[4];
        else {
            memcpy(s.dpcd + addr, s.command + 4, count);
            train(s, addr);
        }
    }
    event = 8;
}

void access(unsigned i, unsigned off) {
    assert(off < 0x1400 && (reg(cc + gates[i][0]) & 1));
    if (off >= 0x400) {
        assert((reg(cc + gates[i][1]) & reg(cc + gates[i][2]) & 1) != 0);
        assert(reg(phy[i] + 0x2178) == 1);
    }
    if (off >= 0x1000) assert(reg(cc + gates[i][3]) & 1);
}

void writeClock(unsigned offset, uint32_t value) {
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned branch : gates[i]) {
            if (branch != offset) continue;
            if (offset != stuckClock)
                reg(cc + offset) = value & 1 ? 1 : 0x80000000;
            return;
        }
        for (unsigned root : roots[i]) {
            if (offset < root || offset > root + 16) continue;
            reg(cc + offset) = offset == root ? value & ~1u : value;
            return;
        }
    }
    assert(false); // shared MDSS, DP2 and other branches
}
} // namespace peer

using IOLock = std::mutex;
IOLock *IOLockAlloc() { return new IOLock; }
void IOLockFree(IOLock *gate) { delete gate; }
void IOLockLock(IOLock *gate) { gate->lock(); }
void IOLockUnlock(IOLock *gate) { gate->unlock(); }
void IOLog(const char *, ...) {}
void IOSleep(unsigned) {}
void IODelay(unsigned) {}
struct RadxaQ8BPcieWindow {
    struct Mapping {
        void release() { assert(peer::maps); --peer::maps; delete this; }
    };
    Mapping *mapping;
    unsigned base;

    bool open(unsigned addr, unsigned length) {
        const unsigned page = addr & ~0x3fffu;
        if (page == peer::failMap) return false;
        for (const auto &r : peer::ranges) {
            if (page != r.base) continue;
            assert(addr - page + length <= r.bytes);
            if (addr == peer::dp[0] || addr == peer::dp[1]) assert(length == 0x1400);
            base = addr;
            mapping = new Mapping;
            ++peer::maps;
            return true;
        }
        assert(false);
        return false;
    }
    uint32_t read(unsigned offset) const;
    void write(unsigned offset, uint32_t value);
};

uint32_t RadxaQ8BPcieWindow::read(unsigned offset) const {
    using namespace peer;
    const unsigned addr = base + offset;
    for (unsigned i = 0; i < 2; ++i) {
        const unsigned off = addr - dp[i];
        if (off >= 0x4000) continue;
        access(i, off);
        if (off != 0x234) break;
        Monitor &s = sinks[i];
        if (!s.cursor++) return 0;
        unsigned index = s.cursor - 2;
        assert(index < 16);
        return ((index + unsigned(s.badIndex)) << 16) | (s.reply[index] << 8);
    }
    return reg(addr);
}

void RadxaQ8BPcieWindow::write(unsigned offset, uint32_t value) {
    using namespace peer;
    const unsigned addr = base + offset;
    ++writes;
    if (addr >= cc && addr < cc + 0x4000) return writeClock(addr - cc, value);
    for (unsigned i = 0; i < 2; ++i) {
        Monitor &s = sinks[i];
        unsigned off = addr - phy[i];
        if (off < 0x4000) {
            const unsigned field = off & 0x1ff;
            const bool shared = field == 0x0c || field == 0x14 || field == 0x48 ||
                                field == 0x4c || field == 0x50;
            if (off >= 0x400 && off < 0x600) assert(shared || (s.activePairs & 1));
            else if (off >= 0xa00 && off < 0xc00) assert(shared || (s.activePairs & 2));
            else assert(off >= 0x2000 && off < 0x2300);
            reg(addr) = value;
            return;
        }
        off = addr - dp[i];
        if (off >= 0x4000) continue;
        access(i, off);
        if (off == 0x20 || off == 0x24) {
            assert(!(value & (off == 0x20 ? 0x24924920u : 0x924u)));
            reg(addr) &= ~(value >> 1);
        } else if (off == 0x234) {
            if (value & 1) {
                assert(value == 0x80000001);
                s.cursor = 0;
            } else {
                if (value >> 31) s.used = 0;
                assert(s.used < sizeof(s.command));
                s.command[s.used++] = uint8_t(value >> 8);
            }
        } else {
            reg(addr) = value;
            if (off == 0x238 && (value & 0x200)) issue(i, value);
            // A MAINLINK reset alone leaves the old video state latched.
            if (off == 0x400 && (value & 2)) {
                s.linkReset = false;
                reg(dp[i] + 0x440) = 1;
            }
            if (off == 0x10 && (value & 1) && (reg(dp[i] + 0x400) & 1)) {
                assert(reg(cc + gates[i][1]) & reg(cc + gates[i][2]) & 1);
                s.linkReset = true;
            }
            if (off == 0x404) {
                if (!s.linkReset) return;
                if (value == 0x100) reg(dp[i] + 0x24) |= 8;
                if (value == 0x80) reg(dp[i] + 0x440) = s.failVideo ? 0 : 1;
                else reg(dp[i] + 0x440) = value << 3;
            }
        }
        return;
    }
    assert(false); // includes all GCC writes
}

extern "C" bool radxa_q8b_typec_mirror(unsigned index, bool enable) {
    using namespace peer;
    assert(index < 2 && !radxa_q8b_typec_dp_audio_capable(index));
    Monitor &s = sinks[index];
    for (unsigned gate : gates[index]) assert(reg(cc + gate) & 1);
    assert(reg(phy[index] + 0x2178) == 1);
    if (enable) {
        assert(reg(dp[index] + 0x440) & 1);
        ++s.mirrorOn;
        assert(!s.mirrored && !s.dpcd[0x102]);
        assert(reg(dp[index] + 0x404) == 0x80 && (reg(dp[index] + 0x1014) & 16));
        s.mirrored = true;
        return !s.refuseMirror;
    }
    ++s.mirrorOff;
    if (s.refuseStop) return false;
    s.mirrored = false;
    return true;
}

#define RADXA_Q8B_TYPEC_DP_TEST
#include "../package/RadxaQ8BTypeCDp.cpp"

namespace {
using namespace peer;

int plug(unsigned index = 0, bool irq = false) {
    return radxa_q8b_typec_dp_update(index, index == 1, index ? 4 : 2, true, irq);
}
int unplug(unsigned index = 0) {
    return radxa_q8b_typec_dp_update(index, false, 0, false, false);
}
void idle(unsigned index) {
    assert(!sinks[index].mirrored && !radxa_q8b_typec_dp_audio_capable(index));
    for (unsigned gate : gates[index]) assert(!(reg(cc + gate) & 1));
    assert(reg(phy[index] + 0x2218) == 2);
    assert(!(reg(dp[index] + 0x400) & 1) && reg(dp[index] + 0x230) == 0);
}

void simultaneous() {
    fixture();
    Monitor &a = sinks[0], &b = sinks[1];
    a.defers = 2;
    a.stallFirstStatus = true;
    b.edid[135] = 0x11; // compressed audio only
    checksum(b.edid + 128);
    assert(!plug() && !plug(1) && maps == 8);
    assert(a.trainings == 1 && b.trainings == 1 && a.changes && b.changes);
    assert(a.eqPattern == 7 && b.eqPattern == 7);
    assert(!a.stallFirstStatus && a.linkReset && b.linkReset);
    assert(reg(phy[0] + 0x448) == 0x15 && reg(phy[0] + 0xa48) == 0x3f);
    assert(reg(phy[0] + 0x450) == 10 && reg(phy[0] + 0xa50) == 10);
    assert(a.dpcd[0x600] == 0xa1 && a.dpcd[0x100] == 10 && a.dpcd[0x101] == 0x82);
    assert(b.dpcd[0x100] == 6 && b.dpcd[0x101] == 0x84);
    assert(reg(phy[0] + 0xa14) == 0x3e && reg(phy[0] + 0xa0c) == 0x2e);
    assert(reg(phy[1] + 0x221c) == 0x4c && reg(phy[1] + 0x2218) == 0x7d);
    assert(reg(cc + 0x21a8) == 0x101 && reg(cc + 0x226c) == 0x201);
    assert(reg(cc + 0x21dc) == 0x2201 && reg(cc + 0x2254) == 0x2401);
    assert(reg(cc + 0x21e0) == 11 && reg(cc + 0x21e4) == 0xff42);
    assert(reg(cc + 0x225c) == 0xff92);
    assert(reg(dp[0] + 0x44c) == 39 && reg(dp[0] + 0x430) == 0x000f0021);
    assert(reg(dp[1] + 0x44c) == 31 && reg(dp[1] + 0x430) == 0x000f0016);
    assert(reg(dp[0] + 0x410) * 20 == reg(dp[0] + 0x418) * 11);
    assert(reg(dp[1] + 0x410) * 12 == reg(dp[1] + 0x418) * 11);
    assert(reg(dp[1] + 0x41c) == (1125u << 16 | 2200));
    assert(reg(dp[1] + 0x424) == (5u << 16 | 44));
    assert(radxa_q8b_typec_dp_audio_capable(0) && !radxa_q8b_typec_dp_audio_capable(1));
    unsigned requests = a.requests;
    assert(!plug() && requests == a.requests);
    a.dpcd[0x201] = 0x42;
    assert(!plug(0, true) && a.dpcd[0x201] == 0x40 && a.dpcd[0x260] == 2);
    assert(a.mirrorOn == 1);
    a.dpcd[0x202] = 0x17;
    assert(!plug(0, true) && a.mirrorOn == 2 && a.mirrorOff == 1);
    a.edid[137] = 4; // new downstream panel advertises only 24-bit PCM
    checksum(a.edid + 128);
    a.dpcd[0x204] |= 0x40;
    assert(!plug(0, true) && a.mirrorOn == 3 && !radxa_q8b_typec_dp_audio_capable(0));
    assert(!radxa_q8b_typec_dp_update(0, false, 2, false, false));
    idle(0);
    assert(b.mirrored && maps == 4 && !unplug() && !unplug(1));
    idle(1);
}

void edidAndBranch() {
    fixture();
    Monitor &s = sinks[0];
    s.dpcd[5] = s.dpcd[0x21] = s.dpcd[0x111] = 1;
    s.edid[126] = 2;
    checksum(s.edid);
    memcpy(s.edid + 256, s.edid + 128, 128);
    memset(s.edid + 128, 0, 128);
    s.edid[128] = 0xf0;
    checksum(s.edid + 128);
    s.edid[259] = 0x40;
    s.edid[264] = 2; // 44.1 kHz only, but Basic Audio also present
    checksum(s.edid + 256);
    assert(!plug() && !s.dpcd[0x111] && radxa_q8b_typec_dp_audio_capable(0));
    s.dpcd[0x200] = 0;
    assert(plug(0, true) == -ENXIO);
    idle(0);
    s.dpcd[0x200] = 1;
    s.edid[259] = 0;
    checksum(s.edid + 256);
    assert(!plug() && !radxa_q8b_typec_dp_audio_capable(0) && !unplug());
    s.edid[258] = 5; // SVD overruns data block collection
    checksum(s.edid + 256);
    assert(plug() == -ENOTSUP);
    idle(0);

    fixture();
    constexpr uint8_t dtd[] = {2, 0x3a, 0x80, 0x18, 0x71, 0x38, 0x2d, 0x40,
                               0x58, 0x2c, 0x45, 0, 0, 0, 0, 0, 0, 0x1e};
    memcpy(s.edid + 54, dtd, sizeof(dtd));
    checksum(s.edid);
    s.edid[133] = 4; // mode only in the base block, audio only in the extension
    checksum(s.edid + 128);
    assert(!plug() && radxa_q8b_typec_dp_audio_capable(0) && !unplug());
    ++s.edid[133]; // bad extension checksum, retain known base timing only
    assert(!plug() && !radxa_q8b_typec_dp_audio_capable(0) && !unplug());
    ++s.edid[62]; // wrong front porch
    checksum(s.edid);
    assert(plug() == -ENOTSUP);
    s.edid[38] = 0xd1;
    s.edid[39] = 0xc0;
    checksum(s.edid);
    assert(!plug() && reg(dp[0] + 0x424) == 0x8005802c && !unplug());
    ++s.edid[126];
    assert(plug() == -EBADMSG);
    idle(0);
}

void training() {
    fixture();
    Monitor &s = sinks[1];
    s.failFour = true;
    s.dpcd[3] = 0;
    assert(!plug(1) && s.trainings == 2 && s.eqPattern == 0x23);
    assert(s.dpcd[0x101] == 0x82 && reg(phy[1] + 0x2218) == 0x6d);
    assert(reg(phy[1] + 0x448) == 0x3f && reg(phy[1] + 0xa48) == 0x15);
    assert(!unplug(1));

    fixture();
    monitor(0, true, 2);
    Monitor &a = sinks[0];
    a.dpcd[14] = 0x80;
    a.dpcd[0x2200] = 0x14;
    a.dpcd[0x2201] = 20;
    a.dpcd[0x2202] = 1;
    a.dpcd[0x2206] = 1;
    assert(!radxa_q8b_typec_dp_update(0, true, 2, true, false));
    assert(a.eqPattern == 0x22 && a.dpcd[0x100] == 20 && a.dpcd[0x101] == 1);
    assert(reg(phy[0] + 0x414) == 0x39 && reg(phy[0] + 0x40c) == 0x2e);
    assert(reg(dp[0] + 0x410) * 40 == reg(dp[0] + 0x418) * 11);
    assert(!unplug());
    fixture();
    a.dpcd[1] = 6;
    assert(plug() == -ENOTSUP && !a.trainings);
    a.dpcd[1] = 10;
    a.noAlignment = true;
    assert(plug() == -ENOLINK && !a.dpcd[0x102] && !a.mirrorOn);
    idle(0);
}

void recovery() {
    fixture();
    assert(!unplug() && !radxa_q8b_typec_dp_audio_capable(2));
    assert(radxa_q8b_typec_dp_update(2, false, 2, true, false) == -EINVAL);
    assert(radxa_q8b_typec_dp_update(0, false, 3, true, false) == -EINVAL);
    failMap = phy[0] - 0x3000;
    assert(plug() == -ENOMEM && !maps);
    failMap = 0;
    reg(gcc + 0xf058) = 0;
    assert(plug() == -EAGAIN && !maps);
    reg(gcc + 0xf058) = 1;
    assert(radxa_q8b_typec_dp_update(0, true, 2, true, false) == -EAGAIN);
    reg(cc + 0x205c) = 1;
    assert(plug() == -EBUSY && !writes && !maps);
    fixture();
    Monitor &s = sinks[0];
    s.timeout = true;
    assert(plug() == -ETIMEDOUT && !s.mirrorOn && !maps);
    s.timeout = false;
    s.badIndex = true;
    assert(plug() == -EIO && !maps);
    s.badIndex = false;
    reg(phy[0] + 0x2178) = 0;
    assert(plug() == -ETIMEDOUT && !maps);
    reg(phy[0] + 0x2178) = 1;
    s.refuseMirror = true;
    assert(plug() == -EAGAIN && !s.mirrored && !maps);
    s.refuseMirror = false;
    s.failVideo = true;
    assert(plug() == -ETIMEDOUT && !maps);
    s.failVideo = false;
    assert(!plug());
    s.refuseStop = true;
    assert(unplug() == -EBUSY && maps == 4 && s.mirrored && !radxa_q8b_typec_dp_audio_capable(0));
    s.refuseStop = false;
    stuckClock = 0x2070;
    assert(unplug() == -EIO && !s.mirrored && maps == 4);
    stuckClock = 0;
    assert(!unplug() && !maps);
    idle(0);
    assert(!plug());
    reg(gcc + 0xf004) = 0;
    reg(cc + 0x206c) = 0x80000000;
    reg(cc + 0x2070) = 0x80000000;
    assert(unplug() == -EAGAIN && maps == 4 && !radxa_q8b_typec_dp_audio_capable(0));
    reg(gcc + 0xf004) = 0x80000000;
    assert(!unplug() && !maps);
    assert(!plug());
    reg(phy[0] + 0x2178) = 0; // loss of PLL lock forbids LINK reads on the way out
    assert(unplug() == -EAGAIN && s.mirrored && maps == 4);
    reg(phy[0] + 0x2178) = 1;
    assert(!unplug() && !maps);
}
} // namespace

int main() {
    simultaneous();
    edidAndBranch();
    training();
    recovery();
    assert(!peer::maps);
    puts("Q8B DP0/1 AUX, EDID audio/video, SST, IRQ and recovery passed");
}
