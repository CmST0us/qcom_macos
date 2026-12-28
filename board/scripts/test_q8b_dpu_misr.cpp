// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO peer for a single INTF6 output signature on a latched VIG2 plane.
#include "../package/Q8BDpuMisr.h"
#include <cassert>
#include <cstdio>

namespace {
constexpr unsigned src = 0x9014, flush = 0x18018, timing = 0x3b000, count = 0x3b0ac;
constexpr unsigned ctrl = 0x3b180, sig = 0x3b184, status = 0x3b26c;
constexpr uint32_t surface = 0x10000000, config = 0x81000101, complete = 0x81000301;
constexpr uint32_t pixels = 0x5a17bc39;

struct Change {
    unsigned offset;
    uint32_t value;
};

struct Peer {
    Q8BDpuPipe pipe;
    uint32_t words[0x50000 / 4] = {};
    unsigned writes = 0, reads = 0;
    uint32_t enableReply = config;
    uint32_t original = 0;
    bool edgeOnEnable = false, stuck = false;
    Change onSignature = {};

    // Independent literals from the m3b-09a0b3f2 handoff used by the pipe peer.
    Peer() {
        reg(0) = reg(0x1000) = 0x80000000;
        reg(0x9000) = reg(0x900c) = reg(0x47004) = 0x04380780;
        reg(src) = 0xc6200000;
        reg(0x9024) = 7680;
        reg(0x9030) = 0x237ff;
        reg(0x9034) = 0x03020001;
        reg(0x9038) = 0x80000000;
        reg(0x18008) = 0x01000140;
        reg(0x18014) = 0xf0000000;
        reg(flush) = 0x20000000;
        reg(0x180f4) = 0x40;
        reg(0x180fc) = 0x40000;
        reg(timing) = reg(status) = 1;
        reg(0x3b25c) = 0xf0002;
        reg(0x3b004) = 0x800000;
        reg(0x3b008) = 0x44c0016;
        reg(0x3b00c) = 0x12e1fc;
        reg(count) = 0x265;
        reg(0x3b0b0) = 0x2dc;
        reg(sig) = 0xdeadbeef;
    }

    uint32_t &reg(unsigned offset) {
        assert(!(offset & 3) && offset < sizeof(words));
        return words[offset / 4];
    }

    uint32_t read(unsigned offset) {
        if (offset == sig) {
            ++reads;
            assert((reg(ctrl) & 0x300) == 0x300);
            if (onSignature.offset) reg(onSignature.offset) = onSignature.value;
        }
        return reg(offset);
    }

    void write(unsigned offset, uint32_t value) {
        if (pipe.current == 0xc6200000 && pipe.pending == surface) {
            if (offset == src) {
                assert(value == surface);
                reg(src) = value;
            } else {
                assert(offset == flush && value == 4);
                reg(flush) |= value;
            }
            return;
        }
        // Once latched, only the exact four MISR writes are allowed.
        const uint32_t sequence[] = {0x400 | original, config, 0x400 | original, original};
        assert(offset == ctrl && value == sequence[writes % 4]);
        ++writes;
        if (stuck) return;
        if (value == config) {
            reg(ctrl) = enableReply;
            if (edgeOnEnable) ++reg(count);
        } else if (value == (0x400 | original)) {
            reg(ctrl) = original;
        } else {
            reg(ctrl) = original | (reg(ctrl) & 0x200);
        }
    }

    void latch() {
        assert(pipe.probe(*this));
        ++reg(count);
        assert(pipe.submit(*this, surface));
        reg(flush) &= ~4u;
        ++reg(count);
        assert(pipe.confirm(*this) && pipe.current == surface);
    }

    void finish(uint32_t frames = 2, uint32_t result = pixels) {
        reg(count) += frames;
        reg(sig) = result;
        reg(ctrl) |= 0x200;
    }
};

void refuseBeforeWrites() {
    Peer io;
    Q8BDpuMisr misr;
    assert(!misr.sample(io) && misr.end(io));
    assert(!misr.begin(io, io.pipe));
    assert(io.pipe.probe(io));
    ++io.reg(count);
    assert(io.pipe.validate(io) && !misr.begin(io, io.pipe)); // GOP
    assert(io.pipe.submit(io, surface) && !misr.begin(io, io.pipe));
    io.reg(flush) &= ~4u;
    ++io.reg(count);
    assert(io.pipe.confirm(io));
    const Change invalid[] = {
        {ctrl, 1}, {ctrl, 0x200}, {ctrl, 0x01000100}, {ctrl, 0x02000000},
        {ctrl, config}, {ctrl, complete}, {ctrl, UINT32_MAX},
        {status, 0}, {status, UINT32_MAX}, {timing, 0}, {src, 0x10800000},
        {flush, 0x20000004}, {0x180f4, 0x80}, {count, UINT32_MAX}
    };
    for (auto change : invalid) {
        uint32_t saved = io.reg(change.offset);
        io.reg(change.offset) = change.value;
        assert(!misr.begin(io, io.pipe) && !misr.sample(io) && misr.end(io));
        assert(io.reg(change.offset) == change.value && !io.writes && !io.reads);
        io.reg(change.offset) = saved;
    }
}

void sampleAndCancel() {
    Peer io;
    io.latch();
    Q8BDpuMisr misr;
    io.edgeOnEnable = true;
    io.reg(count) = 0xfffffffd;
    assert(misr.begin(io, io.pipe) && misr.armed == 0xfffffffe);
    assert(!misr.begin(io, io.pipe) && io.writes == 2);
    Q8BDpuMisr other;
    assert(!other.begin(io, io.pipe) && other.end(io) && io.writes == 2);
    io.reg(status) = 3;
    io.finish();
    assert(misr.sample(io) && misr.frame == 0 && misr.address == surface && misr.status == 3);
    assert(misr.signature == pixels && misr.control == complete && !misr.restored);
    assert(!misr.sample(io) && misr.end(io) && !io.reg(ctrl) && io.writes == 4 && io.reads == 1);
    assert(misr.begin(io, io.pipe) && !misr.signature);
    assert(misr.end(io) && misr.end(io) && !misr.sample(io) && !io.reg(ctrl));
    assert(io.writes == 8 && io.reads == 1);

    // Linux requires ENABLE and STATUS on read. A zero signature is data.
    io.enableReply = 0x100;
    assert(misr.begin(io, io.pipe));
    io.finish(3, 0);
    assert(misr.sample(io) && !misr.signature && misr.control == 0x300);
    assert(!io.reg(ctrl) && io.writes == 12 && io.reads == 2);
    io.original = io.reg(ctrl) = 0x01000000; // m3b-0634bfdf
    io.enableReply = config;
    assert(misr.begin(io, io.pipe));
    io.finish();
    assert(misr.sample(io) && misr.signature == pixels && misr.original == io.original);
    assert(io.reg(ctrl) == io.original && misr.restored == io.original);
}

void rejectBadArmAndCounter() {
    Peer io;
    io.latch();
    Q8BDpuMisr misr;
    const uint32_t badArms[] = {0, 0x200, complete, config | 0x400, UINT32_MAX};
    for (auto reply : badArms) {
        io.enableReply = reply;
        unsigned before = io.writes;
        assert(!misr.begin(io, io.pipe) && !misr.sample(io));
        assert(io.writes == before + 4 && !io.reg(ctrl) && !io.reads);
    }
    io.enableReply = config;
    io.edgeOnEnable = true;
    const uint32_t badDeltas[] = {0, 1, 0x80000000, UINT32_MAX};
    for (auto delta : badDeltas) {
        unsigned before = io.writes;
        assert(misr.begin(io, io.pipe));
        io.finish(delta);
        assert(!misr.sample(io) && !misr.signature);
        assert(io.writes == before + 4 && !io.reg(ctrl) && !io.reads);
    }
    // Reject the unreadable MMIO sentinel at either endpoint, even when
    // modular subtraction would have made the interval look plausible.
    io.reg(count) = 0xfffffffe;
    assert(!misr.begin(io, io.pipe) && !io.reg(ctrl));
    io.reg(count) = 0xfffffffc;
    assert(misr.begin(io, io.pipe));
    io.finish();
    assert(!misr.sample(io) && !io.reads && !io.reg(ctrl));
}

void rejectInvalidOrTornSamples() {
    const Change invalid[] = {
        {ctrl, config}, {ctrl, 0x200}, {ctrl, 0x80000301}, {ctrl, UINT32_MAX},
        {src, 0x10800000}, {flush, 0x20000004}, {status, 0}, {status, UINT32_MAX},
        {timing, 0}, {0x3b25c, 0}, {0x180fc, 0}, {0x3b0b0, 1126}
    };
    for (auto change : invalid) {
        Peer io;
        io.latch();
        Q8BDpuMisr misr;
        assert(misr.begin(io, io.pipe));
        io.finish();
        io.reg(change.offset) = change.value;
        assert(!misr.sample(io) && !misr.signature && !io.reads);
        assert(!io.reg(ctrl) && io.writes == 4);
    }
    const Change torn[] = {
        {count, 0x26a}, {ctrl, config}, {src, 0x10800000}, {flush, 4}, {status, 0}, {0x180f4, 0}
    };
    for (auto change : torn) {
        Peer io;
        io.latch();
        Q8BDpuMisr misr;
        assert(misr.begin(io, io.pipe));
        io.finish();
        io.onSignature = change;
        assert(!misr.sample(io) && !misr.signature && io.reads == 1);
        assert(!io.reg(ctrl) && io.writes == 4);
    }
}

void rejectFailedRestore() {
    Peer io;
    io.latch();
    Q8BDpuMisr misr;
    assert(misr.begin(io, io.pipe));
    io.finish();
    io.stuck = true;
    assert(!misr.sample(io) && !misr.signature && misr.restored == complete);
    assert(!misr.end(io) && !misr.begin(io, io.pipe) && io.writes == 4 && io.reads == 1);
}
} // namespace

int main() {
    refuseBeforeWrites();
    sampleAndCancel();
    rejectBadArmAndCounter();
    rejectInvalidOrTornSamples();
    rejectFailedRestore();
    std::puts("PASS Q8B INTF6 MISR ownership, physical frames, VIG2, torn reads and restore");
}
