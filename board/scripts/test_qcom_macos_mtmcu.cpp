// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only WFDMA model. Include the patched core directory and link its
// MtkChip.cpp and the C object generated from the pinned MT7925 Wi-Fi blobs.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include "MtkChip.h"

#define MTKWLAN_HPP // exercise MtkFw.cpp without IOKit or PCI hardware
void IOSleep(unsigned) {}
void IODelay(unsigned) {}
void IOLog(const char *fmt, ...) { assert(!strncmp(fmt, "[q8b-mtmcu]", 11)); }
void OSWriteLittleInt32(uint8_t *p, unsigned offset, uint32_t v) { memcpy(p + offset, &v, 4); }
void OSWriteLittleInt16(uint8_t *p, unsigned offset, uint16_t v) { memcpy(p + offset, &v, 2); }

unsigned allocs, failAt, live, stops;
bool rejectStop, master;
extern "C" bool radxa_q8b_pcie_wifi_master(bool enable) {
    if (enable) {
        assert(live == 10);
        master = true;
        return true;
    }
    ++stops;
    if (rejectStop) return false;
    master = false;
    return true;
}

struct Memory {
    uint8_t *va = nullptr;
    uint32_t iova = 0, phys = 0;
    unsigned acquires = 0, publishes = 0;
    int alloc(uint32_t n, void *mapper, uint32_t align) {
        assert(!va && !mapper && align == 16384);
        if (++allocs == failAt) return 1;
        va = new uint8_t[n]();
        iova = phys = allocs * 0x400000;
        ++live;
        return 0;
    }
    void free() {
        if (!va) return;
        assert(!publishes || !master);
        delete[] va;
        va = nullptr;
        --live;
    }
    void toDevice() { ++publishes; }
    void fromDevice() { ++acquires; }
};
struct MtkRing {
    Memory desc, bufs;
    uint32_t regs = 0, bufSize = 0;
    uint16_t n = 0, head = 0, tail = 0;
    bool rx = false;
};

struct WTLWireless {
    MtkRing txData, txMcu, txFwdl, rxMcu, rxData;
    const MtkChip *chip = mtkChipForPci(0x7925);
    bool mmio = true, chipConfirmed = true, quiesced = false, fwDead = false, scanWanted = false;
    uint32_t fwBytes = 0, rxCtrl = 0, rxEvents = 0, rxUnmatched = 0, rxBad = 0, attachRecover = 0;
    uint8_t mcuSeq = 0;
    char fwVersion[32] = {};
    std::map<uint32_t, uint32_t> regs;
    unsigned region = 0, remaining = 0, releases = 0, starts = 0, chunks = 0;
    const uint8_t *expected = nullptr;
    bool stuck = false, dropReply = false, refuseFinish = false, ready = true, busy = false;
    bool skipPatch = false, noise = false;
    int station = 0, network = 0;
    WTLWireless() {
        assert(!live && chip);
        allocs = stops = failAt = 0;
        master = false;
    }
    void setProperty(const char *, const char *) {}
    void setNum(const char *, uint64_t, unsigned = 32) {}
    void step(const char *) {}
    int drvOwn() { return 1; }
    int fwOwn() { return 1; }
    int hwInit() { assert(starts && !fwDead); return station; }
    int netStage() { assert(scanWanted); return network; }
    uint32_t rawRead(uint32_t off) { return regs[off]; }
    void rawWrite(uint32_t off, uint32_t val);
    uint32_t rr(uint32_t reg) { return regs[reg]; }
    void rmw(uint32_t reg, uint32_t mask, uint32_t val);
    bool pollMsec(uint32_t reg, uint32_t mask, uint32_t val, int, int) {
        return (rr(reg) & mask) == val;
    }
    void ringFree(MtkRing &r) { r.desc.free(); r.bufs.free(); }
    uint32_t *desc(MtkRing &r, unsigned i) {
        assert(i < r.n && r.desc.va);
        return reinterpret_cast<uint32_t *>(r.desc.va + i * 16);
    }
    int ringAlloc(MtkRing &, bool, uint16_t, uint16_t, uint32_t);
    void ringReset(MtkRing &);
    void rxArm(MtkRing &);
    void rxRelease(MtkRing &);
    const uint8_t *rxPoll(MtkRing &, uint32_t *);
    int txSend(MtkRing &, const void *, uint32_t);
    uint8_t nextSeq();
    int mcuCmd(uint8_t, const void *, uint32_t);
    int mcuWait(uint8_t, uint8_t);
    int sendScatter(const uint8_t *, uint32_t);
    int initDownload(uint32_t, uint32_t, uint32_t);
    int patchSem(bool);
    int loadPatch();
    int loadRam();
    bool wfsysReset();
    int hwStart();
    int bringUp();
    void quiesce(const char *);
    void command(const uint8_t *, unsigned);
};
#include "MtkFw.cpp"

void WTLWireless::rmw(uint32_t reg, uint32_t mask, uint32_t val) {
    regs[reg] = (regs[reg] & ~mask) | val;
    if (reg == chip->wfsysRst && val) {
        regs[reg] |= 16;
        regs[CONN_ON_MISC] = 0;
        region = remaining = 0;
    }
}

void WTLWireless::rawWrite(uint32_t off, uint32_t val) {
    if (off == 0x10188 || off == 0xd4204 || off == 0xd41f4) assert(!val);
    if (off == WFDMA0_GLO_CFG && busy) val |= GLO_TX_DMA_BUSY;
    regs[off] = val;
    if (!(regs[WFDMA0_GLO_CFG] & GLO_TX_DMA_EN)) return;
    if (off != txMcu.regs + 8 && off != txFwdl.regs + 8) return;
    assert(master);
    MtkRing &r = off == txMcu.regs + 8 ? txMcu : txFwdl;
    unsigned slot = (val + r.n - 1) % r.n;
    uint32_t *d = desc(r, slot);
    assert(d[0] == r.bufs.iova + slot * r.bufSize && (d[1] & DMA_CTL_LAST_SEC0));
    assert(r.desc.publishes > r.bufs.publishes);
    if (stuck) return;
    uint32_t len = (d[1] >> 16) & 0x3fff;
    const uint8_t *p = r.bufs.va + slot * r.bufSize;
    if (&r == &txMcu) {
        command(p, len);
    } else {
        assert(len == (remaining < 4096 ? remaining : 4096) && len);
        assert(!memcmp(p, expected, len));
        expected += len;
        remaining -= len;
        ++chunks;
    }
    regs[r.regs + 12] = val;
}

void WTLWireless::command(const uint8_t *p, unsigned len) {
    assert((le32(p) & 0xffff) == len && p[37] == 0xa0 && p[39] && p[39] < 16);
    if (dropReply) return;
    uint8_t status = 0;
    const uint8_t *req = p + 64;
    assert(!remaining);
    switch (p[36]) {
    case 0x10:
        assert(len == 68);
        if (le32(req)) {
            status = skipPatch ? 1 : 2;
            if (skipPatch) region = 2;
        } else {
            status = 3;
            ++releases;
        }
        break;
    case 0x05:
    case 0x01: {
        // Offsets and sizes independently taken from the two pinned binaries.
        static constexpr uint32_t addr[] = {0x900000, 0xe0002800, 0x90d000, 0x2212800, 0x404000, 0xe0026c00};
        static constexpr uint32_t size[] = {0x9a80, 0x243c0, 0x12d90, 0x5d7d0, 0x7fd0, 0x913d0};
        assert(len == 76 && region < 6 && p[36] == (region < 2 ? 5 : 1));
        assert(le32(req) == addr[region] && le32(req + 4) == size[region] && le32(req + 8) == 0x80000009);
        if (!region) expected = chip->patch.data + 224;
        if (region == 2) expected = chip->ram.data;
        remaining = size[region++];
        break;
    }
    case 0x07:
        assert(region == 2);
        status = refuseFinish ? 1 : 0;
        break;
    case 0x02:
        assert(len == 72 && region == 6 && le32(req) == 1 && le32(req + 4) == 0x90d000);
        regs[CONN_ON_MISC] = ready ? 3 : 0xffffffff;
        ++starts;
        break;
    default:
        assert(false);
    }
    auto event = [&](unsigned slot, uint8_t flag) {
        uint8_t *ev = rxMcu.bufs.va + slot * rxMcu.bufSize;
        ev[2] = flag;
        ev[3] = 7 << 3;
        ev[37] = p[39];
        ev[40] = flag ? 0xff : status;
        desc(rxMcu, slot)[1] = (44u << 16) | DMA_CTL_DMA_DONE;
    };
    unsigned slot = rxMcu.tail;
    if (noise) event(slot++, 1);
    event(slot % rxMcu.n, 0);
}

int main() {
    assert(!mtkChipForPci(0x7927) && !mtkChipForPci(0x6639) && !mtkChipForPci(0x0738));
    {
        WTLWireless w;
        w.chipConfirmed = false;
        assert(w.bringUp() == -9 && !allocs && !stops && w.regs.empty());
    }
    {
        WTLWireless w;
        failAt = 2;
        assert(w.ringAlloc(w.txMcu, false, 15, 32, 2048) == 21);
        assert(!w.txMcu.desc.va && !w.txMcu.bufs.va && !live);
        assert(!w.bringUp() && live == 10);
        w.quiesce("partial allocation");
    }
    {
        WTLWireless w;
        w.noise = true;
        assert(!w.bringUp() && w.fwBytes == 1275712 && w.chunks == 314 && w.releases == 1);
        assert(allocs == 10 && live == 10 && w.rxUnmatched == 10);
        assert(w.rxMcu.desc.acquires == 20 && w.rxMcu.desc.publishes == 22);
        uint32_t len;
        assert(!w.rxPoll(w.rxMcu, &len) && w.rxMcu.desc.acquires == 20);
        w.desc(w.rxData, 0)[1] = (2049u << 16) | DMA_CTL_DMA_DONE;
        assert(!w.rxPoll(w.rxData, &len) && w.rxBad == 1 && w.rxData.tail == 1);
        w.skipPatch = true;
        assert(!w.hwStart() && allocs == 10 && w.fwBytes == 1087744 && w.releases == 1);
        rejectStop = true;
        w.quiesce("master refused");
        assert(!w.quiesced && master && live == 10);
        rejectStop = false;
        w.quiesce("retry");
        w.quiesce("repeat");
        assert(w.quiesced && !master && !live && stops == 2);
    }
    for (unsigned n = 1; n <= 10; ++n) {
        WTLWireless w;
        failAt = n;
        assert(w.bringUp() == -3 && !live && !master && w.quiesced);
        master = true;
        assert(!w.bringUp() && live == 10);
        w.quiesce("retry after allocation failure");
    }
    {
        WTLWireless w;
        w.refuseFinish = true;
        assert(w.bringUp() == -5 && w.releases == 2 && !w.starts && !live);
    }
    {
        WTLWireless w;
        w.stuck = true;
        assert(w.bringUp() == -5 && !w.starts && !live);
    }
    {
        WTLWireless w;
        w.dropReply = true;
        assert(w.bringUp() == -5 && !w.starts && !live);
    }
    {
        WTLWireless w;
        w.ready = false;
        assert(w.bringUp() == -7 && w.starts == 2 && !live);
    }
    {
        WTLWireless w;
        w.station = -1;
        assert(w.bringUp() == -8 && !w.scanWanted && !live);
    }
    {
        WTLWireless w;
        w.network = -2;
        assert(w.bringUp() == -2 && !w.scanWanted && w.quiesced && !live);
    }
    {
        WTLWireless w;
        assert(!w.hwStart());
        MtkChip bad = *w.chip;
        w.chip = &bad;
        const unsigned shortLen = 16;
        bad.patch.len = bad.ram.len = &shortLen;
        assert(w.loadPatch() == -2 && w.loadRam() == -1);
        // A wrapped patch end still needs to release the acquired semaphore.
        uint8_t patch[160] = {};
        const unsigned patchLen = sizeof(patch);
        patch[47] = 1;
        patch[99] = 2;
        memset(patch + 100, 0xff, 4);
        patch[115] = 16;
        bad.patch.data = patch;
        bad.patch.len = &patchLen;
        assert(w.loadPatch() == -3 && w.releases == 2);
        // A non-downloaded RAM region cannot consume its own region table.
        uint8_t ram[76] = {};
        const unsigned ramLen = sizeof(ram);
        ram[42] = 1;
        ram[20] = 1;
        ram[24] = 0x40;
        bad.ram.data = ram;
        bad.ram.len = &ramLen;
        assert(w.loadRam() == -1 && w.starts == 1);
        w.busy = true;
        w.quiesce("busy");
        assert(!w.quiesced && live == 10);
        w.busy = false;
        w.regs[WFDMA0_GLO_CFG] = 0;
        w.quiesce("idle");
        assert(w.quiesced && !live);
    }
    puts("PASS MT7925 firmware, WFDMA polling, retry and shutdown");
}
