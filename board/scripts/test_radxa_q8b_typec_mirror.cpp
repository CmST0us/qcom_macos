// SPDX-License-Identifier: BSD-2-Clause-Patent
// Standalone C++17 host peer. Exercise the actual display owner, producer
// leases, independent INTF edges and CB4 page tables through the C entry points.
#include "../package/RadxaQ8BDpuIrq.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wreturn-type"
namespace panel {
#define main pipeTests
#include "test_radxa_q8b_dpu_pipe.cpp"
#undef main
}
#define main smmuTests
#define IOSleep smmuSleep
#include "test_radxa_q8b_dpu_smmu.cpp"
#undef IOSleep
#undef main
#pragma GCC diagnostic pop

using IOReturn = int;
using addr64_t = uint64_t;
constexpr int kIOReturnSuccess = 0;
constexpr unsigned kIOMapReadOnly = 4, kIOMapCopybackCache = 8;
constexpr bool kOSBooleanFalse = false;
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)

class OSObject {
public:
    unsigned refs = 1;
    void retain() { assert(refs == 1); ++refs; }
    void release() { assert(refs == 2); --refs; }
};
class IOMemoryDescriptor : public OSObject {
public:
    uint64_t base;
    bool pinned = false;
    explicit IOMemoryDescriptor(uint64_t address) : base(address) {}
    size_t getLength() const { return 507 * PAGE_SIZE; }
    int prepare() { assert(!pinned); pinned = true; return 0; }
    int complete() { assert(pinned); pinned = false; return 0; }
    uint64_t getPhysicalSegment(uint64_t offset, size_t *length, unsigned flags) {
        assert(pinned && flags == kIOMemoryMapperNone && offset < getLength());
        *length = PAGE_SIZE;
        return base + offset * 2;
    }
    IOMemoryMap *map(unsigned) { assert(false); return nullptr; }
};
class IOService {
public:
    void setProperty(const char *, bool) {}
};
using IOLock = bool;
using IOSimpleLock = bool;
IOLock *IOLockAlloc() { static bool lock; return &lock; }
IOSimpleLock *IOSimpleLockAlloc() { static bool lock; return &lock; }
void IOLockFree(IOLock *) {}
void IOLockLock(IOLock *lock) { assert(!*lock); *lock = true; }
void IOLockUnlock(IOLock *lock) { assert(*lock); *lock = false; }
bool IOSimpleLockLockDisableInterrupt(IOSimpleLock *lock) { IOLockLock(lock); return true; }
void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *lock, bool) { IOLockUnlock(lock); }
void IOLog(const char *, ...) {}
void *IOMallocData(size_t size) { return std::malloc(size); }
void IOFreeData(void *memory, size_t) { std::free(memory); }
bool PE_parse_boot_argn(const char *key, unsigned *out, size_t) {
    if (!strcmp(key, "q8b-gpu")) *out = 4;
    else if (!strcmp(key, "q8b-dpu")) *out = 3;
    else return false;
    return true;
}

namespace {
struct Output {
    unsigned src, control, mixer, timing, mask, route, stage;
    uint32_t active = 0;
    bool frozen = false, stuckStop = false, stuckReset = false;
};
Output dp[] = {
    {0x25014, 0x16000, 0x45000, 0x35000, 0x800, 1, 0x01080000},
    {0x27014, 0x17000, 0x46000, 0x39000, 0x1000, 0x10, 0x01400000}
};
uint32_t hdmi = gop;
unsigned mirrorWrites, dropped, ticks, stuckHalt;
bool masked = true;
void (*handler)(void *);
}

struct Window : panel::Peer {
    IOMemoryMap *mapping = nullptr;
    uint64_t base = 0;
    bool open(uint64_t address, unsigned bytes) {
        static IOMemoryMap m;
        base = address;
        mapping = &m;
        if (base == 0x0ae00000) return bytes == sizeof(words);
        return (base == 0x0ae68000 || base == 0x0aeb0000) && bytes == 0x4000;
    }
    void write(unsigned offset, uint32_t value) {
        if (base != 0x0ae00000) {
            assert(offset < 0x4000);
            if (base == 0x0ae68000) {
                assert(offset == 0x20e0 || offset == 0x30e0);
            } else if (offset == 0x200) {
                assert(!((reg(offset) ^ value) & ~0x22u));
                reg(0x204) = value & ~stuckHalt;
                if (reg(0x204) & 2) dp[0].active = 0;
                if (reg(0x204) & 32) dp[1].active = 0;
            } else {
                assert(!((reg(offset) ^ value) & ~0x00700070u));
            }
            reg(offset) = value;
            return;
        }
        if (offset == 0x1018) {
            assert(!(value & ~0x30000u));
            reg(0x1014) &= ~value;
            reg(0x10) = 0;
            return;
        }
        if (offset == 0x1010) {
            assert(value == 0 || value == 0x30000);
            reg(offset) = value;
            return;
        }
        if (offset == panel::src || offset == panel::ctlFlush) {
            if (offset == panel::src && value == gop) target = gop;
            panel::Peer::write(offset, value);
            return;
        }
        ++mirrorWrites;
        if (offset == dropped) return;
        if (offset == 0x12ac || offset == 0x12b4) {
            assert(!((reg(offset) ^ value) & ~0x100u));
            reg(offset) = value;
            return;
        }
        for (auto &out : dp) {
            const unsigned ctl = out.control, t = out.timing;
            if (offset == t + 4) {
                // SC8280XP INTF4 retains the firmware CONFIG readback.
                reg(offset) = 0x00800000;
                return;
            }
            if (offset == t && value == 1) {
                const unsigned lmMask = t == 0x35000 ? 0x40 : 0x80;
                assert(reg(ctl + 0x18) == (0x80020000 | lmMask | out.mask));
                assert(reg(ctl + 0x110) == out.route);
                reg(t + 0x26c) = 1;
            }
            if (offset == ctl + 0x30) {
                assert(value == 1 && !reg(t + 0x26c));
                reg(ctl + 0x18) = 0;
                value = out.stuckReset;
            }
            if (offset == ctl + 0x1c) {
                assert(!reg(t) && !reg(t + 0x26c) && !reg(ctl + 0xfc));
                reg(ctl + 0x18) = 0;
            }
            if (offset == ctl + 0x18 && reg(t)) {
                assert(value == out.mask && !reg(offset));
                assert(peer.walk(reg(out.src)));
            }
            if ((offset >= ctl && offset < ctl + 0x204) ||
                (offset >= t && offset < t + 0x280) ||
                (offset >= out.src - 0x14 && offset < out.src + 0x200) ||
                (offset >= out.mixer && offset < out.mixer + 0x320)) {
                reg(offset) = value;
                return;
            }
        }
        assert(false); // includes writes to HDMI, shared merge and unrelated IRQ sources
    }
};

uint64_t mach_absolute_time() { return uint64_t(ticks) * 1000000; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
extern "C" uint64_t native_adreno_now_us() { return uint64_t(ticks) * 1000; }
extern "C" void flush_dcache64(addr64_t, unsigned, int) { assert(false); }
void IOSleep(unsigned ms);
#define RADXA_Q8B_DPU_ASYNC_TEST
#include "../package/RadxaQ8BDpu.cpp"
#include <sys/wait.h>
#include <unistd.h>

namespace {
extern "C" { volatile uint32_t native_legacy_formats[10]; }
OSObject surfaces[2];
IOMemoryDescriptor memory[] = {IOMemoryDescriptor(0x210000000), IOMemoryDescriptor(0x220000000)};
unsigned leases[2], produced, wakes;

void mapped(uint32_t address) {
    if (!address) return;
    assert(peer.reg(cb) & 1);
    assert(peer.walk(address) && peer.walk(address + frame - page) && !peer.walk(address + frame));
    if (address == gop) return;
    assert(address == window || address == window + stride);
    const unsigned slot = (address - window) / stride;
    assert(leases[slot] && memory[slot].pinned);
    assert(peer.walk(address) == (memory[slot].base | attributes));
}

void scan(Output &out) {
    mapped(out.active);
    if (!mdss.reg(out.timing)) {
        if (out.stuckStop) return;
        mdss.reg(out.timing + 0x26c) = 0;
        out.active = 0;
        return;
    }
    if (out.frozen) return;
    ++mdss.reg(out.timing + 0xac);
    if (mdss.reg(out.control + 0x18) & out.mask) out.active = mdss.reg(out.src);
    mdss.reg(out.control + 0x18) = 0;
    mapped(out.active);
}

void primary() {
    ++mdss.reg(panel::count);
    mdss.reg(panel::ctlFlush) &= ~4u;
    hdmi = mdss.reg(panel::src);
    if (!masked) {
        mdss.reg(0x10) = 1;
        mdss.reg(0x1014) = 1u << 17;
        handler(nullptr);
    }
}

void post() {
    unsigned slot = produced & 1;
    mdss.target = window + slot * stride;
    assert(radxa_q8b_dpu_present(&surfaces[slot], &memory[slot], 7680, 0x42475241, 0, true) == 2);
    mapped(mdss.reg(panel::src));
}

void finish() {
    uint64_t confirmed = 0;
    assert(radxa_q8b_dpu_complete(&confirmed) == 1 && confirmed);
    radxa_q8b_dpu_retired();
    assert(!masked && !failure && !fallbacks && submitted == latched && pins == releases + 1);
    assert(radxa_q8b_dpu_vblank_active() && mdss.reg(0x1010) == 0x30000);
}

void checkOutput(unsigned index) {
    auto &out = dp[index];
    const unsigned ctl = out.control, t = out.timing;
    assert(mdss.reg(ctl + 0x14) == 0xf0000000 && mdss.reg(ctl + 0xfc) == 1u << index);
    assert(mdss.reg(ctl + 0xf4) == out.route && mdss.reg(ctl + 4 * index) == out.stage);
    assert(mdss.reg(out.mixer + 4) == 0x4380780 && mdss.reg(out.mixer + 0x24) == 0xff0000);
    assert(mdss.reg(out.src + 0x10) == 7680 && mdss.reg(out.src + 0x1c) == 0x237ff);
    assert(mdss.reg(t) && mdss.reg(t + 0x25c) == 0xf0000 + index);
    assert(mdss.reg(t + 4) == 0x00800000);
    assert(mdss.reg(t + 8) == 0x44c0016 && mdss.reg(t + 12) == 1237500);
    assert(mdss.reg(t + 0x14) == 5500 && mdss.reg(t + 0x1c) == 49640);
    assert(mdss.reg(t + 0x24) == 1237499 && mdss.reg(t + 0x34) == 1237639);
    assert(mdss.reg(t + 0x3c) == 0x044b008c && mdss.reg(t + 0x40) == 0x044b008c);
    assert(mdss.reg(t + 0x60) == 0x11 && mdss.reg(t + 0x90) == 0x213f);
    assert(out.active == mdss.reg(out.src));
    mapped(out.active);
}

// Exercise terminal cancellation in a copy of the running display owner.
// Keep HDMI advancing, but deny both independent proofs of DMA quiescence.
void unconfirmedStop() {
    const auto child = fork();
    assert(child >= 0);
    if (!child) {
        post();
        dp[1].stuckStop = true;
        stuckHalt = 32;
        assert(!radxa_q8b_typec_mirror(1, false));
        assert(!radxa_q8b_dpu_cancel(false));
        assert(uncertain && attached && masked && pins == releases + 2);
        mapped(window);
        mapped(window + stride);
        assert(dp[1].active && mirrors[1].owned());
        dp[1].stuckStop = false;
        stuckHalt = 0;
        assert(radxa_q8b_typec_mirror(1, false));
        // The cancelled family request never retired. Shutdown reports that
        // failure even when the second attempt successfully drains CB4.
        assert(!radxa_q8b_dpu_shutdown());
        assert(!attached && pins == releases && !leases[0] && !leases[1]);
        peer.checkRestored();
        _exit(0);
    }
    int result = 0;
    assert(waitpid(child, &result, 0) == child && WIFEXITED(result) && !WEXITSTATUS(result));
}
}

void IOSleep(unsigned ms) {
    assert(!irqLock || !*irqLock);
    for (unsigned i = 0; i < ms; ++i) {
        ++ticks;
        for (auto &out : dp) scan(out);
        if (ticks % 17 == 0) primary();
    }
}

extern "C" int armcpu_spi_attach(uint32_t id, bool edge, void (*callback)(void *), void *,
                                 uint32_t *config, uint64_t *) {
    assert(id == 115 && !edge);
    handler = callback;
    *config = 2;
    return 0;
}
extern "C" int armcpu_spi_mask(uint32_t id, bool mask) {
    assert(id == 115);
    masked = mask;
    return 0;
}
extern "C" int radxa_q8b_gpu_scan_reserve(const uint64_t *pages, unsigned count, QcomMacosScanTicket *ticket) {
    const unsigned slot = produced & 1;
    assert(!leases[slot] && memory[slot].pinned && pages[0] == memory[slot].base && count == 2025);
    leases[slot] = ++produced;
    *ticket = {42, produced, produced + 2, produced + 2, qcom_macos_scan_fingerprint(pages, count), 0, 0};
    return 0;
}
extern "C" void radxa_q8b_gpu_scan_release(const QcomMacosScanTicket *ticket) {
    const unsigned slot = (ticket->serial - 1) & 1;
    const uint32_t old = window + slot * stride;
    assert(leases[slot] == ticket->serial && !memory[slot].pinned && hdmi != old);
    for (auto &out : dp) assert(out.active != old);
    if (peer.reg(cb) & 1) assert(!peer.walk(old));
    leases[slot] = 0;
}

int main() {
    assert(!radxa_q8b_typec_mirror(0, true) && radxa_q8b_typec_mirror(0, false));
    peer.reset();
    IOService service;
    radxa_q8b_dpu_init(&service);
    assert(sheng_dpu_vblank_register([](void *) { ++wakes; }, &wakes) == 0);
    assert(!radxa_q8b_typec_mirror(2, true) && !radxa_q8b_typec_mirror(2, false));
    for (auto &out : dp) mdss.reg(out.timing + 0x25c) = 0xf000f;
    mdss.reg(0x3b0b0) = 1050; // attach in the final two milliseconds of HDMI
    vbif.reg(0x550) = 0x88118811;
    for (unsigned busy : {0x190fc, 0x190f4, 0x19000, 0x160ec, 0x25070, 0x35000, 0x4f004}) {
        mdss.reg(busy) = 1;
        assert(!radxa_q8b_typec_mirror(0, true) && !mirrorWrites);
        mdss.reg(busy) = 0;
    }
    dropped = 0x35008;
    assert(!radxa_q8b_typec_mirror(0, true) && !mirrors[0].owned());
    dropped = 0;
    assert(radxa_q8b_typec_mirror(0, true));
    assert(dp[0].active == gop && !pins && !mdss.writes);
    const unsigned before = mirrorWrites;
    assert(radxa_q8b_typec_mirror(0, true) && mirrorWrites == before);
    post();
    assert(radxa_q8b_typec_mirror(1, true)); // join after arm, before HDMI completion
    assert(dp[1].active == window && pins == 1);
    primary();
    finish();
    checkOutput(0);
    checkOutput(1);
    assert(vbif.reg(0x550) == 0x88318831);
    mdss.reg(0x350ac) = UINT32_MAX;
    post();
    scan(dp[0]);
    primary();
    assert(dp[1].active == window && dp[0].active == window + stride);
    finish(); // the late DP1 edge must precede CB4 unmap
    assert(dp[1].active == hdmi && !peer.walk(window));

    // Display idle is a normal blank swap. Both mirrors must release the GPU
    // buffer, keep scanning the GOP and accept the next swap without hotplug.
    for (unsigned blank = 0; blank < 2; ++blank) {
        assert(radxa_q8b_dpu_present(nullptr, nullptr, 0, 0, 0, false) == 0);
        assert(hdmi == gop && dp[0].active == gop && dp[1].active == gop);
        assert(!front && !failure && !masked && !leases[0] && !leases[1]);
        assert(pins == releases && attached && radxa_q8b_dpu_vblank_active());
    }
    post();
    primary();
    finish();
    assert(dp[0].active == window && dp[1].active == window && hdmi == window);
    post();
    primary();
    finish();
    assert(dp[0].active == hdmi && dp[1].active == hdmi);

    post();
    dp[0].stuckStop = true;
    assert(!radxa_q8b_typec_mirror(0, false));
    assert(vbif.reg(0x200) == 2 && vbif.reg(0x204) == 2);
    mapped(window);
    mapped(window + stride);
    primary();
    finish();
    assert(!peer.walk(window + stride) && !dp[0].active && dp[1].active == hdmi);
    dp[0].stuckStop = false;
    assert(radxa_q8b_typec_mirror(0, false) && radxa_q8b_typec_mirror(0, false));
    assert(!vbif.reg(0x200) && !vbif.reg(0x204));
    checkOutput(1);
    assert(!dp[0].active && vbif.reg(0x550) == 0x88318811);

    const auto otherBank = peer.reg(s2cr(7));
    peer.reg(s2cr(7)) = 4;
    assert(!radxa_q8b_typec_mirror(0, true)); // foreign CB4 owner
    peer.reg(s2cr(7)) = otherBank;
    dropped = 0x25014;
    assert(!radxa_q8b_typec_mirror(0, true) && !dp[0].active);
    dropped = 0;
    assert(radxa_q8b_typec_mirror(0, true));
    dp[0].frozen = true;
    post();
    primary();
    finish(); // blank only the stalled output
    assert(!dp[0].active && dp[1].active == hdmi && !mirrors[0].owned());
    dp[0].frozen = false;
    stuckHalt = 32;
    assert(!radxa_q8b_typec_mirror(1, false));
    assert(vbif.reg(0x200) == 32 && !vbif.reg(0x204));
    stuckHalt = 0;
    dp[1].stuckReset = true;
    assert(!radxa_q8b_typec_mirror(1, false));
    dp[1].stuckReset = false;
    assert(radxa_q8b_typec_mirror(1, false));
    assert(vbif.reg(0x550) == 0x88118811);
    assert(radxa_q8b_typec_mirror(1, true) && radxa_q8b_typec_mirror(0, true));
    unconfirmedStop();
    assert(radxa_q8b_dpu_shutdown());
    assert(!dp[0].active && !dp[1].active && !leases[0] && !leases[1]);
    assert(hdmi == gop && masked && pins == releases && vbif.reg(0x550) == 0x88118811);
    assert(!vbif.reg(0x200) && !mdss.reg(0x12ac) && !mdss.reg(0x12b4));
    assert(radxa_q8b_typec_mirror(0, false) && !radxa_q8b_typec_mirror(1, true));
    peer.checkRestored();
    puts("PASS Q8B mirror dual SST, independent edges, CB4 leases, hotplug and shutdown");
}
