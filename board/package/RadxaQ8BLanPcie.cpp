// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B PCIe3a -> TC9563 switch -> two XGMAC physical functions.
// Geometry: board DT and Linux 7.0.11+ PCI configuration on the Q8B.
// ECAM and AXI translation: radxa/kernel d054b30a, pcie-designware-host.c
// and tc956x_pci.c. Only the internal switch port (02:03.0) is addressed.
#include "RadxaQ8BLanPcie.h"
#ifndef RADXA_Q8B_LAN_PCIE_TEST
#include "RadxaQ8BLanLink.h"
#include "RadxaQ8BPcieWindow.h"
#endif
#include "RadxaQ8BPcieOutbound.h"

namespace {
using Window = RadxaQ8BPcieWindow;
using Route = RadxaQ8BPcieOutbound<Window>;
constexpr uint64_t ecam = 0x480000000ULL;
constexpr uint64_t mem = 0x490000000ULL;
constexpr uint32_t bus = 0x40000000;
constexpr uint32_t switchID = 0x06231179;
constexpr uint32_t portID = 0x02201179;
constexpr uint16_t decode = 2, busMaster = 4, noIntx = 1u << 10;
constexpr uint32_t bridgeWindow = 0x41404000;
constexpr Route cfg0{ecam + 0x100000, 0x100000, 0, 4, 1u << 28};
constexpr Route cfg1{ecam + 0x200000, 0x200000, 0, 5, 1u << 28};
constexpr Route mmio{mem, 0x1500000, bus, 0, 0};
struct Aperture {
    uint32_t offset, size, spacing;
    constexpr uint32_t address(unsigned port) const { return bus + offset + spacing * port; }
};
// Reserve the same gaps as the board's PCI allocator for the disabled VFs.
constexpr Aperture bars[] = {
    {0x1400000, 0x4000, 0x10000},
    {0x1000000, 0x80000, 0x200000},
    {0, 0x200000, 0x800000},
};
Window root, upstream, downstream, pf[2], bridge, regs[2];
unsigned cfg0Slot, cfg1Slot, memorySlot;
bool prepared;
const char *bridgeFailure;

bool fail(const char *where) {
    bridgeFailure = where;
    IOLog("[q8b-lan] bridge=0 at=%s\n", where);
    return false;
}

bool writeCheck(Window &window, unsigned offset, uint32_t value) {
    window.write(offset, value);
    const uint32_t got = window.read(offset);
    if (got == value) return true;
    IOLog("[q8b-lan] readback=%x got=%x want=%x\n", offset, got, value);
    return false;
}

// Never write back PCI_STATUS (the upper half contains write-one-to-clear bits).
bool command(Window &window, uint16_t mask, uint16_t value) {
    if (&window != &root && !radxa_q8b_lan_link_up()) return false;
    const uint16_t old = static_cast<uint16_t>(window.read(4));
    if (old == UINT16_MAX) return false;
    const uint16_t next = (old & ~mask) | value;
    if (old != next) window.write16(4, next);
    const auto got = static_cast<uint16_t>(window.read(4));
    if (got == next) return true;
    IOLog("[q8b-lan] command=%x want=%x\n", got, next);
    return false;
}

bool identity(const Window &window, uint32_t expected, bool isBridge) {
    for (unsigned i = 0; i < 100 && radxa_q8b_lan_link_up(); ++i) {
        const uint32_t id = window.read(0);
        if (id != 0xffff0001) {
            if (id != expected) {
                IOLog("[q8b-lan] id=%x want=%x\n", id, expected);
                return false;
            }
            const uint32_t header = window.read(0xc);
            if (((header >> 16) & 0x7f) != unsigned(isBridge)) return false;
            // The DesignWare host's class is software-initialized in
            // dw_pcie_setup_rc(). Use the root-port PCIe capability after
            // a controller reset. Check the real switch and NIC classes.
            if (&window == &root) return (window.read(0x70) & 0xff00ff) == 0x420010;
            return (window.read(8) >> 16) == (isBridge ? 0x0604u : 0x0200u);
        }
        IOSleep(1);
    }
    return false;
}

bool configureBridge(Window &window, uint32_t id, uint32_t buses) {
    if (!identity(window, id, true)) return false;
    IOLog("[q8b-lan] route=%x class=%x command=%x buses=%x mem=%x\n",
          buses, window.read(8), window.read(4), window.read(0x18), window.read(0x20));
    if (!command(window, busMaster | decode, 0)) return false;
    const uint32_t old = window.read(0x18);
    if (old == UINT32_MAX || !writeCheck(window, 0x18, (old & 0xff000000u) | buses)) return false;
    return writeCheck(window, 0x20, bridgeWindow);
}

bool drainTransactions(Window &window, bool enterD0) {
    if (!radxa_q8b_lan_link_up() || window.read(0) != portID) return false;
    unsigned pm = 0, express = 0, next = window.read(0x34) & 0xff;
    for (unsigned i = 0; next && i < 48; ++i) {
        if (next < 0x40 || (next & 3) || !radxa_q8b_lan_link_up()) return false;
        const uint32_t header = window.read(next);
        if ((header & 0xff) == 1) pm = next;
        if ((header & 0xff) == 0x10) express = next;
        next = (header >> 8) & 0xff;
    }
    if (next || !express || express > 0xf4 || pm > 0xf8) return false;
    if (enterD0 && pm) {
        const uint16_t d = static_cast<uint16_t>(window.read(pm + 4));
        if (d == UINT16_MAX) return false;
        if (d & 3) {
            window.write16(pm + 4, d & ~0x8003u);
            IOSleep(10);
            if (!radxa_q8b_lan_link_up() || (window.read(pm + 4) & 3)) return false;
        }
    }
    // PCI Express Capability, Device Status +0x0a bit 5 (Transactions
    // Pending). Read the control/status pair without writing back W1C bits.
    for (unsigned i = 0; i < 100 && radxa_q8b_lan_link_up(); ++i) {
        const uint32_t status = window.read(express + 8);
        if (status == UINT32_MAX) return false;
        if (!(status & (1u << 21))) return true;
        IOSleep(1);
    }
    return false;
}

bool idleFunction(Window &window) {
    return identity(window, portID, false) && command(window, busMaster | noIntx, noIntx) &&
           drainTransactions(window, true) && command(window, busMaster | decode | noIntx, noIntx);
}

bool assignBars(unsigned port) {
    Window &window = pf[port];
    if (!idleFunction(window)) return false;
    IOLog("[q8b-lan] pf=%u D0 command=%x bars=%x/%x/%x\n", port, window.read(4),
          window.read(0x10), window.read(0x18), window.read(0x20));
    unsigned offset = 0x10;
    for (const auto &range : bars) {
        if (!radxa_q8b_lan_link_up() || (window.read(offset) & 15) != 4) return false;
        const uint32_t low = window.read(offset), high = window.read(offset + 4);
        window.write(offset, UINT32_MAX);
        window.write(offset + 4, UINT32_MAX);
        const uint32_t mask = window.read(offset);
        const uint32_t upper = window.read(offset + 4);
        if (!radxa_q8b_lan_link_up()) return false;
        if (mask != ((0u - range.size) | 4) || upper != UINT32_MAX) {
            window.write(offset + 4, high);
            window.write(offset, low);
            IOLog("[q8b-lan] pf=%u bar=%x mask=%x/%x\n", port, offset, mask, upper);
            return false;
        }
        if (!writeCheck(window, offset + 4, 0) ||
            !writeCheck(window, offset, range.address(port) | 4)) return false;
        offset += 8;
    }
    return true;
}

// A broken route beyond a verified bridge still permits closing that bridge.
enum class Reach { Root, Upstream, Downstream, Ports };

Reach configPath() {
    if (!radxa_q8b_lan_link_up() || !cfg0.valid(root, cfg0Slot) ||
        !identity(root, 0x010e17cb, true) || (root.read(0x18) & 0xffffff) != 0xff0100 ||
        !identity(upstream, switchID, true)) return Reach::Root;
    if (!cfg1.valid(root, cfg1Slot) || (upstream.read(0x18) & 0xffffff) != 0x030201 ||
        !identity(downstream, switchID, true)) return Reach::Upstream;
    if ((downstream.read(0x18) & 0xffffff) != 0x030302) return Reach::Downstream;
    return Reach::Ports;
}

bool validMapping() {
    if (configPath() != Reach::Ports || !mmio.valid(root, memorySlot)) return false;
    Window *path[] = {&root, &upstream, &downstream};
    for (auto *entry : path)
        if (entry->read(0x20) != bridgeWindow || !(entry->read(4) & decode)) return false;
    for (unsigned i = 0; i < 2; ++i) {
        if (!radxa_q8b_lan_link_up() || pf[i].read(0) != portID || !(pf[i].read(4) & decode)) return false;
        for (unsigned j = 0; j < 3; ++j) {
            if (pf[i].read(0x10 + 8 * j) != (bars[j].address(i) | 4) || pf[i].read(0x14 + 8 * j))
                return false;
        }
    }
    return true;
}

// The controller drives AXI addresses 0x10_00000000 + PA. Program the
// shared map on PF0 while both functions and all bridges have BME clear.
bool translate() {
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned base = 0x800 + 0x20 * i;
        if (!writeCheck(bridge, base, 0) ||
            !writeCheck(bridge, base + 4, i ? 0 : 0x10) ||
            !writeCheck(bridge, base + 8, 0) ||
            !writeCheck(bridge, base + 12, 0) ||
            !writeCheck(bridge, base + 16, 0)) return false;
    }
    return writeCheck(bridge, 0x800, (35u << 1) | 1);
}

bool translationValid() {
    // Recheck the entire active translation, including its destination,
    // and reject any additional enabled AXI windows before allowing DMA.
    if (bridge.read(0x800) != 0x47 || bridge.read(0x804) != 0x10 ||
        bridge.read(0x808) || bridge.read(0x80c) || bridge.read(0x810)) return false;
    for (unsigned i = 1; i < 4; ++i)
        if (bridge.read(0x800 + 0x20 * i) & 1) return false;
    return true;
}

bool closeMaster() {
    const Reach reach = configPath();
    bool ok = reach == Reach::Ports;
    if (ok) {
        // Block both requesters before waiting on either. Keep the bridges
        // open for completions and report an uncertain drain to the DMA owner.
        for (auto &window : pf) {
            if (!radxa_q8b_lan_link_up() || window.read(0) != portID || !command(window, busMaster, 0)) ok = false;
        }
        for (auto &window : pf) {
            if (!drainTransactions(window, false)) ok = false;
        }
    }
    if (reach >= Reach::Downstream && !command(downstream, busMaster, 0)) ok = false;
    if (reach >= Reach::Upstream && !command(upstream, busMaster, 0)) ok = false;
    return command(root, busMaster, 0) && ok;
}
} // namespace

bool RadxaQ8BLanBridge::prepare() {
    if (prepared) return false;
    bridgeFailure = nullptr;
    if (!upstream.open(ecam + 0x100000, 4096) || !downstream.open(ecam + 0x218000, 4096) ||
        !bridge.open(mem + bars[0].offset, bars[0].size)) return fail("maps");
    for (unsigned i = 0; i < 2; ++i) {
        if (!pf[i].open(ecam + 0x300000 + 0x1000 * i, 4096) ||
            !regs[i].open(mem + bars[2].address(i) - bus, bars[2].size)) return fail("port-maps");
    }
    root.va = radxa_q8b_lan_link_start();
    if (!root.va || !radxa_q8b_lan_link_up()) return fail("link");
    IOLog("[q8b-lan] rc=%x class=%x header=%x pci=%x\n",
          root.read(0), root.read(8), root.read(0xc), root.read(0x70));
    if (!configureBridge(root, 0x010e17cb, 0xff0100)) return fail("root");
    if (!cfg0.install(root, cfg0Slot) || !cfg1.install(root, cfg1Slot)) return fail("ecam");
    if (!configureBridge(upstream, switchID, 0x030201)) return fail("upstream");
    if (!configureBridge(downstream, switchID, 0x030302)) return fail("downstream");
    if (!assignBars(0) || !assignBars(1)) return fail("ports");
    const uint32_t own = root.read(0x10);
    if (own == UINT32_MAX || (own >= bus && own < bus + mmio.length)) return fail("root-bar");
    if (!mmio.install(root, memorySlot)) return fail("atu");
    if (!command(root, decode, decode) || !command(upstream, decode, decode) ||
        !command(downstream, decode, decode) || !command(pf[0], decode, decode) ||
        !command(pf[1], decode, decode) || !validMapping()) return fail("decode");
    const uint32_t ncid = regs[0].read(0);
    if (ncid == UINT32_MAX || !radxa_q8b_lan_link_up() || !translate()) return fail("tamap");
    sfr[0] = regs[0].va;
    sfr[1] = regs[1].va;
    prepared = true;
    IOLog("[q8b-lan] revision=%x cfg=%x/%x mem=%x\n", ncid, cfg0Slot, cfg1Slot, memorySlot);
    IOLog("[q8b-lan] bridge=1 ports=2\n");
    return true;
}

const char *RadxaQ8BLanBridge::failure() const {
    return bridgeFailure;
}

bool RadxaQ8BLanBridge::master(unsigned portMask) {
    if (!prepared || portMask > 3) return false;
    if (!portMask) return closeMaster();
    bool ok = validMapping() && translationValid() && radxa_q8b_lan_link_up() &&
              command(root, busMaster, busMaster) && command(upstream, busMaster, busMaster) &&
              command(downstream, busMaster, busMaster);
    for (unsigned i = 0; ok && i < 2; ++i)
        ok = command(pf[i], busMaster, (portMask & (1u << i)) ? busMaster : 0);
    if (ok && radxa_q8b_lan_link_up()) return true;
    closeMaster();
    return false;
}
