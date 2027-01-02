// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO peer for one-shot and free-running INTF6 output signatures.
#include "../package/RadxaQ8BDpuMisr.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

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
    RadxaQ8BDpuPipe pipe;
    uint32_t words[0x50000 / 4] = {};
    unsigned writes = 0, reads = 0, mmioReads = 0;
    unsigned advanceAt = 0, counterReads = 0;
    bool advanceOnSignature = false;
    uint32_t enableReply = config;
    uint32_t original = 0;
    bool edgeOnEnable = false, restoreDue = false, dropRestore = false;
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
        ++mmioReads;
        if (offset == count && advanceAt && ++counterReads == advanceAt) {
            ++reg(count);
            reg(sig) = 0x18bfea33;
        }
        if (offset == sig) {
            ++reads;
            if (advanceOnSignature) ++reg(count);
            assert((reg(ctrl) & 0x300) == 0x300);
            if (onSignature.offset) reg(onSignature.offset) = onSignature.value;
        }
        return reg(offset);
    }

    void write(unsigned offset, uint32_t value) {
        if (pipe.pending && (offset == src || offset == flush)) {
            if (offset == src) {
                assert(value == pipe.pending);
                reg(src) = value;
            } else {
                assert(offset == flush && value == 4);
                reg(flush) |= value;
            }
            return;
        }
        // CLEAR precedes enable and every restore attempt. A dropped restore
        // must be retried with the original selection, never another enable.
        const uint32_t command = restoreDue ? original : config;
        assert(offset == ctrl && value == (writes % 2 ? command : (0x400 | original)));
        ++writes;
        if (restoreDue && dropRestore) return;
        if (value == config) {
            restoreDue = true;
            reg(ctrl) = enableReply;
            if (edgeOnEnable) ++reg(count);
        } else if (value == (0x400 | original)) {
            reg(ctrl) = original;
        } else {
            reg(ctrl) = original | (reg(ctrl) & 0x200);
            restoreDue = false;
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
    RadxaQ8BDpuMisr misr;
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
        assert(!misr.begin(io, io.pipe) && !misr.owned());
        const unsigned before = io.mmioReads;
        assert(!misr.sample(io) && misr.end(io) && misr.end(io));
        assert(io.mmioReads == before);
        assert(io.reg(change.offset) == change.value && !io.writes && !io.reads);
        io.reg(change.offset) = saved;
    }
}

void sampleAndCancel() {
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    io.edgeOnEnable = true;
    io.reg(count) = 0xfffffffd;
    assert(misr.begin(io, io.pipe) && misr.armed == 0xfffffffe);
    assert(!misr.begin(io, io.pipe) && io.writes == 2);
    RadxaQ8BDpuMisr other;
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
    RadxaQ8BDpuMisr misr;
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
        RadxaQ8BDpuMisr misr;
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
        RadxaQ8BDpuMisr misr;
        assert(misr.begin(io, io.pipe));
        io.finish();
        io.onSignature = change;
        assert(!misr.sample(io) && !misr.signature && io.reads == 1);
        assert(!io.reg(ctrl) && io.writes == 4);
    }
}

void staticBoundary() {
    using Policy = RadxaQ8BDpuMisr::Boundary;
    // Advance during the initial pipe validation, trailing validation or
    // final counter read. The original signature must never escape.
    for (unsigned at : {2u, 3u, 4u}) {
        Peer io;
        io.latch();
        RadxaQ8BDpuMisr misr;
        assert(misr.begin(io, io.pipe));
        io.finish(3);
        const uint32_t old = io.reg(count);
        io.advanceAt = at;
        assert(misr.sample(io, Policy::ReadNext));
        assert(misr.retried && misr.discardedFrame == old && misr.frame == old + 1);
        assert(misr.signature == 0x18bfea33 && misr.finalFrame == misr.frame);
        assert(io.reads == (at == 2 ? 1u : 2u) && io.writes == 4 && !misr.owned());
        assert(misr.begin(io, io.pipe) && misr.armed == old + 1 && !misr.retried);
        io.finish(3, 0);
        assert(misr.sample(io, Policy::ReadNext) && !misr.signature && !misr.retried);
    }
    for (auto change : {Change{ctrl, config}, Change{src, 0x10800000}, Change{flush, 4},
                        Change{status, 0}, Change{count, 0x268}, Change{count, 0x26c},
                        Change{count, UINT32_MAX}}) {
        Peer io;
        io.latch();
        RadxaQ8BDpuMisr misr;
        assert(misr.begin(io, io.pipe));
        io.finish(3);
        io.advanceOnSignature = true;
        io.onSignature = change;
        assert(!misr.sample(io, Policy::ReadNext));
        assert(!misr.retried && !misr.signature && !misr.owned() && io.reads == 1);
    }
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    assert(misr.begin(io, io.pipe));
    io.finish(3);
    io.advanceOnSignature = true;
    assert(!misr.sample(io, Policy::ReadNext)); // Second unstable read exhausts the budget.
    assert(misr.retried && !misr.signature && io.reads == 2 && !misr.owned());
    io.advanceOnSignature = false;
    assert(misr.begin(io, io.pipe));
    io.finish(3);
    io.advanceAt = 4;
    io.dropRestore = true;
    assert(!misr.sample(io, Policy::ReadNext) && misr.retried && !misr.signature && misr.owned());
    io.dropRestore = false;
    assert(misr.end(io));
}

void retryFailedRestore() {
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    assert(misr.begin(io, io.pipe) && misr.owned());
    io.finish(3);
    io.dropRestore = true;
    assert(!misr.sample(io) && !misr.signature && misr.restored == complete);
    const unsigned before = io.mmioReads;
    assert(misr.owned() && !misr.begin(io, io.pipe) && !misr.sample(io));
    assert(io.mmioReads == before && io.writes == 4 && io.reads == 1);

    io.reg(ctrl) = UINT32_MAX;
    assert(!misr.end(io) && misr.owned() && misr.restored == UINT32_MAX);
    assert(io.mmioReads == before + 1 && io.writes == 6);
    io.dropRestore = false;
    assert(misr.end(io) && !misr.owned() && !misr.restored && !io.reg(ctrl));
    assert(misr.end(io) && io.mmioReads == before + 2 && io.writes == 8);
    assert(misr.begin(io, io.pipe));
    io.finish();
    assert(misr.sample(io) && misr.signature == pixels && !misr.owned());
    assert(io.writes == 12 && io.reads == 2);
}

void retryFailedArmRollback() {
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    io.original = io.reg(ctrl) = 0x01000000;
    io.enableReply = 0;
    io.dropRestore = true;
    assert(!misr.begin(io, io.pipe) && misr.owned());
    assert(misr.original == io.original && !misr.restored && io.writes == 4);
    // Zero would look idle to a new capture, but firmware selected input 1.
    const unsigned before = io.mmioReads;
    assert(!misr.begin(io, io.pipe) && !misr.sample(io) && misr.owned());
    assert(io.mmioReads == before && io.writes == 4);
    io.dropRestore = false;
    assert(misr.end(io) && !misr.owned() && misr.restored == io.original);
    assert(io.reg(ctrl) == io.original && io.writes == 6);
    io.reg(ctrl) = config; // Firmware has taken over.
    assert(!misr.begin(io, io.pipe) && !misr.owned() && misr.end(io));
    assert(io.reg(ctrl) == config && io.writes == 6);
}

void streamAcrossFlips() {
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    const RadxaQ8BDpuMisr &reader = misr;
    uint32_t crc = pixels;
    assert(!reader.stream(io, io.reg(count), crc) && crc == pixels);
    io.original = io.reg(ctrl) = 0x01000000;
    io.edgeOnEnable = true;
    assert(misr.begin(io, io.pipe));
    io.finish(0); // Even early STATUS cannot shorten the warm-up.
    for (unsigned step = 0; step <= 2; ++step) {
        io.reg(count) = misr.armed + step;
        assert(!reader.stream(io, io.reg(count), crc) && crc == pixels);
    }
    assert(!io.reads && io.writes == 2);

    constexpr uint32_t next = 0x10800000;
    assert(io.pipe.submit(io, next));
    io.finish(1, 0);
    const unsigned before = io.mmioReads;
    assert(reader.stream(io, io.reg(count), crc) && crc == 0);
    assert(io.mmioReads - before <= 9 && io.reads == 1);
    assert(io.pipe.current == surface && io.pipe.pending == next && (io.reg(flush) & 4));
    assert(io.pipe.phase == RadxaQ8BDpuPipe::Submitted && io.pipe.frame == misr.armed + 2);

    io.reg(flush) &= ~4u;
    io.finish(1);
    assert(io.pipe.confirm(io) && io.pipe.current == next);
    assert(reader.stream(io, io.reg(count), crc) && crc == pixels);
    io.finish(1); // Repeated pixels are still a valid hardware frame.
    assert(reader.stream(io, io.reg(count), crc) && crc == pixels);
    assert(io.reads == 3 && io.writes == 2 && misr.control == config);
    io.dropRestore = true;
    assert(!misr.end(io) && reader.owned() && misr.restored == complete);
    io.finish(1, 0);
    const unsigned stopped = io.mmioReads;
    assert(!reader.stream(io, io.reg(count), crc) && crc == pixels);
    assert(!misr.begin(io, io.pipe) && io.mmioReads == stopped && io.writes == 4);
    io.dropRestore = false;
    assert(misr.end(io) && !reader.owned() && io.reg(ctrl) == io.original && io.writes == 6);
    assert(!reader.stream(io, io.reg(count), crc) && crc == pixels);
    assert(misr.begin(io, io.pipe));
    io.finish(3, 0);
    assert(reader.stream(io, io.reg(count), crc) && crc == 0);
    assert(misr.end(io) && misr.end(io) && io.reg(ctrl) == io.original && io.writes == 10);
}

void rejectInvalidOrTornStream() {
    Peer io;
    io.latch();
    RadxaQ8BDpuMisr misr;
    io.reg(count) = 0xfffffffc;
    io.enableReply = 0x100;
    assert(misr.begin(io, io.pipe));
    uint32_t crc = pixels;
    const uint32_t invalidFrames[] = {UINT32_MAX, misr.armed - 1, misr.armed + 0x80000000u};
    for (auto hw : invalidFrames) {
        io.reg(count) = hw;
        io.finish(0, 0);
        assert(!misr.stream(io, hw, crc) && crc == pixels && !io.reads);
    }
    io.reg(count) = 0;
    io.finish(0, UINT32_MAX);
    assert(misr.stream(io, 0, crc) && crc == UINT32_MAX);
    assert(misr.sample(io) && misr.signature == crc && io.writes == 4);

    io.enableReply = config;
    assert(misr.begin(io, io.pipe));
    io.finish(3);
    const uint32_t hw = io.reg(count);
    const Change invalid[] = {
        {count, hw + 1}, {ctrl, config}, {ctrl, 0x200}, {ctrl, 0x80000301},
        {ctrl, UINT32_MAX}, {status, 2}, {status, UINT32_MAX}, {timing, 0}
    };
    for (auto change : invalid) {
        const uint32_t saved = io.reg(change.offset);
        const unsigned reads = io.reads;
        io.reg(change.offset) = change.value;
        assert(!misr.stream(io, hw, crc) && crc == UINT32_MAX && io.reads == reads);
        io.reg(change.offset) = saved;
        io.onSignature = change;
        assert(!misr.stream(io, hw, crc) && crc == UINT32_MAX && io.reads == reads + 1);
        io.onSignature = {};
        io.reg(change.offset) = saved;
    }
    io.finish(1);
    assert(misr.stream(io, hw + 1, crc) && crc == pixels && io.writes == 6);
    assert(misr.end(io) && !io.reg(ctrl) && io.writes == 8);
}
} // namespace

int main() {
    refuseBeforeWrites();
    sampleAndCancel();
    rejectBadArmAndCounter();
    rejectInvalidOrTornSamples();
    staticBoundary();
    retryFailedRestore();
    retryFailedArmRollback();
    streamAcrossFlips();
    rejectInvalidOrTornStream();
    std::puts("PASS Q8B INTF6 MISR ownership, stream, physical frames, VIG2, torn reads and restore");
}
