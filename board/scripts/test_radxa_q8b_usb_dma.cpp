// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host model of the Q8B firmware handoff and XNU's 16 KiB physical pages.
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

using ppnum_t = unsigned;
using IOOptionBits = unsigned;
using IOByteCount = size_t;
constexpr unsigned PAGE_SIZE = 16384, kIODirectionInOut = 3, kIOMemoryMapperNone = 4;
constexpr unsigned route = 0xc20, mp = 0x820, candidate = 96;
constexpr unsigned matchAt(unsigned slot) { return 0x800 + 4 * slot; }
constexpr unsigned targetAt(unsigned slot) { return 0xc00 + 4 * slot; }
constexpr unsigned cb(unsigned b) { return (128 + b) << 12; }
constexpr unsigned usb = cb(candidate);
constexpr uint64_t tablePa = 0x144000000ULL;
constexpr uint64_t rootPa(unsigned index) { return tablePa + (uint64_t(index) << 20); }
unsigned long gPhysBase = 0x101000000ULL, gPhysSize = 12256UL << 20;
uint32_t regs[0x100000 / 4], initial[0x100000 / 4];
alignas(PAGE_SIZE) uint64_t memory[3][32768];
unsigned maps, allocations, releases, writes, flushes, drop, busy, delay, badPage;
unsigned dropAfter, busyBank, flushedAsid[110];
bool mapFailed, cleaned[3], synced[110], faultQuirk, faultOnPublish;
void (*duringAllocation)();
char diagnostic[128];
uint32_t cbarReadback;
bool readOnlyBits;

void IOLog(const char *format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(diagnostic, sizeof(diagnostic), format, args);
    va_end(args);
}

uint32_t &reg(unsigned offset) {
    assert(!(offset & 3) && offset < sizeof(regs));
    return regs[offset / 4];
}

uintptr_t ml_io_map(uintptr_t pa, size_t size) {
    assert(pa == 0x15000000 && size == sizeof(regs));
    ++maps;
    return mapFailed ? 0 : reinterpret_cast<uintptr_t>(regs);
}

bool pmap_valid_page(ppnum_t pn) {
    const uint64_t pa = uint64_t(pn) * PAGE_SIZE;
    if (pa < gPhysBase) return pa >= 0x90004000 && pa < 0x90400000;
    return pa < gPhysBase + gPhysSize && (pa < 0x111004000 || pa >= 0x11100c000);
}

struct IOBufferMemoryDescriptor {
    unsigned index;
    static IOBufferMemoryDescriptor *withOptions(unsigned flags, unsigned bytes, unsigned alignment) {
        static IOBufferMemoryDescriptor buffers[3];
        const unsigned index = allocations - releases;
        assert(index < 3 && flags == 7 && alignment == PAGE_SIZE && bytes <= sizeof(memory[0]));
        ++allocations;
        buffers[index].index = index;
        memset(memory[index], 0x55, sizeof(memory[index]));
        cleaned[index] = false;
        if (duringAllocation) duringAllocation();
        return &buffers[index];
    }
    void *getBytesNoCopy() { return memory[index]; }
    void release() { ++releases; }
    uint64_t getPhysicalSegment(unsigned offset, size_t *length, unsigned flags) {
        assert(flags == kIOMemoryMapperNone && offset < sizeof(memory[index]));
        *length = offset == badPage ? 4095 : PAGE_SIZE - offset % PAGE_SIZE;
        return rootPa(index) + 2 * PAGE_SIZE * (offset / PAGE_SIZE) + offset % PAGE_SIZE;
    }
};

void IODelay(unsigned us) { assert(us == 10); }

void reset() {
    memset(regs, 0, sizeof(regs));
    memset(flushedAsid, 0, sizeof(flushedAsid));
    memset(synced, 0, sizeof(synced));
    maps = allocations = releases = writes = flushes = busy = delay = 0;
    dropAfter = busyBank = 0;
    drop = badPage = ~0u;
    mapFailed = faultQuirk = faultOnPublish = false;
    duringAllocation = nullptr;
    diagnostic[0] = 0;
    readOnlyBits = false;
    cbarReadback = 0x1f300;
    reg(0x20) = 0x4c017ea2;
    reg(0x24) = 0x6000006e;
    reg(0x28) = 0x5111;
    reg(0x800) = 0x800000e0;
    reg(mp) = 0x80000800;
    reg(mp + 4) = 0x80000820;
    reg(mp + 8) = 0x80000860;
    reg(route) = 0x02000006; // preserve PRIVCFG
    reg(route + 4) = reg(route + 8) = 6;
    reg(cb(6)) = 0x0a9f00e0;
    reg(0x1800 + 6 * 4) = 1;
    reg(0x800 + 127 * 4) = 0x84021000;
    reg(0xc00 + 127 * 4) = 100;
    reg(cb(99)) = 1;
    reg(cb(99) + 0x24) = 255u << 16;
    reg(cb(99) + 0x2c) = 254u << 16;
    reg(cb(99) + 0x34) = 253;
    reg(cb(98) + 0x7f4) = 1;
    reg(cb(97) + 0x58) = 2;
    reg(usb) = 0x80;
    reg(usb + 0x30) = 0x80a000a0;
    reg(usb + 0x3c) = 0x30303030;
    memcpy(initial, regs, sizeof(regs));
}
#define QCOM_MACOS_USB_DMA_TEST
#include "../package/RadxaQ8BUsbDma.h"

uint32_t RadxaQ8BUsbDma::read(unsigned offset) const {
    assert(offset < 0xa00 || offset >= 0xc00);
    assert(offset < 0xe00 || offset >= 0x1000);
    if (offset == cb(busyBank) + kStatus && busy) { --busy; return 1; }
    if (offset == cbar(candidate) && reg(offset) == 0x1f300) return cbarReadback;
    if (readOnlyBits && offset == usb) return (reg(offset) & ~6u) | 0x0a5f0000;
    if (readOnlyBits && offset == usb + 0x10) return reg(offset) | 0x80001008;
    if (readOnlyBits && offset == usb + kFsr) return reg(offset) | 0x400;
    return reg(offset);
}

void RadxaQ8BUsbDma::clean(void *base, unsigned bytes) {
    const unsigned index = allocations - releases - 1;
    assert(index < 3 && base == memory[index] && bytes && !(bytes % PAGE_SIZE));
    cleaned[index] = true;
}

void RadxaQ8BUsbDma::write(unsigned offset, uint32_t value) {
    ++writes;
    assert(tables && cleaned[tables->index] && root == rootPa(tables->index));
    assert(slot < 128 && bank && bank <= 100 && bank != previousBank);
    const unsigned base = cb(bank), match = matchAt(slot), target = targetAt(slot);
    const uint32_t oldMatch = initial[match / 4], oldTarget = initial[target / 4];
    assert(offset == match || offset == target || offset == cbar(bank) || offset == cba2r(bank) ||
           (offset >= base && offset < base + 4096));
    if (offset == drop) {
        if (!dropAfter) { drop = ~0u; return; }
        --dropAfter;
    }
    if (offset == target) {
        // Existing streams change only CBNDX. A new stream must stay
        // invisible until after the new target has been installed.
        assert(reg(match) == oldMatch);
        if (value != oldTarget && !(value & kType)) {
            const uint32_t attributes = (oldMatch & kValid) ? oldTarget & ~255u : 0;
            assert(value == (attributes | bank));
            assert(reg(base) == 0x1027 && synced[bank] && flushedAsid[bank] == asid && !busy);
        }
        if (faultQuirk && (value & kType) == kFault) return;
        if (faultQuirk && (value & kType) == kBypass) {
            assert(!(reg(match) & kValid));
            value = (value & ~kType) | kFault;
        }
    }
    if (offset == match) {
        assert(!(oldMatch & kValid) && reg(target) == bank);
        if (value & kValid) {
            assert(value == (kValid | stream->sid) && reg(match) == stream->sid);
            assert(reg(base) == 0x1027 && synced[bank] && !busy);
            if (faultOnPublish) reg(base + kFsr) |= 2;
        } else {
            assert(value == oldMatch || value == stream->sid);
        }
    }
    if (offset == base && !value)
        assert(reg(match) == oldMatch && reg(target) == oldTarget);
    if (offset == base + kTlbiAsid) {
        assert(value && value == (reg(base + 0x24) >> 16));
        flushedAsid[bank] = value;
        synced[bank] = false;
        ++flushes;
        return;
    }
    if (offset == base + kSync) {
        assert(flushedAsid[bank] && !synced[bank]);
        synced[bank] = true;
        busyBank = bank;
        busy = delay;
        delay = 0;
        return;
    }
    if (offset == base + kFsr) reg(offset) &= ~value;
    else reg(offset) = value;
}

static uint64_t *page(uint64_t entry) {
    const uint64_t delta = (entry & ~4095ULL) - tablePa;
    assert(delta % (2 * PAGE_SIZE) < PAGE_SIZE && delta / 2 < sizeof(memory[0]));
    return memory[0] + (delta / (2 * PAGE_SIZE) * PAGE_SIZE + delta % PAGE_SIZE) / 8;
}

static void checkMap() {
    assert(reg(usb + 0x10) == 0x38001 && reg(usb + 0x30) == 0x80351c);
    assert(reg(usb + 0x24) == 0x00fc0001 && reg(usb + 0x20) == uint32_t(tablePa));
    assert(reg(usb + 0x38) == 0xff && !reg(usb + 0x3c));
    assert(reg(0x1000 + 4 * candidate) == 0x1f300 && reg(0x1800 + 4 * candidate) == 1);
    // Walk every 4 KiB in the 36-bit input space, including the firmware holes.
    for (uint64_t pa = 0; pa < (1ULL << 36); pa += 4096) {
        unsigned shift = 30;
        uint64_t entry = memory[0][pa >> shift];
        while (shift > 12 && (entry & 3) == 3) {
            shift -= 9;
            entry = page(entry)[(pa >> shift) & 511];
        }
        uint64_t expected = 0;
        if (pmap_valid_page(ppnum_t(pa / PAGE_SIZE)))
            expected = ((pa >> shift) << shift) | (shift == 12 ? 0xf43 : 0xf41);
        assert(entry == expected);
    }
}

static void reject(unsigned offset, uint32_t value, int status, unsigned sid = 0x800) {
    reset();
    reg(offset) = value;
    RadxaQ8BUsbDma dma;
    assert(dma.prepare(sid) == status && !writes && !dma.faults() && dma.restore());
}

static void checkLive(const RadxaQ8BUsbDma &dma, unsigned sid, unsigned index,
                      unsigned bank, unsigned asid, unsigned buffer) {
    assert(dma.slot == index && dma.bank == bank);
    assert(reg(matchAt(index)) == (0x80000000u | sid));
    assert((reg(targetAt(index)) & 0x300ff) == bank);
    assert(reg(cb(bank)) == 0x1027 && flushedAsid[bank] == asid);
    assert(reg(cb(bank) + 0x20) == uint32_t(rootPa(buffer)));
    assert(reg(cb(bank) + 0x24) == ((asid << 16) | (rootPa(buffer) >> 32)));
}

static void sharedFirmwareBank() {
    reset();
    RadxaQ8BUsbDma multi, prim, sec;
    assert(!multi.prepare(0x800) && !sec.prepare(0x860));
    // A failed TLB sync leaves CB96 disabled and back off the stream table.
    // Both it and ASID 252 must remain unavailable until rollback completes.
    delay = 1001;
    assert(!multi.restore() && reg(route) == 0x02000006 && !reg(usb));
    assert(!prim.prepare(0x820));
    assert(multi.previousBank == 6 && prim.previousBank == 6 && sec.previousBank == 6);
    checkLive(sec, 0x860, 10, 95, 251, 1);
    checkLive(prim, 0x820, 9, 94, 250, 2);
    assert(multi.restore() && prim.restore() && sec.restore());
    assert(!memcmp(regs, initial, sizeof(regs)));
}

static void existingRoutes() {
    reset();
    // Unrelated streams now occupy the old positions. The last reference
    // to idle CB95 disappears when the primary controller moves away.
    reg(mp) = 0x80001800;
    reg(mp + 4) = 0x80001820;
    reg(mp + 8) = 0x80001860;
    reg(matchAt(42)) = 0x80000800;
    reg(targetAt(42)) = 0x02000007;
    reg(cb(7)) = 1;
    reg(matchAt(3)) = 0x80000820;
    reg(targetAt(3)) = 0x03000000 | 95;
    reg(cb(95)) = 0xe0;
    reg(cb(95) + 0x24) = 251u << 16;
    reg(0x1800 + 4 * 95) = 1;
    reg(matchAt(126)) = 0x80000860;
    reg(targetAt(126)) = 0; // shares the firmware's CB0
    memcpy(initial, regs, sizeof(regs));

    RadxaQ8BUsbDma multi, prim, sec, duplicate;
    assert(!prim.prepare(0x820));
    assert(prim.previousBank == 95 && prim.previousSctlr == 0xe0 && prim.previousCba2r == 1);
    assert(reg(targetAt(3)) == (0x03000000 | 96));
    const unsigned before = writes;
    assert(duplicate.prepare(0x820) == -1 && duplicate.restore() && writes == before);
    assert(!multi.prepare(0x800) && multi.previousBank == 7 && multi.previousSctlr == 1);
    assert(!sec.prepare(0x860) && sec.previousBank == 0);
    checkLive(prim, 0x820, 3, 96, 252, 0);
    checkLive(multi, 0x800, 42, 94, 250, 1);
    checkLive(sec, 0x860, 126, 93, 249, 2);
    reg(cb(multi.bank) + 0x58) = 2;
    reg(cb(sec.bank) + 0x58) = 4;
    assert(!prim.faults() && multi.faults() == 2 && sec.faults() == 4);
    assert(prim.restore() && reg(targetAt(3)) == (0x03000000 | 95));
    assert(!prim.prepare(0x820) && allocations == 3 && maps == 3 && !releases);
    checkLive(prim, 0x820, 3, 96, 252, 0);
    assert(multi.restore() && sec.faults() == 4);
    assert(prim.restore() && sec.restore() && flushes == 8);
    assert(!memcmp(regs, initial, sizeof(regs)));
}

static void fillVacancies() {
    for (unsigned i = 0; i < 128; ++i) {
        if (reg(matchAt(i)) & 0x80000000u) continue;
        reg(matchAt(i)) = 0x80002000u + i;
        reg(targetAt(i)) = 0x200ff;
    }
}

static void missingRoutes() {
    for (unsigned target : {0x100ffu, 0x200ffu}) {
        reset();
        reg(mp) = 0;
        fillVacancies();
        reg(matchAt(19)) = 0;
        reg(targetAt(19)) = target;
        memcpy(initial, regs, sizeof(regs));
        RadxaQ8BUsbDma dma;
        assert(!dma.prepare() && dma.slot == 19 && dma.previousBank == RadxaQ8BUsbDma::kNoBank);
        assert(dma.restore() && !memcmp(regs, initial, sizeof(regs)));
    }
    reset();
    reg(mp) = reg(mp + 4) = reg(mp + 8) = 0;
    fillVacancies();
    RadxaQ8BUsbDma multi, prim, sec;
    assert(multi.prepare() == -3 && !writes && !allocations);
    // An invalid SMR can have stale SID, mask and route bits. Preserve the
    // exact inactive image on detach. Leave the reserved TYPE alone.
    reg(matchAt(1)) = 0;
    reg(targetAt(1)) = 0x30000;
    reg(matchAt(5)) = 0x001200e0;
    reg(targetAt(5)) = 0x03000007;
    reg(matchAt(27)) = 0;
    reg(targetAt(27)) = 0;
    reg(matchAt(77)) = 0x806;
    reg(targetAt(77)) = 0x200ff;
    faultQuirk = true;
    memcpy(initial, regs, sizeof(regs));
    assert(!multi.prepare() && !prim.prepare(0x820) && !sec.prepare(0x860));
    for (const auto *dma : {&multi, &prim, &sec}) {
        assert(dma->previousBank == RadxaQ8BUsbDma::kNoBank);
        assert(!dma->previousSctlr && !dma->previousCba2r && !dma->mismatchMask);
        assert(reg(targetAt(dma->slot)) == dma->bank);
    }
    checkLive(multi, 0x800, 5, 96, 252, 0);
    checkLive(prim, 0x820, 27, 95, 251, 1);
    checkLive(sec, 0x860, 77, 94, 250, 2);
    assert(sec.restore() && !sec.mismatchMask && multi.restore());
    checkLive(prim, 0x820, 27, 95, 251, 1);
    assert(prim.restore() && !memcmp(regs, initial, sizeof(regs)) && !releases);
}

static void routeFailures() {
    reset();
    reg(mp + 4) = reg(mp + 8) = 0;
    fillVacancies();
    constexpr unsigned match = matchAt(2), target = targetAt(2);
    reg(match) = 0x00011234;
    reg(target) = 0x02000017;
    reg(matchAt(54)) = reg(targetAt(54)) = 0;
    memcpy(initial, regs, sizeof(regs));
    RadxaQ8BUsbDma prim, sec;
    drop = target;
    assert(prim.prepare(0x820) == -9 && !memcmp(regs, initial, sizeof(regs)));
    for (unsigned skip : {0u, 1u}) {
        drop = match;
        dropAfter = skip;
        assert(prim.prepare(0x820) == -9 && prim.mismatchOffset == match);
        assert(!memcmp(regs, initial, sizeof(regs)));
    }
    assert(!prim.prepare(0x820));
    const unsigned before = writes;
    reg(match) = 0x80002010;
    assert(!prim.restore() && writes == before);
    reg(match) = 0x80000820;
    reg(target) = 7;
    assert(!prim.restore() && writes == before);
    reg(target) = candidate;
    reg(cb(99) + 0x34) = 252;
    assert(!prim.restore() && writes == before);
    reg(cb(99) + 0x34) = 253;
    drop = match;
    assert(!prim.restore() && reg(match) == 0x80000820 && reg(usb) == 0x1027);
    drop = target;
    assert(!prim.restore() && reg(match) == initial[match / 4] && reg(target) == candidate);
    // The inactive slot is still reserved while its S2CR needs a retry.
    assert(!sec.prepare(0x860));
    checkLive(sec, 0x860, 54, 95, 251, 1);
    assert(prim.restore() && sec.restore() && !memcmp(regs, initial, sizeof(regs)));

    faultOnPublish = true;
    drop = target;
    dropAfter = 1;
    assert(prim.prepare(0x820) == -10 && reg(usb) == 0x1027 && !releases);
    assert(prim.prepare(0x820) == -1 && sec.prepare(0x820) == -1);
    assert(prim.restore() && !memcmp(regs, initial, sizeof(regs)));
}

static void resourceConflicts() {
    reset();
    RadxaQ8BUsbDma dma;
    assert(dma.prepare(0xe0) == -3 && dma.prepare(0x10800) == -3 && !maps);
    reg(mp + 4) = 0;
    duringAllocation = [] { reg(matchAt(1)) = 0x80001234; };
    assert(dma.prepare(0x820) == -5 && !writes && reg(matchAt(1)) == 0x80001234);
    reset();
    // Exhaust all nonzero ASIDs while leaving an otherwise usable bank.
    for (unsigned b = 0; b < 85; ++b) {
        reg(cb(b)) = 1;
        reg(cb(b) + 0x24) = (3 * b + 1) << 16;
        reg(cb(b) + 0x2c) = (3 * b + 2) << 16;
        reg(cb(b) + 0x34) = 3 * b + 3;
    }
    RadxaQ8BUsbDma full;
    assert(full.prepare(0x860) == -5 && !writes && !allocations);
}

int main() {
    for (unsigned mib : {6144u, 12256u}) {
        reset();
        gPhysSize = uint64_t(mib) << 20;
        RadxaQ8BUsbDma dma;
        assert(!dma.slot && !dma.bank && !dma.previousBank && !dma.previousSctlr && !dma.previousCba2r);
        assert(!dma.mismatchOffset && !dma.mismatchExpected && !dma.mismatchActual && !dma.mismatchMask);
        assert(dma.restore() && !dma.faults() && !maps);
        assert(!dma.prepare() && dma.slot == 8 && dma.bank == candidate && dma.previousBank == 6);
        assert(dma.previousSctlr == 0x0a9f00e0 && dma.previousCba2r == 1);
        assert(reg(route) == (0x02000000 | candidate) && dma.prepare() == -1);
        checkMap();
        reg(usb + 0x58) = 0x80000602;
        assert(dma.faults() == 0x80000002 && dma.faults() == 0x80000002);
        reg(usb + 0x58) &= ~0x600u;
        assert(dma.restore() && dma.restore() && !dma.faults());
        assert(!memcmp(regs, initial, sizeof(regs)) && flushes == 2);
        assert(!dma.prepare() && dma.restore() && maps == 1 && allocations == 1 && !releases);
    }
    reject(0x20, 0x4c017e80, -2);
    reject(0x24, 0x6000006f, -2);
    reject(0x28, 0x5011, -2);
    reject(0, 1, -2);
    reject(0, 8, -2);
    reject(mp, 0x80010800, -3);
    reject(route, 110, -3);
    reject(route, 0x10006, -3);
    reject(route, 0x20006, -3);
    reject(route + 4, 0x30006, -3);
    reject(route + 4, 110, -3);
    reject(0x800 + 127 * 4, 0x80000800, -3);
    reject(0x800 + 127 * 4, 0x80200820, -3);
    reject(mp + 4, 0x80200800, -3, 0x820);
    reject(mp + 4, 0x80400820, -3, 0x860);
    reject(matchAt(127), 0x80000860, -3, 0x860);
    sharedFirmwareBank();
    existingRoutes();
    missingRoutes();
    routeFailures();
    resourceConflicts();
    reset();
    RadxaQ8BUsbDma dma;
    mapFailed = true;
    assert(dma.prepare() == -2);
    mapFailed = false;
    badPage = PAGE_SIZE;
    assert(dma.prepare() == -4 && releases == 1 && !writes);
    badPage = ~0u;
    delay = 1001;
    assert(dma.prepare() == -7 && !memcmp(regs, initial, sizeof(regs)));
    assert(strstr(diagnostic, "expected=0 actual=1"));
    drop = usb + 0x24;
    assert(dma.prepare() == -6 && !memcmp(regs, initial, sizeof(regs)));
    assert(strstr(diagnostic, "TTBR mismatch off=") && !strstr(diagnostic, "fc0001"));
    assert(dma.mismatchOffset == usb + 0x24 && !dma.mismatchExpected &&
           !dma.mismatchActual && !dma.mismatchMask);
    drop = usb + 0x10;
    assert(dma.prepare() == -6 && !memcmp(regs, initial, sizeof(regs)));
    assert(strstr(diagnostic, "expected=38001 actual=0"));
    assert(dma.mismatchOffset == usb + 0x10 && dma.mismatchExpected == 0x38001 &&
           !dma.mismatchActual && dma.mismatchMask == 0x38017);
    cbarReadback = 0x14300;
    assert(dma.prepare() == -6 && !memcmp(regs, initial, sizeof(regs)));
    assert(strstr(diagnostic, "expected=1f300 actual=14300"));
    cbarReadback = 0x2f300;
    assert(dma.prepare() == -6 && !memcmp(regs, initial, sizeof(regs)));
    cbarReadback = 0x1f300;
    drop = route;
    assert(dma.prepare() == -9 && !memcmp(regs, initial, sizeof(regs)));
    assert(!dma.prepare());
    assert(!dma.mismatchOffset && !dma.mismatchExpected && !dma.mismatchActual && !dma.mismatchMask);
    reg(route + 4) = candidate;
    const unsigned before = writes;
    assert(!dma.restore() && writes == before);
    reg(route + 4) = 6;
    drop = route;
    assert(!dma.restore() && reg(usb) == 0x1027);
    delay = 1001;
    assert(!dma.restore() && reg(route) == 0x02000006 && !reg(usb));
    assert(dma.mismatchOffset == route && dma.mismatchExpected == 0x02000006 &&
           dma.mismatchActual == (0x02000000 | candidate) && dma.mismatchMask == ~0u);
    assert(dma.restore() && !memcmp(regs, initial, sizeof(regs)));
    reset();
    for (unsigned b = 1; b < 110; ++b) if (b != 6) reg(cb(b)) = 1;
    RadxaQ8BUsbDma full;
    assert(full.prepare() == -5 && !writes);
    for (unsigned value : {0x10000u, 0x1f000u, 0xab01f300u}) {
        reset();
        readOnlyBits = true;
        cbarReadback = value;
        RadxaQ8BUsbDma masked;
        assert(!masked.prepare() && !masked.faults() && masked.restore() && !diagnostic[0]);
    }
    puts("Q8B USB DMA PASS");
}
