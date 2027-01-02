// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B MDSS0 DP0/1 -> USB-C, DP2 -> CH7218A. Register layout and packet
// formats from Linux v7.0 msm/dp/{dp_reg.h,dp_audio.c,dp_utils.c}.
#include "RadxaQ8BDpAudio.h"
#include <stdint.h>
#include <sys/errno.h>
#ifndef RADXA_Q8B_DP_AUDIO_TEST
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/thread.h>
#endif

namespace {
constexpr unsigned pageBytes = 0x4000;
constexpr unsigned dispBase = 0x0af00000, link = 0x400;

// sc8280xp.dtsi and dispcc-sc8280xp.c, MDSS0 only. The two USB43DP PHYs
// use qmp_combo_offsets_v5.dp_serdes (+0x2000). Their
// HSCLK_SEL table is qmp_v4_dp_serdes_tbl_{rbr,hbr,hbr2,hbr3} in
// phy-qcom-qmp-combo.c. DP2 has the separate phy-qcom-edp.c PLL.
struct Layout {
    unsigned controller, serdes, aux, linkClock, linkInterface, pixel;
};
constexpr Layout layouts[] = {
    {0x0ae90000, 0x088eb000 + 0x2000, 0x206c, 0x205c, 0x2060, 0x2070},
    {0x0ae98000, 0x08903000 + 0x2000, 0x20a0, 0x2084, 0x2088, 0x2078},
    {0x0ae9a000, 0x0aec2000,          0x20a4, 0x2090, 0x2094, 0x207c}
};
static_assert(sizeof layouts / sizeof *layouts == RADXA_Q8B_DP_OUTPUTS);

struct Window {
    IOMemoryMap *mapping;
    volatile uint32_t *words;

    bool open(unsigned base) {
        unsigned bias = base % pageBytes;
        IODeviceMemory *range = IODeviceMemory::withRange(base - bias, pageBytes);
        if (!range) return false;
        mapping = range->map(kIOMapAnywhere | kIOMapInhibitCache);
        range->release();
        if (!mapping || mapping->getLength() != pageBytes || !mapping->getVirtualAddress())
            return false;
        words = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress() + bias);
        return true;
    }

    void close() {
        words = nullptr;
        OSSafeReleaseNULL(mapping);
    }

    uint32_t read(unsigned offset) const {
#ifdef RADXA_Q8B_DP_AUDIO_TEST
        return testRead(words + offset / 4);
#else
        uint32_t value = words[offset / 4];
        asm volatile("dsb sy" ::: "memory");
        return value;
#endif
    }

    void write(unsigned offset, uint32_t value) {
#ifdef RADXA_Q8B_DP_AUDIO_TEST
        testWrite(words + offset / 4, value);
#else
        words[offset / 4] = value;
        asm volatile("dsb sy" ::: "memory");
#endif
    }
};

IOLock *audioGate;

// The board service is resident. Publish one mutex even on concurrent first opens.
IOLock *audioLock() {
    IOLock *lock = __atomic_load_n(&audioGate, __ATOMIC_ACQUIRE);
    if (lock) return lock;
    IOLock *created = IOLockAlloc();
    if (!created) return nullptr;
    if (__atomic_compare_exchange_n(&audioGate, &lock, created, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return created;
    IOLockFree(created);
    return lock;
}

constexpr unsigned levels = 0x044, audioCfg = 0x200, audioStatus = 0x204, acr = 0x210;
constexpr unsigned sdp = 0x228, sdp2 = 0x22c, isrcHigh = 0x294;
constexpr uint32_t audioPackets = (1u << 20) | (1u << 6) | (1u << 5) | (1u << 2) | (1u << 1);

// Each header byte occupies the low byte of a halfword. The high byte is
// its linear DP parity code, expressed here by the eight single-bit images.
constexpr uint32_t encoded(uint8_t byte) {
    constexpr uint8_t parity[] = {0x67, 0xce, 0xbf, 0x5d, 0x23, 0x46, 0x8c, 0x3b};
    uint32_t result = byte;
    for (unsigned i = 0; i < 8; ++i)
        if (byte & (1u << i)) result ^= uint32_t(parity[i]) << 8;
    return result;
}

constexpr uint32_t pair(uint8_t lo, uint8_t hi) {
    return encoded(lo) | (encoded(hi) << 16);
}

// This table is the entire LINK write set. The stream HB3 and InfoFrame
// payload come from LPASS (SDP_CFG2[1:0] = 0). ACR tracks its sample clock.
struct Field {
    unsigned reg;
    uint32_t value;
    uint32_t mask = ~0u;
    uint32_t saved = 0;
};
constexpr Field packetFields[] = {
    {sdp, audioPackets, audioPackets}, {sdp2, 0, 3},
    {0x240, pair(0, 2)},    {0x244, pair(0, 1)},       // stereo
    {0x230, pair(0, 1)},    {0x234, pair(0x17, 0x44)}, // timestamp
    {0x2a8, pair(0, 0x84)}, {0x2ac, pair(0x1b, 0x44)}, // InfoFrame
    {0x278, pair(0, 5)},    {0x27c, pair(0x0f, 0)},    // copy management
    {0x290, pair(0, 6)},    {isrcHigh, 0},             // preserve ISRC HB3
    {acr, 0}, {levels, 0, 0x1f}, {audioCfg, 1, 1}
};
struct Sample {
    uint32_t version, clocks, hs, mhz, lanes, ctrl, ready;
    uint32_t targetAcr;
    uint32_t cfg, status, recovery, packets, sources, thresholds;
};

struct Packetizer {
    Window disp, dp, pll;
    const Layout *layout;
    Field fields[sizeof packetFields / sizeof *packetFields];
    Sample last;
    unsigned connection, serial;
    unsigned applied, failedReg;
    bool running;
    int result;

    bool clocksOn(Sample &s) const;
    void readAudio(Sample &s) const;
    int inspect(Sample &s) const;
    bool matches(const Field &f, uint32_t value);
    bool update(const Field &f, uint32_t current, uint32_t value);
    int restore();
    int start(const Layout &hw);
    void closeIfIdle();
};
Packetizer outputs[RADXA_Q8B_DP_OUTPUTS] = {};

// Read-only check. An unclocked access to LINK or the PHY can hang the NoC.
bool Packetizer::clocksOn(Sample &s) const {
    s.clocks = 0;
    uint32_t power = disp.read(0x3000);
    if (power == ~0u || !(power & (1u << 31))) return false;
    s.clocks = 1;
    const unsigned branches[] = {0x20bc, layout->aux, layout->linkClock, layout->linkInterface,
                                 layout->pixel, 0x200c};
    unsigned bit = 2;
    for (unsigned offset : branches) {
        uint32_t cbcr = disp.read(offset);
        bool on = !(cbcr & (1u << 31)) || (cbcr & 0x70000000) == 0x20000000;
        if ((cbcr & 1) && on) s.clocks |= bit;
        bit <<= 1;
    }
    if (s.clocks != bit - 1) return false;
    uint32_t ready = pll.read(0x178); // QSERDES v4/v5 COM_C_READY_STATUS
    if (ready == ~0u || !(ready & 1)) return false;
    s.clocks |= bit;
    return true;
}

void Packetizer::readAudio(Sample &s) const {
    s.cfg = dp.read(link + audioCfg);
    s.status = dp.read(link + audioStatus);
    s.recovery = dp.read(link + acr);
    s.packets = dp.read(link + sdp);
    s.sources = dp.read(link + sdp2);
    s.thresholds = dp.read(link + levels);
}

// Use the running PHY's divider and controller lane count. The DTS lists
// capabilities only. No AUX transaction or write to the video state machine.
int Packetizer::inspect(Sample &s) const {
    if (!clocksOn(s)) return -EAGAIN;
    s.version = dp.read(0);
    if ((s.version >> 28) != 1) return -ENODEV;
    s.ctrl = dp.read(link);
    s.ready = dp.read(link + 0x40);
    // Linux msm/dp/dp_reg.h, DP_MAINLINK_CTRL_MST_ACTIVE.
    constexpr unsigned enabled = 1, reset = 2, mst = 1u << 8;
    if ((s.ctrl & (enabled | reset | mst)) != enabled || !(s.ready & 1) || s.ready == ~0u)
        return -ENXIO;
    uint32_t config = dp.read(link + 8);
    s.lanes = ((config >> 4) & 3) + 1;
    s.hs = pll.read(0x158);
    readAudio(s);
    if (config == ~0u || s.lanes == 3) return -EINVAL;
    struct Rate { unsigned divider, mhz, select; };
    constexpr Rate rates[] = {{5, 162, 0}, {3, 270, 1}, {1, 540, 2}, {0, 810, 3}};
    for (const Rate &rate : rates) {
        if ((s.hs & 15) != rate.divider) continue;
        s.mhz = rate.mhz;
        s.targetAcr = (1u << 31) | (1u << 14) | (1u << 8) | (rate.select << 4);
        return 0;
    }
    return -EINVAL;
}

bool Packetizer::matches(const Field &f, uint32_t value) {
    if (((dp.read(link + f.reg) ^ value) & f.mask) == 0) return true;
    failedReg = f.reg;
    return false;
}

bool Packetizer::update(const Field &f, uint32_t current, uint32_t value) {
    uint32_t next = (current & ~f.mask) | (value & f.mask);
    if (current == next) return true;
    dp.write(link + f.reg, next);
    return matches(f, next);
}

// Disable first. If a write sticks, retain the mapping and undo position
// for a later stop. Never restore packet headers under a running engine.
int Packetizer::restore() {
    running = false;
    if (!clocksOn(last)) return -EAGAIN;
    while (applied) {
        const Field &f = fields[applied - 1];
        if (!update(f, dp.read(link + f.reg), f.saved)) {
            readAudio(last);
            return -EIO;
        }
        --applied;
    }
    readAudio(last);
    return 0;
}

int Packetizer::start(const Layout &hw) {
    if (applied && !running) return -EBUSY;
    failedReg = 0;
    if (!running) {
        last = {};
        layout = &hw;
        if (!disp.open(dispBase) || !dp.open(hw.controller) || !pll.open(hw.serdes)) return -ENOMEM;
    }
    Sample now = {};
    int rc = inspect(now);
    if (running) {
        if (rc) return rc;
        if (now.mhz != last.mhz || now.lanes != last.lanes) return -EBUSY;
        for (const Field &f : fields)
            if (!matches(f, f.value)) return -EIO;
        return 0;
    }
    last = now;
    if (rc) return rc;
    if (last.cfg & 1) return -EBUSY;
    for (const Field &setting : packetFields) {
        Field &f = fields[applied];
        f = setting;
        f.saved = dp.read(link + f.reg);
        if (f.reg == isrcHigh) f.value = pair(0x0f, uint8_t(f.saved >> 16));
        if (f.reg == acr) f.value = last.targetAcr;
        if (f.reg == levels) f.value = last.lanes == 4 ? 5 : last.lanes == 2 ? 8 : 14;
        ++applied;
        if (!update(f, f.saved, f.value)) {
            restore();
            return -EIO;
        }
    }
    running = true;
    readAudio(last);
    return 0;
}

void Packetizer::closeIfIdle() {
    if (applied) return;
    pll.close();
    dp.close();
    disp.close();
}

// CTA-861 Basic Audio or an explicit LPCM SAD for the format this card
// actually sends. See Linux drm_edid.c and snd_hdmi_eld_update_pcm_info().
bool validBlock(const uint8_t *block) {
    uint8_t sum = 0;
    for (unsigned i = 0; i < 128; ++i) sum += block[i];
    return sum == 0;
}

bool supportsPcm(const uint8_t *cta) {
    if (cta[0] != 2 || cta[1] < 2 || !validBlock(cta)) return false;
    const unsigned end = cta[2];
    if (end && (end < 4 || end > 127)) return false;
    if (cta[3] & 0x40) return true;
    if (cta[1] < 3) return false;
    for (unsigned pos = 4; pos < end;) {
        const uint8_t header = cta[pos++];
        const unsigned bytes = header & 31;
        if (bytes > end - pos) return false;
        if ((header >> 5) == 1 && bytes % 3 == 0) {
            for (unsigned i = pos; i < pos + bytes; i += 3) {
                const uint8_t *sad = cta + i;
                if ((sad[0] >> 3) == 1 && (sad[0] & 7) >= 1 &&
                    (sad[1] & 4) && (sad[2] & 1)) return true;
            }
        }
        pos += bytes;
    }
    return false;
}
} // namespace

extern "C" bool radxa_q8b_dp_audio_supported(const uint8_t *edid, unsigned bytes) {
    constexpr uint8_t header[] = {0, 255, 255, 255, 255, 255, 255, 0};
    if (!edid || bytes < 256 || !validBlock(edid)) return false;
    for (unsigned i = 0; i < sizeof header; ++i)
        if (edid[i] != header[i]) return false;
    for (unsigned i = 1; i <= edid[126] && i < bytes / 128; ++i)
        if (supportsPcm(edid + i * 128)) return true;
    return false;
}

extern "C" unsigned radxa_q8b_dp_audio_connection(unsigned index) {
    if (index == RADXA_Q8B_DP_HDMI) return 1; // Firmware-owned, checked at each start.
    if (index >= RADXA_Q8B_DP_OUTPUTS) return 0;
    return __atomic_load_n(&outputs[index].connection, __ATOMIC_ACQUIRE);
}

extern "C" void radxa_q8b_dp_audio_link(unsigned index, bool active) {
    if (index >= RADXA_Q8B_DP_HDMI) return;
    IOLock *lock = audioLock();
    if (!lock) return;
    Packetizer &out = outputs[index];
    IOLockLock(lock);
    if (active) {
        if (!radxa_q8b_dp_audio_connection(index)) {
            if (++out.serial == 0) ++out.serial;
            __atomic_store_n(&out.connection, out.serial, __ATOMIC_RELEASE);
        }
    } else {
        // Revoke future starts first. The worker retires writes and stops
        // LPASS before waking us. Sleep releases the gate for all three ports.
        __atomic_store_n(&out.connection, 0u, __ATOMIC_RELEASE);
        while (out.running) IOLockSleep(lock, &out, THREAD_UNINT);
        if (out.applied) {
            // Last restore opportunity before the display owner cuts clocks.
            // An old snapshot must never be written into a retrained link.
            out.result = out.restore();
            out.applied = 0;
            out.closeIfIdle();
        }
    }
    IOLockUnlock(lock);
}

extern "C" int radxa_q8b_dp_audio_start_port(unsigned index, unsigned connection) {
    if (index >= RADXA_Q8B_DP_OUTPUTS) return -EINVAL;
    IOLock *lock = audioLock();
    if (!lock) return -ENOMEM;
    IOLockLock(lock);
    int rc = -ENOTCONN;
    if (connection && connection == radxa_q8b_dp_audio_connection(index)) {
        Packetizer &out = outputs[index];
        rc = out.start(layouts[index]);
        out.result = rc;
        out.closeIfIdle();
    }
    IOLockUnlock(lock);
    return rc;
}

extern "C" int radxa_q8b_dp_audio_stop_port(unsigned index) {
    if (index >= RADXA_Q8B_DP_OUTPUTS) return -EINVAL;
    IOLock *lock = __atomic_load_n(&audioGate, __ATOMIC_ACQUIRE);
    if (!lock) return 0;
    IOLockLock(lock);
    Packetizer &out = outputs[index];
    int rc = 0;
    if (out.applied) {
        out.failedReg = 0;
        rc = out.restore();
        out.result = rc;
        out.closeIfIdle();
        IOLockWakeup(lock, &out, false);
    }
    IOLockUnlock(lock);
    return rc;
}

extern "C" void radxa_q8b_dp_audio_status_port(unsigned index, char *row, unsigned cap) {
    if (!row || !cap || index >= RADXA_Q8B_DP_OUTPUTS) return;
    IOLock *lock = __atomic_load_n(&audioGate, __ATOMIC_ACQUIRE);
    Sample s = {};
    unsigned state = 0, fault = 0;
    int rc = 0;
    if (lock) {
        IOLockLock(lock);
        const Packetizer &out = outputs[index];
        state = out.running ? 1 : out.applied ? 2 : 0;
        rc = out.result;
        fault = out.failedReg;
        if (out.applied && radxa_q8b_dp_audio_connection(index)) {
            int live = out.inspect(s);
            if (!rc) rc = live;
        } else {
            s = out.last;
        }
        IOLockUnlock(lock);
    }
    snprintf(row, cap, "dp=%x/%d/%u/%x clk=%x/%x/%u/%u rb=%x/%x/%x/%x/%x/%x/%x/%x",
             s.version, rc, state, fault, s.clocks, s.hs, s.mhz, s.lanes, s.ctrl, s.ready,
             s.cfg, s.status, s.recovery, s.packets, s.sources, s.thresholds);
}

extern "C" int radxa_q8b_dp_audio_start(void) {
    return radxa_q8b_dp_audio_start_port(RADXA_Q8B_DP_HDMI, radxa_q8b_dp_audio_connection(RADXA_Q8B_DP_HDMI));
}

extern "C" int radxa_q8b_dp_audio_stop(void) {
    return radxa_q8b_dp_audio_stop_port(RADXA_Q8B_DP_HDMI);
}

extern "C" void radxa_q8b_dp_audio_status(char *row, unsigned cap) {
    radxa_q8b_dp_audio_status_port(RADXA_Q8B_DP_HDMI, row, cap);
}
