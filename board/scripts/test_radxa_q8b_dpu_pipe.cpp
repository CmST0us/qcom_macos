// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host MMIO peer for the Q8B UEFI handoff and address-only flips.
#include "../package/RadxaQ8BDpuPipe.h"
#include <cassert>
#include <cstdio>

namespace {
constexpr uint32_t gop = 0xc6200000, first = 0x10000000, second = 0x10800000;
constexpr unsigned src = 0x9014, ctlFlush = 0x18018, count = 0x3b0ac;
constexpr uint32_t dspp = 0x20000000;

struct Peer {
    // m3b-09a0b3f2 logwin.bin, 13.101611..13.142805. Keep literals
    // independent of the driver. Unreported unused route fields start at zero.
    uint32_t words[0x50000 / 4] = {};
    unsigned writes = 0;
    uint32_t target = 0;
    bool edgeOnFlush = false, edgeOnRead = false, dropSource = false, stopOnRead = false;

    Peer() {
        reg(0) = reg(0x1000) = 0x80000000;
        reg(0x9000) = reg(0x900c) = reg(0x47004) = 0x04380780;
        reg(src) = gop;
        reg(0x9024) = 0x1e00;
        reg(0x9030) = 0x237ff;
        reg(0x9034) = 0x03020001;
        reg(0x9038) = 0x80000000;
        reg(0x18008) = 0x01000140;
        reg(0x18014) = 0xf0000000;
        reg(ctlFlush) = dspp;
        reg(0x180f4) = 0x40;
        reg(0x180fc) = 0x40000;
        reg(0x3b000) = reg(0x3b26c) = 1;
        reg(0x3b25c) = 0xf0002;
        reg(0x3b004) = 0x800000;
        reg(0x3b008) = 0x44c0016;
        reg(0x3b00c) = 0x12e1fc;
        reg(0x3b0a8) = 0;
        reg(count) = 0x265;
        reg(0x3b0b0) = 0x2dc;
    }

    uint32_t &reg(unsigned off) {
        assert(!(off & 3) && off < sizeof(words));
        return words[off / 4];
    }

    uint32_t read(unsigned off) {
        if (off == ctlFlush && edgeOnRead) {
            ++reg(count);
            edgeOnRead = false;
        }
        if (off == ctlFlush && stopOnRead) {
            reg(0x3b26c) = 0;
            stopOnRead = false;
        }
        return reg(off);
    }

    void write(unsigned off, uint32_t value) {
        assert(target && !(reg(ctlFlush) & 4));
        if (writes++ % 2 == 0) {
            assert(off == src && value == target);
            if (!dropSource) reg(src) = value;
        } else {
            assert(off == ctlFlush && value == 4);
            reg(ctlFlush) |= value;
            if (edgeOnFlush) ++reg(count);
            target = 0;
        }
    }

    void start(RadxaQ8BDpuPipe &pipe) {
        assert(pipe.probe(*this) && pipe.current == gop && !pipe.pending);
        assert(pipe.frame == 0x265 && pipe.line == 0x2dc && pipe.flush == dspp);
        assert(!pipe.validate(*this) && !pipe.submit(*this, first));
        reg(count) = 0x268;
        reg(0x3b0b0) = 0x84;
        assert(pipe.validate(*this) && pipe.frame == 0x268 && pipe.line == 0x84);
        assert(pipe.phase == RadxaQ8BDpuPipe::Ready && !writes);
    }

    void latch(RadxaQ8BDpuPipe &pipe, uint32_t expected) {
        assert(pipe.pending == expected && !target);
        ++reg(count);
        reg(ctlFlush) &= ~4u;
        assert(pipe.confirm(*this) && pipe.current == expected && !pipe.pending);
        assert(!pipe.confirm(*this));
    }
};

void rejectUnexpectedHandoff() {
    Peer io;
    RadxaQ8BDpuPipe pipe;
    assert(!pipe.submit(io, first) && !pipe.validate(io) && !pipe.restore(io));
    // Unrelated, stale copies of the GOP address never select a different SSPP.
    io.reg(0x25014) = gop;
    io.reg(0x5014) = gop;
    struct Change { unsigned offset; uint32_t value; };
    const Change invalid[] = {
        {0, 0x80010000}, {0x1000, 0xffffffff}, {0x18014, 0xf0020000},
        {0x180f4, 0x80}, {0x180f4, 0x41}, {0x180fc, 4}, {0x180fc, 0x40001},
        {0x18008, 0x01000040}, {0x18000, 1}, {0x18024, 1}, {0x18048, 16},
        {0x18078, 1}, {0x180a8, 1}, {0x160fc, 0x40000}, {0x1b0f4, 0x40},
        {0x47004, 0x043803c0}, {0x3b25c, 0xf0000}, {0x3b26c, 0}, {0x3b26c, UINT32_MAX},
        {0x3b000, 0},
        {0x3b004, 0}, {0x3b008, 0}, {0x3b00c, 0}, {0x3b0b0, 0xffffffff},
        {src, first}, {0x9000, 0}, {0x9008, 1}, {0x900c, 0}, {0x9010, 1},
        {0x9024, 8192}, {0x9030, 0x800237ff}, {0x9034, 0x03010002},
        {0x9038, 0x80000001}, {0x9070, 1}, {0x9170, 3}, {ctlFlush, dspp | 4}
    };
    for (const Change &c : invalid) {
        const uint32_t saved = io.reg(c.offset);
        io.reg(c.offset) = c.value;
        assert(!pipe.probe(io) && !pipe.current && !pipe.pending);
        assert(!pipe.submit(io, first) && !pipe.restore(io));
        io.reg(c.offset) = saved;
    }
    io.start(pipe);
    for (const Change &c : invalid) {
        const uint32_t saved = io.reg(c.offset);
        io.reg(c.offset) = c.value;
        assert(!pipe.submit(io, first) && !pipe.pending);
        io.reg(c.offset) = saved;
    }
    assert(!io.writes);
}

void differentBlanking() {
    Peer io;
    RadxaQ8BDpuPipe pipe;
    // UEFI INTF6 readback with the second panel, same active GOP surface.
    io.reg(0x3b008) = 0x04100015;
    io.reg(0x3b00c) = 0x121f60;
    io.start(pipe);
    assert(pipe.frameLines == 1142);
    io.reg(0x3b0b0) = 1141;
    assert(pipe.canMirror(io, gop));
    io.target = first;
    assert(pipe.submit(io, first));
    io.latch(pipe, first);
    io.reg(0x3b0b0) = 1143;
    assert(!pipe.validate(io));
    io.reg(0x3b0b0) = 0;
    ++io.reg(0x3b00c);
    assert(!pipe.validate(io));
    io.reg(0x3b008) = 0x00000001;
    assert(!pipe.validate(io));
}

void flipAndRestore() {
    Peer io;
    RadxaQ8BDpuPipe pipe;
    io.start(pipe);
    assert(pipe.restore(io) && !io.writes && !pipe.pending);
    const uint64_t invalid[] = {0, 1, first + 4, gop, gop - 4096, gop + 4096,
                                0xff818000, 1ull << 32, UINT64_MAX};
    for (uint64_t address : invalid) assert(!pipe.submit(io, address));
    assert(!io.writes);
    io.target = first;
    io.edgeOnFlush = true;
    assert(pipe.submit(io, first) && io.writes == 2);
    assert(!pipe.probe(io) && !pipe.validate(io) && !pipe.submit(io, second));
    assert(!pipe.restore(io) && pipe.current == gop && pipe.pending == first);
    io.reg(ctlFlush) = dspp;
    io.reg(0x3b0b0) = 2;
    assert(!pipe.confirm(io)); // an edge during programming predates the arm sample
    ++io.reg(count);
    io.reg(ctlFlush) |= 4;
    assert(!pipe.confirm(io)); // new frame, VIG2 still busy
    io.reg(ctlFlush) = dspp;
    assert(!pipe.confirm(io)); // the same frame may still be on the old address
    ++io.reg(count);
    io.edgeOnRead = true;
    assert(!pipe.confirm(io)); // sample straddled a frame
    assert(pipe.confirm(io) && pipe.current == first && !pipe.pending);
    assert(!pipe.probe(io) && !pipe.submit(io, first) && !pipe.submit(io, first + 4096));
    io.edgeOnFlush = false;
    io.target = second;
    assert(pipe.submit(io, second));
    io.reg(ctlFlush) = 0;
    --io.reg(count);
    assert(!pipe.confirm(io)); // backwards
    io.reg(count) += 4;
    io.stopOnRead = true;
    assert(!pipe.confirm(io));
    assert(pipe.phase == RadxaQ8BDpuPipe::Link);
    io.reg(0x3b26c) = 3; // only bit 0 is the live status
    assert(pipe.confirm(io) && pipe.current == second);
    io.target = gop;
    assert(pipe.restore(io) && pipe.restore(io) && io.writes == 6);
    assert(!pipe.confirm(io) && pipe.current == second);
    io.latch(pipe, gop);
    assert(pipe.restore(io) && io.writes == 6);
}

void confirmAtVblank() {
    Peer io;
    RadxaQ8BDpuPipe pipe;
    io.start(pipe);
    auto old = pipe.capture(io);
    for (unsigned i = 0; i < 1200; ++i) {
        const auto next = i % 2 ? second : first;
        io.target = next;
        assert(pipe.submit(io, next));
        ++io.reg(count);
        io.reg(ctlFlush) = dspp;
        assert(!pipe.confirm(io, &old));
        const auto edge = pipe.capture(io);
        auto bad = edge;
        ++bad.end;
        assert(!pipe.confirm(io, &bad));
        assert(pipe.confirm(io, &edge) && pipe.current == next && !pipe.pending);
        assert(!pipe.confirm(io, &edge));
        old = edge;
    }
    io.target = first;
    assert(pipe.submit(io, first));
    ++io.reg(count);
    const auto busy = pipe.capture(io);
    io.reg(ctlFlush) = dspp;
    auto duplicate = pipe.capture(io);
    assert(!pipe.confirm(io, &busy));
    assert(!pipe.confirm(io, &duplicate));
    ++io.reg(count);
    auto stale = pipe.capture(io);
    stale.source = pipe.current;
    duplicate = pipe.capture(io);
    assert(!pipe.confirm(io, &stale));
    assert(!pipe.confirm(io, &duplicate));
    io.edgeOnRead = true;
    old = pipe.capture(io);
    assert(old.frame != old.end && !pipe.confirm(io, &old));
    ++io.reg(count);
    const auto edge = pipe.capture(io);
    ++io.reg(count);
    assert(!pipe.confirm(io, &edge));
    const auto fresh = pipe.capture(io);
    assert(pipe.confirm(io, &fresh));
}

void recoverAfterTimeout() {
    Peer io;
    RadxaQ8BDpuPipe pipe;
    io.start(pipe);
    io.reg(count) = UINT32_MAX;
    io.target = first;
    assert(pipe.submit(io, first));
    io.latch(pipe, first); // 32-bit wrap
    io.target = second;
    io.dropSource = true;
    assert(pipe.submit(io, second));
    io.reg(ctlFlush) = dspp;
    ++io.reg(count);
    assert(!pipe.confirm(io) && pipe.current == first && pipe.pending == second);
    io.reg(src) = 0x30000000;
    assert(!pipe.restore(io) && io.writes == 4);
    io.reg(src) = first;
    io.dropSource = false;
    io.target = gop;
    assert(pipe.restore(io) && !pipe.confirm(io));
    io.latch(pipe, gop);
    io.target = first;
    assert(pipe.submit(io, first));
    io.reg(ctlFlush) = dspp;
    assert(!pipe.confirm(io)); // flush cleared but counter stopped
    io.target = gop;
    assert(pipe.restore(io) && pipe.pending == gop && !pipe.confirm(io));
    io.latch(pipe, gop);
    assert(io.writes == 10);
}
} // namespace

int main() {
    rejectUnexpectedHandoff();
    differentBlanking();
    flipAndRestore();
    confirmAtVblank();
    recoverAfterTimeout();
    std::puts("PASS Q8B VIG2 -> CTL2/LM2 -> INTF6, address-only flip, frame/flush and GOP recovery");
}
