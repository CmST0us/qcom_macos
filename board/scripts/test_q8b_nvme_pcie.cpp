// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host register model. All PAs and VAs below are keys, never dereferenced.
#include "../package/Q8BNvmePcie.h"
#include "../package/Q8BNvmeHost.h"
#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace {
constexpr uint64_t clocks = 0x100000, portRegs = 0x1c20000;
constexpr uint64_t firmware = 0x500000000ULL, function = 0x500100000ULL;
constexpr uint64_t switchPort = 0x500218000ULL, ssd = 0x500300000ULL;
constexpr uint64_t firstMem = 0x510000000ULL, largeMem = 0x520000000ULL;
constexpr uint64_t bias = 0x2000000000ULL, pool = 0x17ffc0000ULL;
constexpr uint32_t poolBytes = 0x80000, enabled = 1u << 31;
constexpr uint64_t tlmm = 0xf184000;
constexpr unsigned PAGE_SIZE = 16384;
uint64_t gPhysBase = 0x100000000ULL, gPhysSize = 0x2fe000000ULL;
using ppnum_t = uint32_t;

struct Model {
    std::map<uint64_t, uint32_t> words;
    std::map<uint64_t, unsigned> checked;
    std::string log;
    uint64_t root, mmio, bus, badMap, badVa, hole, drop, pa;
    uint64_t endpoint;
    unsigned bytes, maps, writes, probes, epReads, barReads, starts, waits, retries, pending;
    unsigned el;
    bool stuck, reenter, loseLink, staleRoute, losePage, failEnable, dropRoot, staleBar, badSize, narrow;

    uint32_t &operator[](uint64_t addr) { return words[addr]; }

    void put64(uint64_t addr, uint64_t value) {
        words[addr] = uint32_t(value);
        words[addr + 4] = uint32_t(value >> 32);
    }

    void atu(unsigned off, uint32_t type, uint32_t ctrl, uint64_t base,
             uint64_t limit, uint64_t target) {
        const auto address = root + off;
        words[address] = type;
        words[address + 4] = ctrl;
        put64(address + 8, base);
        words[address + 0x10] = uint32_t(limit);
        words[address + 0x20] = uint32_t(limit >> 32);
        put64(address + 0x14, target);
    }

    void seed(bool highBar, bool lowRoot) {
        endpoint = function;
        root = lowRoot ? 0x3c000000 : firmware;
        bus = highBar ? largeMem + 0x10000 : 0x40104000;
        mmio = highBar ? bus : firstMem + 0x104000;
        el = 1;
        words[clocks + 0x9d004] = 0xf822f001;
        words[clocks + 0x52010] = 0x7c00;
        words[clocks + 0x9d024] = enabled | 2;
        words[clocks + 0x6b1b8] = 0xa0000001;
        words[clocks + 0xbf13c] = enabled | 3;
        words[portRegs] = lowRoot ? 0x6000361c : 0xe400361c;
        words[portRegs + 0x1000] = 4;
        words[portRegs + 0x1b0] = 0x114;
        words[portRegs + 0x3d4] = 0x80;
        put64(portRegs + 0x350, root);
        put64(portRegs + 0x634, root + 0x1000);
        put64(portRegs + 0x358, lowRoot ? 1ULL << 63 : 0x20000000000ULL);
        put64(portRegs + 0x380, root);
        for (unsigned off : {0x360u, 0x370u}) {
            put64(portRegs + off, root + 0x1000);
            put64(portRegs + off + 8, root + 0xfffff);
        }
        words[root] = 0x010e17cb;
        words[root + 4] = 0xa5100146;
        words[root + 8] = 0x06040001;
        words[root + 0xc] = 0x10000;
        words[root + 0x18] = 0x00010100;
        words[root + 0x20] = 0x40104000;
        words[root + 0x24] = 0x20012001;
        words[root + 0x28] = words[root + 0x2c] = 5;
        words[root + 0x70] = 0x01420010;
        words[root + 0x80] = 0x30430042;
        atu(0x1200, 5, 0x90000000, firmware + 0x200000, firstMem - 1, 0);
        atu(0x1400, 4, 0x90000000, function, function + 0xfffff, 0);
        atu(0x1800, 0, enabled, firstMem, largeMem - 1, 0x40000000);
        atu(0x1e00, 0, enabled, largeMem, 0x5ffffffffULL, largeMem);
        words[function] = 0xa80b144d;
        words[function + 4] = 0xc5100146;
        words[function + 8] = 0x01080202;
        put64(function + 0x10, bus | 4);
        words[function + 0x34] = 0x40;
        words[function + 0x40] = 0x00035001;
        words[function + 0x50] = 0x00816005;
        words[function + 0x60] = 0x80078011;
        words[function + 0x80] = 0x00020010;
        words[function + 0x88] = 0x2020;
        words[function + 0x90] = 0x10430040;
        words[mmio] = 0x01010fff;
        words[mmio + 4] = 0x00200020;
        words[mmio + 8] = 0x10400;
        words[mmio + 0x14] = 0x460001;
        words[mmio + 0x1c] = 1;
    }

    void switched() {
        // Q8B 260818, port 2 Gen2 x1, ASM1182 port 3 and WD SN530.
        endpoint = ssd;
        bus = 0x40000000;
        mmio = firstMem;
        words[portRegs] = 0x6400361c;
        words[portRegs + 0x40] = 0x900;
        words[portRegs + 0x3d4] = 10;
        words[root + 4] = 0x100007;
        put64(root + 0x10, 0x520000004ULL);
        words[root + 0x18] = 0x040100;
        words[root + 0x20] = 0x40004000;
        words[root + 0x80] = 0x3012004a;
        for (unsigned slot : {0x1200u, 0x1800u, 0x1e00u}) words[root + slot + 4] = 0;
        atu(0x1000, 0, enabled, firstMem, largeMem - 1, bus);
        atu(0x1200, 0, enabled, largeMem, 0x53fffffffULL, largeMem);
        atu(0x1a00, 5, 0x90000000, firmware + 0x200000, firstMem - 1, 0);
        for (uint64_t bridge : {function, switchPort}) {
            words[bridge] = 0x11821b21;
            words[bridge + 4] = 0x100007;
            words[bridge + 8] = 0x06040000;
            words[bridge + 0xc] = 0x10000;
            put64(bridge + 0x10, 0);
            words[bridge + 0x18] = bridge == function ? 0x040201 : 0x030302;
            words[bridge + 0x20] = 0x40004000;
            words[bridge + 0x80] = bridge == function ? 0x0052c010 : 0x0162c010;
            words[bridge + 0x8c] = bridge == function ? 0x0043dc12 : 0x0373dc12;
            words[bridge + 0x90] = bridge == function ? 0x10120042 : 0x70120042;
        }
        words[ssd] = 0x500715b7;
        words[ssd + 4] = 0x00100007;
        words[ssd + 8] = 0x01080201;
        put64(ssd + 0x10, bus | 4);
        put64(ssd + 0x20, 0x40004004);
        words[ssd + 0x34] = 0x80;
        words[ssd + 0x80] = 0x00039001;
        words[ssd + 0x84] = 8;
        words[ssd + 0x90] = 0x008ab005;
        words[ssd + 0xb0] = 0x0010c011;
        words[ssd + 0xc0] = 0x00020010;
        words[ssd + 0xc8] = 0x2910;
        words[mmio] = 0x140103ff;
        words[mmio + 4] = 0x30;
        words[mmio + 8] = 0x10400;
        words[mmio + 0x14] = 0x460001;
        words[mmio + 0x1c] = 1;
    }

    bool exact() const {
        if (checked.size() != bytes / PAGE_SIZE) return false;
        for (uint64_t addr = pa; addr < pa + bytes; addr += PAGE_SIZE)
            if (!checked.count(addr) || checked.at(addr) < 2) return false;
        return true;
    }

    void access(uint64_t base, unsigned off) {
        if (base == clocks) return;
        if (base == tlmm) {
            assert((off & 0xfff) <= 4);
            assert(off / 4096 == 3 || off / 4096 == 10 || off / 4096 == 11 || off / 4096 == 13);
            return;
        }
        assert(words[clocks + 0x9d004] & enabled);
        if (base == portRegs) return;
        assert(!(words[portRegs + 0x1b0] & 0x800));
        if (base == root) return;
        assert(words[root + 0x80] & (1u << 29));
        assert(words[root + 0x1404] & enabled);
        if (base == endpoint) {
            ++epReads;
            return;
        }
        if (endpoint == ssd && (base == function || base == switchPort)) return;
        assert(base == mmio && off < 0x1000);
        assert((words[root + 4] & 2) && (words[endpoint + 4] & 2));
        assert(words[endpoint + 0x10] == uint32_t(bus | (narrow ? 0 : 4)));
        assert(narrow || words[endpoint + 0x14] == bus >> 32);
        assert(words[root + (endpoint == ssd ? 0x1004 : bus < largeMem ? 0x1804 : 0x1e04)] == enabled);
        ++barReads;
    }

    void write(uint64_t base, unsigned off, uint32_t value, bool half) {
        access(base, off);
        ++writes;
        const uint64_t addr = base + off;
        if (addr == drop) return;
        if (endpoint == ssd && (base == function || base == switchPort)) {
            assert(half && off == 4 && (value ^ uint16_t(words[addr])) == 4);
            if (value & 4) {
                assert(exact() && !(words[ssd + 4] & 4) && !(words[root + 4] & 4));
                assert(!(words[mmio + 0x14] & 1) && !(words[mmio + 0x1c] & 1));
            }
            words[addr] = (words[addr] & 0xffff0000) | value;
            return;
        }
        if ((base == endpoint || base == root) && off == 4) {
            assert(half && !((value ^ words[addr]) & 0xfbf9));
            if (value & 4) {
                assert(exact() && (value & 2) && !(words[mmio + 0x14] & 1));
                assert(!(words[mmio + 0x1c] & 1) && (words[portRegs + 0x3d4] & 10) == 10);
                assert(!(words[endpoint + 0x50] & 0x10000) && !(words[endpoint + 0x60] & enabled));
                if (base == root) {
                    assert(!(words[endpoint + 4] & 4));
                    if (dropRoot) return;
                } else {
                    assert((words[root + 4] & 6) == 6);
                    if (endpoint == ssd)
                        assert((words[function + 4] & 4) && (words[switchPort + 4] & 4));
                    ++starts;
                    if (failEnable) return;
                    if (loseLink) {
                        words[root + 0x80] = 0;
                        words[portRegs + 0x1b0] = 0x101;
                    }
                    if (staleBar) words[mmio + 8] = UINT32_MAX;
                }
            }
            words[addr] = (words[addr] & 0xffff0000) | value;
            return;
        }
        if (half) {
            assert(base == function && (off == 0x52 || off == 0x62));
            assert(!(words[function + 4] & 4));
            words[addr - 2] = (words[addr - 2] & 0xffff) | (value << 16);
            return;
        }
        assert(!(words[endpoint + 4] & 4) && !(words[root + 4] & 4));
        if (base == endpoint) {
            assert(!(words[endpoint + 4] & 2) && !pending);
            assert(off == 0x10 || (!narrow && off == 0x14));
            if (off == 0x10 && value == UINT32_MAX) {
                ++probes;
                value = (badSize ? 0xffffe000 : 0xffffc000) | (narrow ? 0 : 4);
            }
        } else if (base == portRegs) {
            assert(off == 0x3d4 && value == 0x8a);
        } else {
            assert(base == mmio && off == 0x14 && !value);
            if (!stuck) words[mmio + 0x1c] = 0;
            if (staleRoute) words[root + 0x1814] += 0x10000;
            if (losePage) hole = pa + PAGE_SIZE;
        }
        words[addr] = value;
    }
} model;

unsigned exceptionLevel() { return model.el; }
bool pmap_valid_page(ppnum_t pn) {
    const uint64_t addr = uint64_t(pn) * PAGE_SIZE;
    assert(addr >= model.pa && addr < model.pa + model.bytes);
    ++model.checked[addr];
    return addr != model.hole;
}
uintptr_t ml_static_ptovirt(uint64_t pa) { return pa + bias; }
uint64_t ml_vtophys(uintptr_t va) { return va - bias == model.badVa ? 0 : va - bias; }

struct Q8BPcieWindow {
    uintptr_t va;
    unsigned length;
    bool open(uint64_t pa, unsigned bytes) {
        assert(!va);
        assert((pa == tlmm && bytes == 0xe000) || (pa == clocks && bytes == 0xc0000) ||
               (pa == portRegs && bytes == 0x3000) ||
               (pa == model.root && bytes == 8192) ||
               ((pa == function || pa == switchPort || pa == ssd) && bytes == 4096) ||
               (pa == model.mmio && bytes == 8192));
        ++model.maps;
        if (pa == model.badMap) return false;
        va = pa + bias;
        length = bytes;
        return true;
    }
    uint32_t read(unsigned off) const {
        assert(va && off + 4 <= length && !(off & 3));
        const uint64_t base = va - bias;
        model.access(base, off);
        if (base == function && !off && model.retries) {
            --model.retries;
            return 0xffff0001;
        }
        if (base == function && off == 0x88 && model.pending) {
            --model.pending;
            return 1u << 21;
        }
        return model[base + off];
    }
    void write(unsigned off, uint32_t value) {
        assert(va && off + 4 <= length && !(off & 3));
        model.write(va - bias, off, value, false);
    }
    void write16(unsigned off, uint16_t value) {
        assert(va && off + 2 <= length && !(off & 1));
        model.write(va - bias, off, value, true);
    }
};

void IOSleep(unsigned ms) {
    assert(ms == 1 && ++model.waits < 1024);
    if (model.reenter) {
        model.reenter = false;
        assert(!q8b_nvme_pcie_start(pool, poolBytes));
    }
}

extern "C" void q8b_nvme_log(const char *fmt, ...) {
    char line[400];
    va_list args;
    va_start(args, fmt);
    const int count = std::vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    assert(count > 0 && size_t(count) < sizeof(line));
    assert(!std::strncmp(line, "[q8b-nvme-pcie] ", 16));
    model.log += line;
}

} // namespace

void IODelay(unsigned);
#define Q8B_NVME_PCIE_TEST
#include "../package/Q8BNvmePcie.cpp"

namespace {
void setup(bool highBar = false, bool lowRoot = false) {
    model = {};
    port = {};
    model.seed(highBar, lowRoot);
}

uintptr_t start(uint64_t pa = pool, unsigned bytes = poolBytes) {
    model.pa = pa;
    model.bytes = bytes;
    return q8b_nvme_pcie_start(pa, bytes);
}

void success() {
    for (bool highBar : {true, false}) {
        for (bool lowRoot : {true, false}) {
            setup(highBar, lowRoot);
            model.reenter = true;
            model.retries = 2;
            model.pending = 3;
            if (lowRoot) {
                model[model.root + 8] = 0xff000000;
                model[portRegs + 0x1b0] = 0x111;
                model[model.root + 0x80] = 0x20110000;
                model.atu(0x1400, 4, enabled, function, function + 0xfffff, 1u << 24);
            }
            assert(start() == model.mmio + bias);
            assert(model.exact() && model.starts == 1 && model.probes == 1);
            assert(!model.reenter && model.waits == 4);
            assert(model[function + 4] == 0xc5100546 && model[model.root + 4] == 0xa5100146);
            assert(model[function + 0x50] == 0x00806005 && model[function + 0x60] == 0x00078011);
            assert(model.log.find("EL1 smmu=QHEE dma=bus-pa") != std::string::npos);
            assert(model.log.find("ready dma=direct") != std::string::npos);
            const unsigned writes = model.writes;
            assert(start() == model.mmio + bias);
            assert(!q8b_nvme_pcie_start(pool + PAGE_SIZE, poolBytes));
            assert(!q8b_nvme_pcie_start(pool, PAGE_SIZE));
            assert(model.writes == writes && model.starts == 1);
            model.hole = pool;
            assert(!start());
        }
    }
    for (uint64_t pa : {0x90004000ULL, 0xffffc000ULL, 0x13fffc000ULL, 0x3fde00000ULL}) {
        for (unsigned bytes : {PAGE_SIZE, 2u << 20}) {
            setup();
            model[model.mmio + 4] |= 8; // CQ1 at 0x1c00.
            model[model.mmio + 0x14] = model[model.mmio + 0x1c] = 0;
            model.atu(0x1100, 1u << 13, enabled, 0, 0xfffffffffULL, 0);
            assert(start(pa, bytes) == model.mmio + bias && model.exact());
        }
    }
    // A non-extended iATU bank derives the high limit from UPPER_BASE.
    // Firmware may use only a 4 KiB CFG0 bank to address 01:00.0.
    setup();
    model.atu(0x1400, 4, enabled, function, function + 4095, 1u << 24);
    for (unsigned offset : {0x1220u, 0x1420u, 0x1820u, 0x1e20u})
        model[firmware + offset] = 0;
    assert(start() == model.mmio + bias);
    assert(model.log.find("inbound=direct") != std::string::npos);
    setup();
    model.narrow = true;
    model[function + 0x10] = uint32_t(model.bus);
    model[function + 0x14] = 0x40200000;
    assert(start() == model.mmio + bias && model[function + 0x14] == 0x40200000);
}

void invalidRanges() {
    setup();
    for (unsigned bytes : {0u, 1u, PAGE_SIZE - 1, PAGE_SIZE + 1, (2u << 20) + PAGE_SIZE, UINT32_MAX})
        assert(!start(pool, bytes));
    for (uint64_t pa : {0ULL, 0x7fffc000ULL, 0xc61fc000ULL, 0xc6200000ULL, 0xc85fc000ULL,
                        0x100000001ULL, 0x3fdffc000ULL, 0x400000000ULL, 0xffffffffffffc000ULL})
        assert(!start(pa));
    model.hole = pool + poolBytes - PAGE_SIZE;
    assert(!start() && !model.maps && !model.writes && !model.starts);
}

void switchedController() {
    // Firmware can clear BME on any PCI-to-PCI bridge at ExitBootServices.
    for (unsigned disabled = 0; disabled != 4; ++disabled) {
        setup();
        model.switched();
        model[firmware + 4] = 0x100003;
        if (disabled & 1) model[function + 4] &= ~4u;
        if (disabled & 2) model[switchPort + 4] &= ~4u;
        assert(start() == firstMem + bias);
        assert(model[function + 4] == 0x100007 && model[switchPort + 4] == 0x100007);
        model[switchPort + 4] &= ~4u;
        assert(!start() && model.starts == 1);
    }
    for (uint64_t failed : {function, switchPort, firmware}) {
        setup();
        model.switched();
        for (uint64_t bridge : {function, switchPort, firmware}) model[bridge + 4] = 0x100003;
        model.drop = failed + 4;
        assert(!start() && !model.starts);
        for (uint64_t bridge : {function, switchPort, firmware}) assert(model[bridge + 4] == 0x100003);
    }
    setup();
    model.switched();
    model[function + 4] &= ~4u;
    model.failEnable = true;
    assert(!start() && !(model[firmware + 4] & 4));
    assert(model[function + 4] == 0x100003 && model[switchPort + 4] == 0x100007);

    setup();
    model.switched();
    assert(start() == firstMem + bias);
    assert(model.exact() && model.starts == 1 && model.probes == 1);
    assert(model.log.find("ASM1182 CFG1") != std::string::npos);
    assert(model[ssd + 0x10] == 0x40000004 && model[ssd + 0x20] == 0x40004004);
    assert(model[ssd + 4] == 0x100407);
    assert(start() == firstMem + bias && model.starts == 1);
    model[switchPort + 0x90] &= ~(1u << 29);
    assert(!start());
    for (uint64_t target : {function, switchPort}) {
        for (unsigned offset : {0u, 4u, 8u, 0xcu, 0x18u, 0x20u, 0x80u, 0x90u}) {
            setup();
            model.switched();
            model[target + offset] = 0;
            assert(!start() && !model.starts && !model.barReads);
        }
    }
    for (unsigned offset : {0x1a00u, 0x1a04u, 0x1a08u, 0x1a0cu, 0x1a10u, 0x1a14u, 0x1a18u}) {
        setup();
        model.switched();
        model[firmware + offset] ^= 1;
        assert(!start() && !model.epReads && !model.starts);
    }
    setup();
    model.switched();
    model[firmware + 0x1a10] = 0x2fffff;
    assert(!start() && !model.epReads);
    setup();
    model.switched();
    model[switchPort + 0x10] = 0x40000000;
    assert(!start() && !model.barReads);
}

void reject(const char *stage) {
    assert(!start());
    if (model.log.find(std::string("failed at=") + stage + "\n") == std::string::npos) {
        std::fprintf(stderr, "expected refusal at %s, observed\n%s", stage, model.log.c_str());
        assert(false);
    }
    assert(!model.starts);
}

void invalidResources() {
    for (uint64_t pa : {clocks, portRegs, firmware, function, firstMem + 0x104000}) {
        setup();
        model.badMap = pa;
        assert(!start() && !model.starts);
        setup();
        model.badVa = pa;
        assert(!start() && !model.starts);
    }
    setup();
    model.badVa = model.mmio + 8191;
    reject("bar-route");
    setup();
    model[clocks + 0x9d004] = 0;
    reject("power/clocks");
    assert(model.log.find("vcc135=") != std::string::npos && model.log.find("perst143=") != std::string::npos);
    assert(model.maps == 2 && !model.writes);
    setup();
    model[clocks + 0x8c034] = enabled;
    reject("power/clocks");
    assert(!model.epReads && !model.writes);
    setup();
    model[clocks + 0x52010] = 0;
    reject("power/clocks");
    for (uint32_t state : {0u, 0x11u, 0x911u, 0x104u, UINT32_MAX}) {
        setup();
        model[portRegs + 0x1b0] = state;
        reject("parf/ltssm");
        assert(!model.epReads && !model.writes);
    }
    for (unsigned off : {0x350u, 0x354u, 0x358u, 0x634u, 0x638u, 0x1000u, 0x40u}) {
        setup();
        model[portRegs + off] ^= 1;
        reject("parf/ltssm");
    }
    for (unsigned off : {0u, 8u, 12u, 0x18u, 0x70u, 0x80u}) {
        setup();
        model[firmware + off] = UINT32_MAX;
        reject("root/link");
        assert(!model.epReads);
    }
    for (unsigned off : {0x1400u, 0x1404u, 0x1408u, 0x140cu, 0x1410u, 0x1414u, 0x1418u}) {
        setup();
        model[firmware + off] ^= 1;
        reject("cfg0");
        assert(!model.epReads);
    }
    setup();
    model.atu(0x1c00, 4, 0x90000000, function, function + 0xfffff, 0);
    reject("cfg0");
    setup();
    model.put64(portRegs + 0x378, function);
    reject("cfg0");
    setup();
    model.put64(portRegs + 0x360, model.mmio);
    model.put64(portRegs + 0x368, model.mmio + 8191);
    reject("bar-route");
    assert(!model.barReads);
    setup();
    model.atu(0x1100, 0, enabled, pool, pool + poolBytes - 1, pool + 0x100000);
    reject("inbound-dma");
    setup();
    model.atu(0x1f00, 0, enabled, pool, pool + 4095, pool);
    reject("inbound-dma");
    for (unsigned off : {0x1800u, 0x1804u, 0x180cu, 0x1814u, 0x1818u}) {
        setup();
        model[firmware + off] ^= 1;
        reject(off == 0x1814 ? "cfg0" : "bar-route");
        assert(!model.barReads);
    }
    setup();
    model.atu(0x1c00, 0, enabled, model.mmio + 4096, model.mmio + 8191, model.bus + 4096);
    reject("bar-route");
    setup();
    model[firmware + 0x1810] = uint32_t(model.mmio + 4095);
    reject("bar-route");
    setup();
    model[firmware + 0x20] = 0x40004000;
    reject("bar-route");
    setup(true);
    model[firmware + 0x2c] = 4;
    reject("bar-route");
    setup();
    model[firmware + 0x10] = uint32_t(model.bus);
    reject("bar-route");
}

void invalidEndpoint() {
    setup();
    model.retries = 101;
    reject("endpoint-id");
    assert(model.waits == 100);
    for (uint32_t cls : {0x01080101u, 0x02000000u, 0x06040000u, UINT32_MAX}) {
        setup();
        model[function + 8] = cls;
        reject("nvme/master");
        assert(model[function + 4] == 0xc5100146 && !model.probes);
    }
    setup();
    model[function + 0xc] = 0x800000;
    reject("nvme/master");
    setup();
    model[function + 0x34] = 0x20;
    reject("cap-pointer");
    setup();
    model[function + 0x40] = 0x4001;
    reject("power-cap");
    setup();
    model[function + 0x40] = 0x4041;
    reject("pcie-cap");
    setup();
    model[function + 4] &= ~(1u << 20);
    reject("cap-list");
    setup();
    model.drop = function + 0x62;
    reject("msi");
    setup();
    model[function + 0x80] = 0x00420010;
    reject("pcie-type");
    setup();
    model[function + 0x44] = 3;
    reject("power-state");
    setup();
    model.pending = 120;
    reject("drain");
    assert(!model.probes && model.waits == 100 && !(model[firmware + 4] & 4));
    setup();
    model.badSize = true;
    reject("bar-size/restore");
    assert(model[function + 0x10] == 0x40104004 && !model[function + 0x14]);
    setup();
    model[function + 0x10] |= 1;
    reject("bar-type");
    setup();
    model[function + 0x14] = 3;
    reject("bar-aperture");
    setup();
    model.drop = portRegs + 0x3d4;
    reject("decode");
    assert(!model.barReads);
    for (unsigned off : {0u, 4u, 8u, 0x14u, 0x1cu}) {
        setup();
        model[model.mmio + off] = UINT32_MAX;
        reject("nvme-registers");
    }
    setup();
    model[model.mmio + 4] |= 9; // CQ1 beyond the host's second 4 KiB page.
    reject("nvme-registers");
    setup();
    model.stuck = true;
    reject("disable-timeout");
    assert(!model.starts);
}

void dmaPolicy() {
    for (unsigned el : {0u, 2u, 3u}) {
        setup();
        model.el = el;
        assert(!start() && !model.maps && !model.writes && model.checked.empty());
        assert(model.log.find("sid=20100") != std::string::npos);
    }
    setup();
    model.badVa = pool + PAGE_SIZE;
    reject("dma-range");
    assert(!model.maps);
    setup();
    model.losePage = true;
    reject("pre-master");
    setup();
    model.staleRoute = true;
    reject("disable-link");
    setup();
    model.dropRoot = true;
    reject("master");
    for (auto field : {&Model::failEnable, &Model::staleBar, &Model::loseLink}) {
        setup();
        model.*field = true;
        assert(!start() && model.starts == 1 && !(model[firmware + 4] & 4));
        assert(model.loseLink || !(model[function + 4] & 4));
        assert(!start() && model.starts == 1);
    }
}
} // namespace

int main() {
    success();
    switchedController();
    invalidRanges();
    invalidResources();
    invalidEndpoint();
    dmaPolicy();
    std::puts("PASS Q8B J3 direct and ASM1182 handoff, iATU, BAR0, EL1 DMA bounds and BME ordering");
}
