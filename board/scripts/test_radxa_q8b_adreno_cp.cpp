// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host peer for the patched NativeAdrenoRing, NativeAdrenoPreempt, AdrenoPM4
// and RadxaQ8BAdrenoCp. Use the driver's tests/XnuMemoryFixture.h IOKit shims.
#include "../package/RadxaQ8BAdrenoCp.h"
#include "NativeAdrenoGpuContext.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <memory>

namespace {
enum class Scenario {
    Good, BadImage, WrongVersion, MissingView, GxOff, Busy, TrustedRegion,
    StaleAhb, BadRing, LostDoorbell, InitStall, FrozenClock, DeniedZap, SecureStall,
    MissingFence, FutureFence, WrongScratch, Overwrite, Fault
};

// Exercise the full WC copy in an offline build. An optional input runs the
// same checks with the project's separately supplied a660_sqe.fw.
uint32_t image[43292 / 4] = {0, 0x016dc112, 0x12345678, 0x76543210};

struct Peer {
    RadxaQ8BAdrenoCp cp;
    uint32_t gpu[0x40000 / 4]{};
    uint32_t gmu[0x34000 / 4]{};
    alignas(16384) uint32_t code[GpuSqeBytes / 4]{};
    alignas(16384) uint32_t ring[GpuRingBytes / 4]{};
    alignas(16384) uint32_t mem[GpuPageBytes / 4]{};
    alignas(16384) uint32_t ib[GpuPageBytes / 4]{};
    alignas(16384) uint32_t scratch[GpuPageBytes / 4]{};
    Scenario scenario;
    unsigned packets = 0, previous = 0, zapCalls = 0;
    uint64_t time = 0;
    static Peer *active;

    explicit Peer(Scenario s) : scenario(s) {
        active = this;
        cp.gpu = gpu;
        cp.gmu = gmu;
        cp.cpu[0] = code;
        cp.cpu[1] = ring;
        cp.cpu[2] = mem;
        cp.cpu[3] = ib;
        cp.cpu[4] = scratch;
        cp.sqe = reinterpret_cast<const uint8_t *>(image);
        cp.sqeBytes = sizeof(image);
        cp.clock = {this, tick, nullptr};
        cp.point = point;
        cp.loadZap = zap;
        gpu[0xf400] = 0x26120345;
        mem[1] = 1; // a stale fence must be cleared before the CP starts
        if (s == Scenario::BadImage) cp.sqeBytes = GpuSqeBytes + 8;
        if (s == Scenario::WrongVersion) cp.sqe = reinterpret_cast<uint8_t *>(code);
        if (s == Scenario::MissingView) cp.cpu[4] = nullptr;
        if (s == Scenario::GxOff) gmu[0x1f8d0 - 0x1a800] = 1u << 7;
        if (s == Scenario::Busy) gpu[0x807] = 42;
        if (s == Scenario::TrustedRegion) gpu[0xf802] = 4096;
        if (s == Scenario::StaleAhb) gmu[0x23b13 - 0x1a800] = 1;
    }

    static void point(unsigned stage) {
        assert(stage > active->previous && stage >= 60 && stage <= 89);
        active->previous = stage;
        if (stage == 65 && active->scenario == Scenario::BadRing) active->gpu[0x800] = 0;
        if (stage == 66 && active->scenario == Scenario::LostDoorbell)
            active->gmu[0x23b13 - 0x1a800] = 1;
    }

    static bool zap() {
        assert(active->cp.stage == 68 && active->packets == 1);
        assert(active->gpu[0x806] == 9 && active->gpu[0x807] == 9);
        assert(active->mem[1] == 0 && active->zapCalls == 0);
        ++active->zapCalls;
        return active->scenario != Scenario::DeniedZap;
    }

    static uint64_t tick(void *cookie) {
        auto &p = *static_cast<Peer *>(cookie);
        if (p.scenario == Scenario::FrozenClock) return 0;
        p.time += 50000;
        if (p.gpu[0x806] != p.gpu[0x807]) p.consume();
        return p.time;
    }

    void consume() {
        const uint32_t *words = ring + gpu[0x806];
        const uint32_t count = gpu[0x807] - gpu[0x806];
        assert(gpu[0x808] == 1 && gpu[0x830] == 0x100000 && gpu[0x831] == 0);
        assert(gpu[0x800] == 0x200000 && gpu[0x802] == 0x0800020c);
        assert(gpu[0x804] == 0x300000 && gpu[0x805] == 0);
        if (packets == 0) {
            assert(!std::memcmp(code, image + 1, sizeof(image) - 4));
            assert(gpu[0x841] == 0x28801 && gpu[0xe3c] == 0x90 && gpu[0x844] == 0x6e);
            assert(gpu[0x9e00] == 0x00800200 && gpu[0x1f] == 0x404fffff);
            assert(gpu[0x84f] == 0xb && gpu[0x862] == 0x801c8e08);
            assert(gpu[0x872] == 0 && gpu[0x87f] == 0x80011c00);
            assert(gpu[0xae] == 0x8aa8aa82 && gmu[0x23b09 - 0x1a800] == 0x20200);
            assert(mem[1] == 0 && !zapCalls);
            const uint32_t init[] = {0x70c80008, 0x2f, 3, 0x20000000, 0, 0, 0, 0, 0};
            assert(count == 9 && !std::memcmp(words, init, sizeof(init)));
            if (scenario == Scenario::InitStall) return;
        } else if (packets == 1) {
            assert(zapCalls == 1 && scenario != Scenario::DeniedZap);
            assert(count == 2 && words[0] == 0x70e60001 && !words[1]);
            if (scenario == Scenario::SecureStall) return;
        } else {
            assert(packets == 2 || packets == 3);
            const bool indirect = packets == 3;
            const uint32_t value = indirect ? 0x0690c002 : 0x0690c001;
            const uint32_t write[] = {0x703d8003, 0x302000, 0, value, 0x70928000};
            if (indirect) {
                const uint32_t framed[] = {
                    0x70460001, 0x31, 0x70460001, 0x18, 0x70460001, 0x19,
                    0x70bf8003, 0x301000, 0, 5
                };
                assert(count == 17 && !std::memcmp(words, framed, sizeof(framed)));
                assert(!std::memcmp(ib, write, sizeof(write)));
            } else {
                assert(count == 12 && !std::memcmp(words, write, sizeof(write)));
            }
            const uint32_t seq = packets - 1;
            const uint32_t fence[] = {0x48088501, seq, 0x70460004, 0x80000004, 0x300004, 0, seq};
            assert(!std::memcmp(words + count - 7, fence, sizeof(fence)));
            assert(scratch[0] == ~value && mem[1] == seq - 1);
            if (scenario != Scenario::WrongScratch) scratch[0] = value;
            if (scenario == Scenario::Overwrite && indirect) scratch[1] = value;
            if (scenario != Scenario::MissingFence) mem[1] = scenario == Scenario::FutureFence ? seq + 1 : seq;
            if (scenario == Scenario::Fault) gpu[0x823] = 1u << 4;
        }
        ++packets;
        gpu[0x806] = gpu[0x807];
    }
};
Peer *Peer::active = nullptr;

void run(Scenario scenario, unsigned stage, IOReturn error) {
    auto p = std::make_unique<Peer>(scenario);
    auto &cp = p->cp;
    assert(cp.start() == (scenario == Scenario::Good));
    assert(cp.stage == stage && cp.error == error);
    assert(p->gpu[0xf400] == 0x26120345);
    assert(!cp.start());
    if (stage < 68) assert(p->zapCalls == 0);
    if (stage <= 61) assert(p->gpu[0x808] == 0 && p->code[0] == 0);
    if (scenario == Scenario::Busy) assert(p->gpu[0x807] == 42);
    if (scenario == Scenario::TrustedRegion) assert(p->gpu[0xf802] == 4096);
    if (scenario == Scenario::BadRing) assert(p->gpu[0x808] == 0);
    if (scenario == Scenario::DeniedZap) assert(p->gpu[0x807] == 9 && !cp.ring.submissions());
    if (stage >= 65 && scenario != Scenario::Good) {
        assert(cp.ring.poisoned());
        const uint32_t nop = 0x70108000;
        uint32_t fence = 0;
        assert(cp.ring.submit(&nop, 1, &fence) == kIOReturnNotReady && !fence);
    }
    if (scenario != Scenario::Good) return;
    assert(p->packets == 4 && cp.fence == 2 && cp.seen == 2 && cp.scratch == 0x0690c002);
    assert(cp.rptr == 40 && cp.wptr == 40 && cp.ring.completedFence() == 2);
    assert(!cp.ring.outstanding() && !cp.ring.preemption());
    assert(cp.ring.setPreempt(1, 2, 3) == kIOReturnUnsupported);
    uint32_t bv[5] = {1, 2, 3, 4, 5};
    assert(cp.ring.bvProgressState(bv) == kIOReturnSuccess);
    for (uint32_t word : bv) assert(!word);

    // Context changes after a CPU TTBR0 switch must retain A6xx framing,
    // including across wrap. A CP-driven table switch must fail closed.
    cp.ring.setTimeline(true);
    const uint32_t nop = 0x70108000;
    for (uint32_t i = 3; i <= 620; ++i) {
        const auto start = cp.ring.writePointer();
        cp.ring.useContext(i);
        uint32_t issued = 0;
        assert(!cp.ring.submitFramed(&nop, 1, &issued) && issued == i);
        const uint32_t expected[] = {
            0x70460001, 0x31, 0x70460001, 0x18, 0x70460001, 0x19, nop,
            0x48088501, i, 0x70460004, 0x80000004, 0x300004, 0, i
        };
        for (unsigned j = 0; j < 14; ++j) assert(p->ring[(start + j) % 8192] == expected[j]);
        assert(p->gpu[0x807] == (start + 14) % 8192);
        p->gpu[0x806] = p->gpu[0x807];
        p->mem[1] = i;
        assert(cp.ring.wait(i, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
    }
    cp.ring.useTable(0x4000);
    uint32_t number = 0;
    assert(cp.ring.submitFramed(&nop, 1, &number) == kIOReturnUnsupported);
    assert(!number && cp.ring.lastSubmitted() == 620);
}
} // namespace

int main(int argc, char **argv) {
    if (argc == 2) {
        FILE *file = std::fopen(argv[1], "rb");
        assert(file && std::fread(image, 1, sizeof(image), file) == sizeof(image));
        assert(std::fgetc(file) == EOF && !std::ferror(file));
        std::fclose(file);
    }
    run(Scenario::Good, 89, kIOReturnSuccess);
    run(Scenario::BadImage, 60, kIOReturnBadArgument);
    run(Scenario::WrongVersion, 60, kIOReturnBadArgument);
    run(Scenario::MissingView, 60, kIOReturnBadArgument);
    run(Scenario::GxOff, 61, kIOReturnNotReady);
    run(Scenario::Busy, 61, kIOReturnBusy);
    run(Scenario::TrustedRegion, 61, kIOReturnBusy);
    run(Scenario::StaleAhb, 61, kIOReturnBusy);
    run(Scenario::BadRing, 65, kIOReturnIOError);
    run(Scenario::LostDoorbell, 66, kIOReturnIOError);
    run(Scenario::InitStall, 67, kIOReturnTimeout);
    run(Scenario::FrozenClock, 67, kIOReturnTimeout);
    run(Scenario::DeniedZap, 68, kIOReturnNotPermitted);
    run(Scenario::SecureStall, 70, kIOReturnTimeout);
    run(Scenario::MissingFence, 76, kIOReturnTimeout);
    run(Scenario::FutureFence, 76, kIOReturnIOError);
    run(Scenario::WrongScratch, 77, kIOReturnIOError);
    run(Scenario::Overwrite, 82, kIOReturnIOError);
    run(Scenario::Fault, 77, kIOReturnIOError);
    std::puts("PASS Q8B A690 host CP peer (19 scenarios, direct and IB fences, RB0 wrap)");
}
