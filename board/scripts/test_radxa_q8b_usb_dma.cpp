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
constexpr unsigned cb(unsigned b) { return (128 + b) << 12; }
constexpr unsigned usb = cb(candidate);
constexpr uint64_t tablePa = 0x144000000ULL;
unsigned long gPhysBase = 0x101000000ULL, gPhysSize = 12256UL << 20;
uint32_t regs[0x100000 / 4], initial[0x100000 / 4];
alignas(PAGE_SIZE) uint64_t memory[32768];
unsigned maps, allocations, releases, writes, flushes, drop, busy, delay, badPage;
bool mapFailed, cleaned;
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
    static IOBufferMemoryDescriptor *withOptions(unsigned flags, unsigned bytes, unsigned alignment) {
        static IOBufferMemoryDescriptor buffer;
        assert(flags == 7 && alignment == PAGE_SIZE && bytes <= sizeof(memory));
        ++allocations;
        memset(memory, 0x55, sizeof(memory));
        return &buffer;
    }
    void *getBytesNoCopy() { return memory; }
    void release() { ++releases; }
    uint64_t getPhysicalSegment(unsigned offset, size_t *length, unsigned flags) {
        assert(flags == kIOMemoryMapperNone && offset < sizeof(memory));
        *length = offset == badPage ? 4095 : PAGE_SIZE - offset % PAGE_SIZE;
        return tablePa + 2 * PAGE_SIZE * (offset / PAGE_SIZE) + offset % PAGE_SIZE;
    }
};

void IODelay(unsigned us) { assert(us == 10); }

void reset() {
    memset(regs, 0, sizeof(regs));
    maps = allocations = releases = writes = flushes = busy = delay = 0;
    drop = badPage = ~0u;
    mapFailed = cleaned = false;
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
    if (offset == usb + kStatus && busy) { --busy; return 1; }
    if (offset == cbar(candidate) && reg(offset) == 0x1f300) return cbarReadback;
    if (readOnlyBits && offset == usb) return (reg(offset) & ~6u) | 0x0a5f0000;
    if (readOnlyBits && offset == usb + 0x10) return reg(offset) | 0x80001008;
    if (readOnlyBits && offset == usb + kFsr) return reg(offset) | 0x400;
    return reg(offset);
}

void RadxaQ8BUsbDma::clean(void *base, unsigned bytes) {
    assert(base == memory && bytes && !(bytes % PAGE_SIZE));
    cleaned = true;
}

void RadxaQ8BUsbDma::write(unsigned offset, uint32_t value) {
    ++writes;
    assert(cleaned);
    assert(offset == ::route || offset == cbar(candidate) || offset == cba2r(candidate) ||
           (offset >= usb && offset < usb + 4096));
    if (offset == drop) { drop = ~0u; return; }
    if (offset == ::route && value != initial[offset / 4])
        assert(reg(usb) == 0x1027 && flushes && !busy);
    if (offset == usb && value == 0) assert(reg(::route) == initial[::route / 4]);
    if (offset == usb + kTlbiAsid) { assert(value == 252); ++flushes; return; }
    if (offset == usb + kSync) { busy = delay; delay = 0; return; }
    if (offset == usb + kFsr) reg(offset) &= ~value;
    else reg(offset) = value;
}

static uint64_t *page(uint64_t entry) {
    const uint64_t delta = (entry & ~4095ULL) - tablePa;
    assert(delta % (2 * PAGE_SIZE) < PAGE_SIZE && delta / 2 < sizeof(memory));
    return memory + (delta / (2 * PAGE_SIZE) * PAGE_SIZE + delta % PAGE_SIZE) / 8;
}

static void checkMap() {
    assert(reg(usb + 0x10) == 0x38001 && reg(usb + 0x30) == 0x80351c);
    assert(reg(usb + 0x24) == 0x00fc0001 && reg(usb + 0x20) == uint32_t(tablePa));
    assert(reg(usb + 0x38) == 0xff && !reg(usb + 0x3c));
    assert(reg(0x1000 + 4 * candidate) == 0x1f300 && reg(0x1800 + 4 * candidate) == 1);
    // Walk every 4 KiB in the 36-bit input space, including the firmware holes.
    for (uint64_t pa = 0; pa < (1ULL << 36); pa += 4096) {
        unsigned shift = 30;
        uint64_t entry = memory[pa >> shift];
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

static void reject(unsigned offset, uint32_t value, int status) {
    reset();
    reg(offset) = value;
    RadxaQ8BUsbDma dma;
    assert(dma.prepare() == status && !writes && !dma.faults() && dma.restore());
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
    reject(mp, 0x80010800, -3);
    reject(mp, 0, -3);
    reject(route, 7, -3);
    reject(route, 0x10006, -3);
    reject(0x800 + 127 * 4, 0x80000800, -3);
    reject(0x800 + 127 * 4, 0x80200820, -3);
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
