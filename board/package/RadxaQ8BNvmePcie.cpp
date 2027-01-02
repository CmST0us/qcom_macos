// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B J3, SC8280XP PCIe2a. Register and resource references:
// radxa/kernel d054b30afa13, arch/arm64/boot/dts/qcom/sc8280xp{.dtsi,
// -radxa-dragon-q8b.dts,-el2.dtso} (BSD-3-Clause), drivers/clk/qcom/
// gcc-sc8280xp.c (GPL-2.0-only), drivers/pci/controller/dwc/{pcie-qcom,
// pcie-designware,pcie-designware-host}.c (GPL-2.0). See also Linux
// 86624b718f94 for the outbound range blocker. SC8280XP's Q2A Link Down
// blocker can also block DBI. See radxa/kernel d054b30afa13 pcie-qcom.c,
// cfg_sc8280xp_link_down, qcom_pcie_block_link_down_accesses and
// qcom_pcie_fill_dump_buf (lines 1390-1412, 1680-1686 and 1899-1903).
// TLMM layout: pinctrl-sc8280xp.c (GPL-2.0-only), GPIO135/142/143/145.
// Cross-check: MisaZhu/ewokos.hardwares 9d88d110f784 (Apache-2.0),
// qcom/8gen3/system/libs/bsp/src/{pcie,nvme}.c, Q8B firmware apertures.
// NVMe over PCIe Transport 1.3, sections 3.8.1.10-11 (MLBAR/MUBAR)
// and Doorbell Registers. Use MMIO only, with no speculative doorbell reads.
// Reuse RadxaQ8BLanLink/RadxaQ8BPcie's clock and PCI command checks on a live port.
#include "RadxaQ8BNvmePcie.h"
#include "QcomMacosNvmeHost.h"
#ifndef RADXA_Q8B_NVME_PCIE_TEST
#include "RadxaQ8BPcieWindow.h"
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
extern "C" boolean_t pmap_valid_page(ppnum_t);
extern "C" unsigned long gPhysBase, gPhysSize;
#endif
#include "RadxaQ8BPcieOutbound.h"

namespace {
using Window = RadxaQ8BPcieWindow;
using Outbound = RadxaQ8BPcieOutbound<Window>;
constexpr uint64_t lowDbi = 0x3c000000, ecam = 0x500000000ULL;
constexpr uint64_t cfg = ecam + 0x100000, mem32 = 0x510000000ULL;
// The Q8B can also boot an SSD behind an ASM1182. UEFI enumerates the
// occupied port as 02:03.0 and routes its endpoint to 03:00.0 via CFG1.
constexpr uint64_t downstreamCfg = ecam + 0x218000, switchedCfg = ecam + 0x300000;
constexpr uint32_t asm1182 = 0x11821b21;
constexpr uint64_t mem64 = 0x520000000ULL, memEnd = 0x600000000ULL;
constexpr uint32_t bus32 = 0x40000000, rootId = 0x010e17cb;
constexpr uint32_t high = 1u << 31, blocker = 1u << 26, snoop = 0xa, extended = 1u << 13;
constexpr uint16_t memory = 2, master = 4, noIntx = 1u << 10;
constexpr unsigned page = 16384, regBytes = 8192;
constexpr uint32_t rid = 1u << 8; // bus 1, device 0, function 0
constexpr Outbound cfg0{cfg, 0x100000, 0, 4, 1u << 28};

// DarwinBoot accepts EL1 only. SC8280XP's PCIe SMMUv3 is reserved to QHEE
// (sc8280xp.dtsi). As on the LAN and Wi-Fi paths, PCI bus addresses are
// physical. TC9563's local AXI offset does not apply to an NVMe function.
// EL2 would need its own SMMUv3 stream entry, translation tables, invalidation
// and queue ownership for SID 0x20000 + RID (sc8280xp-el2.dtso). Neither
// the ITS MSI ID nor an Apps MMU-500 SMR can be used for that purpose.
#ifndef RADXA_Q8B_NVME_PCIE_TEST
unsigned exceptionLevel() {
    uint64_t el;
    asm volatile("mrs %0, CurrentEL" : "=r"(el));
    return unsigned(el >> 2);
}
#endif

bool validDma(uint64_t pa, uint32_t bytes) {
    // Match RadxaQ8BUsbDma's adopted low RAM policy and RadxaQ8BDpuSmmu's no-map
    // splash reservation. The host has already wired one physical segment.
    constexpr uint64_t first = 0x80000000, limit = 0x400000000ULL;
    if (PAGE_SIZE != page || !bytes || bytes > 2u * 1024 * 1024 ||
        ((pa | bytes) & (page - 1)) || pa < first || pa > limit - bytes ||
        gPhysBase < first || gPhysBase >= limit || !gPhysSize ||
        gPhysSize > limit - gPhysBase || pa + bytes > gPhysBase + gPhysSize ||
        (pa < 0xc8600000 && pa + bytes > 0xc6200000)) return false;
    for (unsigned offset = 0; offset < bytes; offset += page) {
        const uint64_t physical = pa + offset;
        if (!pmap_valid_page(ppnum_t(physical / page))) return false;
        const uintptr_t alias = ml_static_ptovirt(physical);
        if (!alias || ml_vtophys(alias) != physical) return false;
    }
    return true;
}

bool mapWindow(Window &window, uint64_t pa, unsigned length) {
    if (!window.open(pa, length) || !window.va || window.va > UINTPTR_MAX - (length - 1))
        return false;
    for (unsigned offset = 0; offset < length; offset += page)
        if (ml_vtophys(window.va + offset) != pa + offset) return false;
    return ml_vtophys(window.va + length - 1) == pa + length - 1;
}

template <typename Registers>
uint64_t pair(const Registers &w, unsigned offset) {
    const uint32_t lo = w.read(offset);
    return (uint64_t(w.read(offset + 4)) << 32) | lo;
}

template <typename Registers>
bool matches(const Registers &w, unsigned offset, uint32_t mask, uint32_t bits) {
    const uint32_t value = w.read(offset);
    return value != UINT32_MAX && (value & mask) == bits;
}

bool fail(const char *stage) {
    qcom_macos_nvme_log("[q8b-nvme-pcie] failed at=%s\n", stage);
    return false;
}

// DWC 5.60a, outbound and inbound banks alternate at 0x100 intervals.
// With INCREASE_REGION_SIZE clear the upper base also supplies the
// limit's high bits. UEFI can leave UPPER_LIMIT at its reset value.
struct Translation {
    uint64_t base, end, target;
    uint32_t type, ctrl;

    template <typename Registers>
    bool read(const Registers &dbi, unsigned off, bool trace) {
        ctrl = dbi.read(off + 4);
        if (ctrl == UINT32_MAX) return false;
        if (!(ctrl & high)) return true;
        type = dbi.read(off);
        base = pair(dbi, off + 8);
        target = pair(dbi, off + 0x14);
        const uint32_t upper = dbi.read(off + 0x20);
        const uint64_t upperEnd = (type & extended) ? upper : base >> 32;
        end = (upperEnd << 32) | dbi.read(off + 0x10);
        if (trace)
            qcom_macos_nvme_log("[q8b-nvme-pcie] iATU %s +%x type=%x ctrl=%x base=%llx end=%llx upper=%x target=%llx\n",
                  (off & 0x100) ? "in" : "out", off, type, ctrl, base, end, upper, target);
        return type != UINT32_MAX && base <= end && !((base | target) & 0xfff) &&
               (end & 0xfff) == 0xfff && end < (1ULL << 40) && target < (1ULL << 40);
    }

    bool config(uint64_t address) const {
        if (address != cfg) {
            return (address == downstreamCfg || address == switchedCfg) && type == 5 &&
                   ctrl == (high | cfg0.flags) && !target && base == ecam + 0x200000 &&
                   end >= address + 4095 && end < mem32;
        }
        if (base != cfg0.base || end < base + 4095 || end >= base + cfg0.length ||
            type != cfg0.type) return false;
        // CFG_SHIFT consumes the ECAM BDF. With a fixed target, bits
        // 31:16 of LOWER_TARGET encode the same requester's BDF.
        return (ctrl == (high | cfg0.flags) && !target) ||
               (ctrl == high && target == (uint64_t(rid) << 16));
    }
};

// Inspect the unrolled page once for all the addresses in a snapshot. A
// cached bank alone cannot prove that another bank hasn't started overlapping.
struct OutboundMap {
    Translation banks[8];

    template <typename Registers>
    bool read(const Registers &dbi, bool trace) {
        unsigned off = Outbound::atuOffset;
        for (auto &bank : banks) {
            if (!bank.read(dbi, off, trace)) return false;
            off += 0x200;
        }
        return true;
    }

    // BAR0 always has a nonzero bus address. Zero selects a config lookup.
    unsigned slot(uint64_t address, unsigned bytes, uint64_t barBus = 0) const {
        unsigned found = 0;
        for (unsigned i = 0; i < 8; ++i) {
            const Translation &t = banks[i];
            if (!(t.ctrl & high) || t.base >= address + bytes || t.end < address) continue;
            if (found || t.base > address || t.end < address + bytes - 1) return 0;
            if (!barBus) {
                if (!t.config(address)) return 0;
            } else {
                const uint64_t start = address < mem64 ? mem32 : mem64;
                const uint64_t limit = address < mem64 ? mem64 : memEnd;
                if (t.type || t.ctrl != high || t.base < start || t.end >= limit ||
                    t.target != barBus - (address - t.base)) return 0;
            }
            found = Outbound::atuOffset + i * 0x200;
        }
        return found;
    }
};

struct Port {
    Window gcc, pins, parf, dbi, upstream, downstream, ep, bar;
    uint64_t dbiPa, barBus, barPa, dmaPa;
    uint32_t epId, dmaBytes, capLo, capHi, version;
    unsigned cfgSlot, cfg1Slot, memSlot, express, barBytes;
    bool rootKnown, endpointKnown, wideBar, ready;
    bool enabledUpstream, enabledDownstream;
    RadxaQ8BNvmePcieSnapshot fault;

    bool running(unsigned offset, unsigned vote = 0, unsigned bit = 0) const {
        const uint32_t v = gcc.read(offset);
        if (v == UINT32_MAX) return false;
        if (!(v & high) || ((v >> 28) & 7) == 2) return true;
        return vote && (v & 2) && ((v & 1) || matches(gcc, vote, 1u << bit, 1u << bit));
    }

    bool powered() const {
        // Shared NOC and TBU branches can be hardware-gated at idle.
        return running(0x6b1b8, 0x52000, 12) && running(0xbf13c, 0x52018, 13) &&
               running(0xa602c, 0x52000, 19) && matches(gcc, 0x9d004, high, high) &&
               matches(gcc, 0x9d000, 1, 0) && matches(gcc, 0x9d13c, 1, 0) &&
               matches(gcc, 0x9d144, 1, 0) && matches(gcc, 0x9d148, 1, 0) &&
               running(0x9d028) && running(0x9d024, 0x52010, 12) &&
               running(0x9d01c, 0x52010, 11) && running(0x9d014, 0x52010, 10) &&
               running(0x9d010) && running(0x8c034);
    }

    bool localDecoder() const {
        if (!powered() || !matches(parf, 0x1000, 15, 4) || !matches(parf, 0x40, 1, 0))
            return false;
        const uint64_t aperture = pair(parf, 0x358);
        return matches(parf, 0x1b0, 0x800, 0) && aperture >= memEnd && !(aperture & (aperture - 1)) &&
               pair(parf, 0x350) == dbiPa && pair(parf, 0x634) == dbiPa + Outbound::atuOffset;
    }

    static bool trainedState(uint32_t ltssm) {
        // LTSSM enabled, no flush. A trained idle link may be in L1.
        const uint32_t state = ltssm & 0x93f;
        return state == 0x111 || state == 0x114;
    }

    bool trained() const {
        return localDecoder() && trainedState(parf.read(0x1b0));
    }

    bool permitted(uint64_t base, unsigned bytes) const {
        const uint32_t sys = parf.read(0);
        if (sys == UINT32_MAX) return false;
        if (!(sys & blocker)) return true;
        // The UEFI blocker can cover unused functions on bus 0. Neither
        // reads nor writes to the requested downstream window may overlap.
        if (pair(parf, 0x380) != dbiPa) return false;
        for (unsigned off = 0x360; off <= 0x370; off += 0x10) {
            const uint64_t first = pair(parf, off), last = pair(parf, off + 8);
            if (last < first || first == UINT64_MAX || (first < base + bytes && last >= base))
                return false;
        }
        return true;
    }

    template <typename Registers>
    static bool rootIdentity(const Registers &regs) {
        // The same DWC core reports ff000000 before software class fixup
        // on PCIe3a. Require the Qualcomm ID, type-1 header and Root Port.
        const uint32_t cls = regs.read(8);
        return regs.read(0) == rootId && (cls >> 8 == 0x060400 || cls == 0xff000000) &&
               matches(regs, 0xc, 0x7f0000, 0x10000) && matches(regs, 0x70, 0xff00ff, 0x420010);
    }

    static bool rootLink(uint32_t buses, uint32_t link) {
        const uint32_t status = link >> 16;
        const unsigned speed = status & 15, width = (status >> 4) & 63;
        return (buses & 0xffff) == 0x100 && (buses & 0xff0000) &&
               (status & 0x2800) == 0x2000 && speed >= 1 && speed <= 3 &&
               (width == 1 || width == 2 || width == 4);
    }

    bool link() const {
        if (!trained() || !rootIdentity(dbi)) return false;
        const uint32_t buses = dbi.read(0x18);
        return rootLink(buses, dbi.read(0x80));
    }

    bool root() {
        // Read just the J3 pins, including when GCC refuses PARF access.
        // GPIO135 is VCC enable, 142 CLKREQ#, 143 PERST# and 145 WAKE#.
        if (mapWindow(pins, 0x0f184000, 0xe000)) {
            qcom_macos_nvme_log("[q8b-nvme-pcie] TLMM vcc135=%x/%x clk142=%x/%x perst143=%x/%x wake145=%x/%x\n",
                  pins.read(0x3000), pins.read(0x3004), pins.read(0xa000), pins.read(0xa004),
                  pins.read(0xb000), pins.read(0xb004), pins.read(0xd000), pins.read(0xd004));
        }
        if (!mapWindow(gcc, 0x100000, 0xc0000)) return fail("gcc-map");
        qcom_macos_nvme_log("[q8b-nvme-pcie] gcc gdsc=%x reset=%x/%x phy=%x/%x votes=%x/%x "
              "aux=%x cfg=%x axi=%x/%x/%x ref=%x pipe=%x/%x noc=%x/%x tbu=%x\n",
              gcc.read(0x9d004), gcc.read(0x9d000), gcc.read(0x9d13c), gcc.read(0x9d144),
              gcc.read(0x9d148), gcc.read(0x52010), gcc.read(0x52018), gcc.read(0x9d028),
              gcc.read(0x9d024), gcc.read(0x9d01c), gcc.read(0x9d014), gcc.read(0x9d010),
              gcc.read(0x8c034), gcc.read(0x9d030), gcc.read(0x9d038),
              gcc.read(0x6b1b8), gcc.read(0xbf13c), gcc.read(0xa602c));
        if (!powered()) return fail("power/clocks");
        if (!mapWindow(parf, 0x1c20000, 0x3000) || !powered()) return fail("parf-map");
        dbiPa = pair(parf, 0x350);
        qcom_macos_nvme_log("[q8b-nvme-pcie] J3 sys=%x type=%x phy=%x ltssm=%x dbi=%llx atu=%llx "
              "size=%llx snoop=%x errors=%x\n", parf.read(0), parf.read(0x1000),
              parf.read(0x40), parf.read(0x1b0), dbiPa, pair(parf, 0x634), pair(parf, 0x358),
              parf.read(0x3d4), parf.read(0x3c0));
        qcom_macos_nvme_log("[q8b-nvme-pcie] ecam=%llx block-wr=%llx..%llx rd=%llx..%llx down=%x/%x\n",
              pair(parf, 0x380), pair(parf, 0x360), pair(parf, 0x368), pair(parf, 0x370),
              pair(parf, 0x378), parf.read(0x610), parf.read(0x630));
        if ((dbiPa != ecam && dbiPa != lowDbi) || !trained()) return fail("parf/ltssm");
        if (!mapWindow(dbi, dbiPa, 0x2000) || !trained()) return fail("dbi-map");
        qcom_macos_nvme_log("[q8b-nvme-pcie] probe DBI pa=%llx\n", dbiPa);
        qcom_macos_nvme_log("[q8b-nvme-pcie] rc=%x class=%x hdr=%x cmd=%x cap=%x devctl=%x link=%x "
              "buses=%x mem=%x pref=%x/%x/%x bar=%x/%x\n", dbi.read(0), dbi.read(8),
              dbi.read(0xc), dbi.read(4), dbi.read(0x70), dbi.read(0x78), dbi.read(0x80), dbi.read(0x18),
              dbi.read(0x20), dbi.read(0x24), dbi.read(0x28), dbi.read(0x2c),
              dbi.read(0x10), dbi.read(0x14));
        rootKnown = rootIdentity(dbi);
        return (rootKnown && link()) || fail("root/link");
    }

    // SC8280XP has no dma-ranges offset. A live inbound MEM translation
    // must also be identity for this stream. BAR match and address aliases
    // cannot be validated as a flat DMA aperture. Leave all banks untouched.
    template <typename Registers>
    bool inbound(const Registers &regs, bool trace = false) const {
        bool translated = false;
        for (unsigned off = 0x1100; off < 0x2000; off += 0x200) {
            Translation t;
            if (!t.read(regs, off, trace)) return false;
            if (!(t.ctrl & high)) continue;
            if (t.ctrl != high || (t.type & ~extended) || t.target != t.base) return false;
            if (t.base >= dmaPa + dmaBytes || t.end < dmaPa) continue;
            if (translated || t.base > dmaPa || t.end < dmaPa + dmaBytes - 1) return false;
            translated = true;
        }
        if (trace) qcom_macos_nvme_log("[q8b-nvme-pcie] inbound=%s\n", translated ? "identity" : "direct");
        return true;
    }

    // Inspect all eight unrolled outbound banks. Firmware owns their
    // configuration. Never probe an address with missing or ambiguous routing.
    bool route(uint64_t address, unsigned bytes, bool config, bool trace = false) {
        if (!link() || !permitted(address, bytes)) return false;
        OutboundMap map;
        if (!map.read(dbi, trace)) return false;
        const unsigned found = map.slot(address, bytes, config ? 0 : barBus);
        if (!config) memSlot = found;
        if (config && address == cfg) cfgSlot = found;
        if (config && address != cfg) {
            if (cfg1Slot && cfg1Slot != found) return false;
            cfg1Slot = found;
        }
        return found && link();
    }

    bool configLiveAt(uint64_t address, unsigned slot) const {
        Translation t;
        return link() && permitted(address, 4096) && slot && t.read(dbi, slot, false) &&
               (t.ctrl & high) && t.config(address);
    }

    // Mu PciBusDxe can clear BME on every PCI bridge at ExitBootServices.
    // Configuration and downstream memory decode remain valid in that state.
    template <typename Registers>
    static bool bridgeConfig(const Registers &bridge, uint32_t buses, unsigned portType,
                             RadxaQ8BNvmePcieFunction &sample) {
        sample.id = bridge.read(0);
        if (sample.id != asm1182 || (bridge.read(8) >> 8) != 0x060400 ||
            !matches(bridge, 0xc, 0x7f0000, 0x10000)) return false;
        sample.cmd = bridge.read(4);
        return sample.cmd != UINT32_MAX && (sample.cmd & memory) &&
               matches(bridge, 0x18, 0xffffff, buses) &&
               matches(bridge, 0x80, 0xf000ff, (portType << 20) | 0x10) &&
               matches(bridge, 0x3c, 1u << 22, 0);
    }

    // Only use DLLLA when the port advertises link active reporting.
    static bool bridgeLink(uint32_t caps, uint32_t link) {
        const uint32_t status = link >> 16;
        return caps != UINT32_MAX && !(status & 0x800) && (status & 15) && (status & 0x3f0) &&
               (!(caps & (1u << 20)) || (status & 0x2000));
    }

    static bool bridgeLive(const Window &bridge, uint32_t buses, unsigned portType) {
        RadxaQ8BNvmePcieFunction sample;
        if (!bridgeConfig(bridge, buses, portType, sample)) return false;
        const uint32_t caps = bridge.read(0x8c);
        return bridgeLink(caps, bridge.read(0x90));
    }

    bool throughUpstream() const {
        return configLiveAt(cfg, cfgSlot) && matches(dbi, 0x18, 0xffffff, 0x040100) &&
               bridgeLive(upstream, 0x040201, 5);
    }

    bool configLive() const {
        if (!upstream.va) return configLiveAt(cfg, cfgSlot);
        return throughUpstream() && configLiveAt(downstreamCfg, cfg1Slot) &&
               bridgeLive(downstream, 0x030302, 6) && configLiveAt(switchedCfg, cfg1Slot);
    }

    bool present() const {
        return configLive() && ep.read(0) == epId && (ep.read(8) >> 8) == 0x010802 &&
               matches(ep, 0xc, 0xff0000, 0);
    }

    // The upper half of COMMAND/STATUS has W1C bits. Never read the
    // endpoint back through a lost link, even while closing the bridge.
    bool command(Window &w, uint16_t mask, uint16_t bits) const {
        const auto accessible = [&] {
            if (&w == &ep) return present();
            if (&w == &upstream) return throughUpstream();
            if (&w == &downstream) return configLive();
            // Even after loss of DLL, a reachable port can close upstream
            // forwarding. Reopening always requires a trained live link.
            return bits ? link() : localDecoder() && rootIdentity(dbi);
        };
        if (!accessible()) return false;
        const uint16_t old = uint16_t(w.read(4));
        if (old == UINT16_MAX) return false;
        const uint16_t next = (old & ~mask) | bits;
        if (next != old) w.write16(4, next);
        return accessible() && uint16_t(w.read(4)) == next;
    }

    bool disableMsi(unsigned offset, uint32_t enable) {
        if (!offset) return true;
        if (!present()) return false;
        const uint32_t header = ep.read(offset);
        if (header == UINT32_MAX) return false;
        if ((header >> 16) & enable) {
            ep.write16(offset + 2, uint16_t((header >> 16) & ~enable));
            if (!present() || !matches(ep, offset, enable << 16, 0)) return false;
        }
        return true;
    }

    bool capabilities() {
        if (!matches(ep, 4, 1u << 20, 1u << 20)) return fail("cap-list");
        unsigned msi = 0, msix = 0, pm = 0;
        unsigned next = ep.read(0x34) & 255;
        for (unsigned count = 0; next && count < 48; ++count) {
            if (next < 0x40 || (next & 3) || !configLive()) return fail("cap-pointer");
            const uint32_t header = ep.read(next);
            if (header == UINT32_MAX) return fail("cap-read");
            switch (header & 255) {
                case 1:
                    if (pm || next > 0xf8) return fail("power-cap");
                    pm = next;
                    break;
                case 0x10:
                    if (express || next > 0xec || (header & 0xf00000)) return fail("pcie-type");
                    express = next;
                    break;
                case 5:
                    if (msi || next > 0xf4) return fail("msi-cap");
                    msi = next;
                    break;
                case 0x11:
                    if (msix || next > 0xf4) return fail("msix-cap");
                    msix = next;
                    break;
            }
            next = (header >> 8) & 255;
        }
        if (next || !express || !present()) return fail("pcie-cap");
        qcom_macos_nvme_log("[q8b-nvme-pcie] ep pcie=%x devctl=%x link=%x pm=%x msi=%x msix=%x\n",
              express, ep.read(express + 8), ep.read(express + 0x10),
              pm ? ep.read(pm + 4) : 0, msi ? ep.read(msi) : 0, msix ? ep.read(msix) : 0);
        // D3hot -> D0 can reset BARs. Only adopt an already powered endpoint.
        if (pm && !matches(ep, pm + 4, 3, 0)) return fail("power-state");
        return (disableMsi(msi, 1) && disableMsi(msix, 0x8000)) || fail("msi");
    }

    bool identifyEndpoint() {
        for (unsigned retry = 0; retry < 100; ++retry) {
            if (!configLive()) return fail("config/link");
            epId = ep.read(0);
            if (epId != 0xffff0001) break; // PCIe Configuration Request Retry Status
            IOSleep(1);
        }
        qcom_macos_nvme_log("[q8b-nvme-pcie] 0002:%02x:00.0 id=%x\n", upstream.va ? 3u : 1u, epId);
        if (uint16_t(epId) <= 1 || uint16_t(epId) == UINT16_MAX || !configLive())
            return fail("endpoint-id");
        return true;
    }

    bool endpoint() {
        if (!mapWindow(ep, cfg, 4096) || !route(cfg, 4096, true, true)) return fail("cfg0");
        qcom_macos_nvme_log("[q8b-nvme-pcie] probe CFG0 pa=%llx slot=+%x rid=%x\n", cfg, cfgSlot, rid);
        if (!identifyEndpoint()) return false;
        if (epId == asm1182) {
            upstream = ep;
            ep = {};
            if (!throughUpstream()) return fail("switch/upstream");
            if (!route(downstreamCfg, 4096, true) || !mapWindow(downstream, downstreamCfg, 4096) ||
                !throughUpstream() || !bridgeLive(downstream, 0x030302, 6)) return fail("switch/downstream");
            qcom_macos_nvme_log("[q8b-nvme-pcie] ASM1182 inherited cmd=%x/%x\n",
                         upstream.read(4), downstream.read(4));
            if (!route(switchedCfg, 4096, true) || !mapWindow(ep, switchedCfg, 4096))
                return fail("switch/cfg1");
            qcom_macos_nvme_log("[q8b-nvme-pcie] ASM1182 CFG1 slot=+%x route=01:00.0/02:03.0/03:00.0\n", cfg1Slot);
            if (!identifyEndpoint()) return false;
        }
        qcom_macos_nvme_log("[q8b-nvme-pcie] ep class=%x hdr=%x cmd=%x bar=%x/%x caps=%x\n",
              ep.read(8), ep.read(0xc), ep.read(4), ep.read(0x10), ep.read(0x14), ep.read(0x34));
        endpointKnown = present();
        if (!endpointKnown || !command(ep, master | noIntx, noIntx)) return fail("nvme/master");
        if (!capabilities()) return false;
        // Leave the root open for completions until Transactions Pending clears.
        for (unsigned i = 0; i < 100 && present(); ++i) {
            if (matches(ep, express + 8, 1u << 21, 0))
                return (command(dbi, master, 0) && present() &&
                        command(ep, memory | master, 0)) || fail("disable");
            IOSleep(1);
        }
        return fail("drain");
    }

    template <typename Registers>
    bool bridgeCovers(const Registers &bridge, uint64_t last) const {
        const uint32_t mem = bridge.read(0x20);
        const uint64_t base = uint64_t(mem & 0xfff0) << 16;
        const uint64_t end = (mem & 0xfff00000u) | 0xfffff;
        if (!(mem & 0xf000f) && barBus >= base && last <= end) return true;
        // A 64-bit bridge aperture uses the upper halves at 0x28/0x2c.
        const uint32_t pref = bridge.read(0x24);
        if ((pref & 0xf000f) != 0x10001) return false;
        const uint64_t upperBase = uint64_t(bridge.read(0x28)) << 32;
        const uint64_t upperEnd = uint64_t(bridge.read(0x2c)) << 32;
        return barBus >= (upperBase | (uint64_t(pref & 0xfff0) << 16)) &&
               last <= (upperEnd | (pref & 0xfff00000) | 0xfffff);
    }

    uint64_t barValue() const {
        return wideBar ? pair(ep, 0x10) : ep.read(0x10);
    }

    bool barValid() const {
        const uint64_t last = barBus + barBytes - 1;
        if (!present() || barValue() != (barBus | (wideBar ? 4u : 0u)) ||
            !bridgeCovers(dbi, last) ||
            (upstream.va && (!bridgeCovers(upstream, last) || !bridgeCovers(downstream, last))))
            return false;
        // Check each bridge's own BARs as well as the endpoint's other resources.
        const Window *devices[] = {&dbi, &upstream, &downstream, &ep};
        for (const Window *w : devices) {
            if (!w->va) continue;
            const unsigned limit = w == &ep ? 0x28 : 0x18;
            const unsigned start = w == &ep ? (wideBar ? 0x18 : 0x14) : 0x10;
            for (unsigned off = start; off < limit; off += 4) {
                const uint32_t lo = w->read(off);
                if (lo == UINT32_MAX) return false;
                if (!lo || (lo & 1)) continue;
                uint64_t address = lo & ~15u;
                if ((lo & 6) == 4) {
                    if (off + 4 >= limit) return false;
                    off += 4;
                    const uint32_t upper = w->read(off);
                    if (upper == UINT32_MAX) return false;
                    address |= uint64_t(upper) << 32;
                } else if (lo & 6) return false;
                if (address >= barBus && address - barBus < barBytes) return false;
            }
        }
        return true;
    }

    bool mapBar() {
        if (!present() || !matches(ep, 4, memory | master, 0) || !matches(dbi, 4, master, 0))
            return fail("bar-probe");
        // BAR0 is non-prefetchable. For a 32-bit resource BAR1 is
        // independent and must never be overwritten by the size probe.
        const uint32_t flags = ep.read(0x10) & 15;
        if (flags && flags != 4) return fail("bar-type");
        wideBar = flags == 4;
        const uint64_t saved = barValue();
        if ((saved & 15) != flags || !(saved & ~15ULL)) return fail("bar-type");
        barBus = saved & ~15ULL;
        ep.write(0x10, UINT32_MAX);
        if (wideBar) ep.write(0x14, UINT32_MAX);
        if (!present()) return fail("bar-link");
        const uint64_t mask = barValue() | (wideBar ? 0 : 0xffffffff00000000ULL);
        if (wideBar) ep.write(0x14, uint32_t(saved >> 32));
        ep.write(0x10, uint32_t(saved));
        const uint64_t size = 0ULL - (mask & ~15ULL);
        qcom_macos_nvme_log("[q8b-nvme-pcie] BAR0 bus=%llx mask=%llx bytes=%llx\n", barBus, mask, size);
        if (!present() || barValue() != saved || (mask & 15) != flags ||
            size < page || size > memEnd - mem64 || (size & (size - 1)) ||
            (barBus & (size - 1))) return fail("bar-size/restore");
        if (size <= mem64 - mem32 && barBus >= bus32 && barBus <= bus32 + (mem64 - mem32) - size)
            barPa = mem32 + (barBus - bus32);
        else if (barBus >= mem64 && barBus <= memEnd - size)
            barPa = barBus;
        else return fail("bar-aperture");
        barBytes = unsigned(size);
        if (!barValid() || !route(barPa, barBytes, false) ||
            !mapWindow(bar, barPa, regBytes)) return fail("bar-route");
        return true;
    }

    bool resources(uint16_t rootMaster, uint16_t epMaster) {
        return route(cfg, 4096, true) &&
               (!upstream.va || (route(downstreamCfg, 4096, true) && route(switchedCfg, 4096, true))) &&
               route(barPa, barBytes, false) &&
               inbound(dbi) && barValid() && matches(dbi, 4, memory | master, memory | rootMaster) &&
               (!rootMaster || !upstream.va ||
                (matches(upstream, 4, master, master) && matches(downstream, 4, master, master))) &&
               matches(ep, 4, memory | master | noIntx, memory | epMaster | noIntx) &&
               matches(parf, 0x3d4, snoop, snoop);
    }

    bool haltController() {
        if (!link()) return fail("decode-link");
        const uint32_t old = parf.read(0x3d4);
        if (old == UINT32_MAX) return fail("snoop");
        if ((old & snoop) != snoop) parf.write(0x3d4, old | snoop);
        if (!command(dbi, memory | master, memory) || !present() ||
            !command(ep, memory | master, memory) || !resources(0, 0)) return fail("decode");
        qcom_macos_nvme_log("[q8b-nvme-pcie] probe BAR0 pa=%llx bytes=%u\n", barPa, regBytes);
        capLo = bar.read(0);
        capHi = bar.read(4);
        version = bar.read(8);
        const uint32_t cc = bar.read(0x14), csts = bar.read(0x1c);
        const unsigned stride = 4u << (capHi & 15);
        qcom_macos_nvme_log("[q8b-nvme-pcie] BAR0 pa=%llx cap=%08x%08x vs=%x cc=%x csts=%x db-stride=%u\n",
              barPa, capHi, capLo, version, cc, csts, stride);
        const unsigned mps = (capHi >> 16) & 15;
        if (!version || version == UINT32_MAX || capLo == UINT32_MAX || !(capLo & 0xffff) ||
            !(capHi & 0x20) || mps > 2 || mps > ((capHi >> 20) & 15) ||
            0x1000 + 3 * stride + 4 > regBytes || cc == UINT32_MAX || csts == UINT32_MAX)
            return fail("nvme-registers");
        // Old firmware queues must never resume when bus mastering is restored.
        if (!resources(0, 0)) return fail("disable-link");
        if (cc & 1) bar.write(0x14, 0);
        const unsigned units = capLo >> 24;
        const unsigned timeoutMs = (units ? units : 1) * 500;
        for (unsigned i = 0; i <= timeoutMs; ++i) {
            if (!resources(0, 0)) return fail("disable-link");
            const uint32_t status = bar.read(0x1c);
            if (status == UINT32_MAX) break;
            if (!(status & 1) && matches(bar, 0x14, 1, 0)) return true;
            if (i < timeoutMs) IOSleep(1);
        }
        return fail("disable-timeout");
    }

    bool stable() const {
        return bar.read(0) == capLo && bar.read(4) == capHi && bar.read(8) == version;
    }

    bool enableSwitch() {
        if (!upstream.va) return true;
        if (!configLive()) return false;
        // DMA is still blocked at both ends. Restore only the two ports on
        // the chosen path, keeping bus numbers, windows and siblings intact.
        enabledUpstream = !(upstream.read(4) & master);
        if (!command(upstream, master, master) || !configLive()) return false;
        enabledDownstream = !(downstream.read(4) & master);
        return command(downstream, master, master);
    }

    void stop() {
        const bool stopped = endpointKnown && command(ep, master, 0);
        const bool closed = rootKnown && command(dbi, master, 0);
        if (enabledDownstream) command(downstream, master, 0);
        if (enabledUpstream) command(upstream, master, 0);
        qcom_macos_nvme_log("[q8b-nvme-pcie] bme-off ep=%u rc=%u\n", stopped, closed);
    }

    bool start() {
        if (!root() || !endpoint()) return false;
        if (!inbound(dbi, true)) return fail("inbound-dma");
        if (!mapBar() || !haltController()) return false;
        if (!validDma(dmaPa, dmaBytes) || !resources(0, 0) || !stable() ||
            !matches(bar, 0x14, 1, 0) || !matches(bar, 0x1c, 3, 0)) return fail("pre-master");
        if (!enableSwitch()) return fail("switch/master");
        if (!command(dbi, master, master) || !resources(master, 0) ||
            !command(ep, master, master) || !resources(master, master) || !stable())
            return fail("master");
        qcom_macos_nvme_log("[q8b-nvme-pcie] ready dma=direct bytes=%u cmd=%x/%x\n",
              dmaBytes, dbi.read(4), ep.read(4));
        return true;
    }
};

// The SC8280XP Q2A blocker also covers local DBI and unrolled iATU.
// Recheck PARF before each access. Stop for the rest of this sample even
// if a transient link fault clears. Q2A/AXI debug values are evidence,
// never a signal to resume transactions (pcie-qcom.c:2156-2165).
struct SnapshotDbi {
    const Port &p;
    RadxaQ8BNvmePcieSnapshot &s;

    bool allowed() const {
        if (s.flags & RADXA_Q8B_PCIE_BLOCKED) return false;
        constexpr uint32_t linkDown = 1u << 1, resetFlush = 1u << 12;
        const uint32_t status = p.parf.read(0x230);
        const uint32_t ltssm = p.parf.read(0x1b0);
        const uint32_t irq = p.parf.read(0x224);
        // PARF_STATUS.FLUSH_COMPLETED is also set in healthy L0 (0x8b40).
        // PARF_LTSSM.FLUSH_MODE, checked by trainedState(), indicates an
        // active flush. See the SC8280XP Q2A recovery sequence in pcie-qcom.c.
        const bool safe = status != UINT32_MAX && Port::trainedState(ltssm) && !(irq & (linkDown | resetFlush));
        if (!(s.flags & RADXA_Q8B_PCIE_PARF) || !safe) {
            s.ltssm = ltssm;
            s.irq = irq;
            s.parfStatus = status;
            s.coreErrors = p.parf.read(0x3c0);
            s.q2a = p.parf.read(0x610);
            s.axi = p.parf.read(0x630);
            s.flags |= RADXA_Q8B_PCIE_PARF;
        }
        if (!safe) s.flags |= RADXA_Q8B_PCIE_BLOCKED;
        return safe;
    }

    uint32_t read(unsigned off) const {
        return allowed() ? p.dbi.read(off) : UINT32_MAX;
    }

    bool configLiveAt(uint64_t address, unsigned slot) const {
        Translation t;
        return p.localDecoder() && p.permitted(address, 4096) && slot &&
               t.read(*this, slot, false) && (t.ctrl & high) && t.config(address);
    }
};

// Linux dw_pcie_other_conf_map_bus() documents the race between a link
// check and the following TLP. Check the route at each hop and the local
// link before each config read. Never retry a failed downstream access.
constexpr uint32_t phyUp = 1u << 4, training = 1u << 29; // DWC PORT_LINK_DEBUG1

struct LiveConfig {
    const SnapshotDbi &dbi;
    const Window &device;
    uint32_t downCaps;
    mutable bool failed = false;

    bool live() const {
        return matches(dbi, 0x72c, phyUp | training, phyUp) &&
               matches(dbi, 0x80, 0x28000010, 0x20000000) && dbi.allowed();
    }

    uint32_t read(unsigned off) const {
        if (failed || !live()) {
            failed = true;
            return UINT32_MAX;
        }
        const Port &p = dbi.p;
        if (&device == &p.ep && p.upstream.va) {
            const uint32_t link = p.downstream.read(0x90);
            if ((link & 0x10) || !Port::bridgeLink(downCaps, link)) {
                dbi.s.down.link = link;
                dbi.s.flags &= ~uint32_t(RADXA_Q8B_PCIE_DOWN_LINK);
                return UINT32_MAX;
            }
            if (!live()) return UINT32_MAX;
        }
        const uint32_t value = device.read(off);
        failed = value == UINT32_MAX;
        return value;
    }
};

struct Capture {
    const Port &p;
    RadxaQ8BNvmePcieSnapshot &s;
    SnapshotDbi dbi{p, s};

    // Only follow aligned extended capabilities inside the local DBI config
    // area. DWC port logic starts at 0x700. Read status before any config TLP.
    void rootErrors() const {
        unsigned off = 0x100;
        for (unsigned i = 0; i < 8 && off >= 0x100 && off <= 0x6c8 && !(off & 3); ++i) {
            const uint32_t header = dbi.read(off);
            if (!header || header == UINT32_MAX || !(header & 0xf0000)) return;
            if (uint16_t(header) == 1) { // PCI_EXT_CAP_ID_ERR
                s.aerUnc = dbi.read(off + 4);
                s.aerCor = dbi.read(off + 0x10);
                s.aerRoot = dbi.read(off + 0x30);
                s.aerSource = dbi.read(off + 0x34);
                if (s.aerUnc != UINT32_MAX && s.aerCor != UINT32_MAX &&
                    s.aerRoot != UINT32_MAX && s.aerSource != UINT32_MAX) s.flags |= RADXA_Q8B_PCIE_AER;
                return;
            }
            const unsigned next = header >> 20;
            if (next <= off) return;
            off = next;
        }
    }

    void routes() const {
        if (p.inbound(dbi) && matches(p.parf, 0x3d4, snoop, snoop)) s.flags |= RADXA_Q8B_PCIE_DMA;
        OutboundMap map;
        if (!map.read(dbi, false)) return;
        if (p.cfgSlot && map.slot(cfg, 4096) == p.cfgSlot && p.permitted(cfg, 4096))
            s.flags |= RADXA_Q8B_PCIE_CFG0;
        if (p.upstream.va && p.cfg1Slot && map.slot(downstreamCfg, 4096) == p.cfg1Slot &&
            map.slot(switchedCfg, 4096) == p.cfg1Slot && p.permitted(downstreamCfg, 4096) &&
            p.permitted(switchedCfg, 4096)) s.flags |= RADXA_Q8B_PCIE_CFG1;
        if (p.memSlot && map.slot(p.barPa, p.barBytes, p.barBus) == p.memSlot &&
            p.permitted(p.barPa, p.barBytes)) s.flags |= RADXA_Q8B_PCIE_MEM;
    }

    bool bridge(const Window &w, RadxaQ8BNvmePcieFunction &sample, uint32_t &caps) const {
        const bool up = &w == &p.upstream;
        const LiveConfig view{dbi, w, 0};
        if (!dbi.configLiveAt(up ? cfg : downstreamCfg, up ? p.cfgSlot : p.cfg1Slot) ||
            !Port::bridgeConfig(view, up ? 0x040201 : 0x030302, up ? 5 : 6, sample)) return false;
        sample.dev = view.read(0x88);
        if (sample.dev == UINT32_MAX) return false;
        caps = view.read(0x8c);
        if (caps == UINT32_MAX) return false;
        if (!p.bridgeCovers(view, p.barBus + p.barBytes - 1) || view.failed) return false;
        if (sample.cmd & master) s.flags |= up ? RADXA_Q8B_PCIE_UP_CFG : RADXA_Q8B_PCIE_DOWN_CFG;
        sample.link = view.read(0x90);
        if ((sample.link & 0x10) || !Port::bridgeLink(caps, sample.link)) return false;
        s.flags |= up ? RADXA_Q8B_PCIE_UP_LINK : RADXA_Q8B_PCIE_DOWN_LINK;
        return sample.cmd & master;
    }

    void endpoint(uint32_t downCaps) const {
        if (s.csts == UINT32_MAX || !dbi.configLiveAt(p.upstream.va ? switchedCfg : cfg,
                                                     p.upstream.va ? p.cfg1Slot : p.cfgSlot)) return;
        const LiveConfig view{dbi, p.ep, downCaps};
        s.ep.id = view.read(0);
        if (s.ep.id != p.epId || (view.read(8) >> 8) != 0x010802 ||
            !matches(view, 0xc, 0xff0000, 0) || !matches(view, p.express, 0xf000ff, 0x10)) return;
        s.ep.cmd = view.read(4);
        if (s.ep.cmd == UINT32_MAX) return;
        s.ep.dev = view.read(p.express + 8);
        if (s.ep.dev == UINT32_MAX) return;
        s.ep.link = view.read(p.express + 0x10);
        if ((s.ep.link & 0x10) || !Port::bridgeLink(0, s.ep.link)) return;
        if ((s.ep.cmd & (memory | master | noIntx)) == (memory | master | noIntx))
            s.flags |= RADXA_Q8B_PCIE_EP_CFG;
        s.bar0 = view.read(0x10);
        if (s.bar0 == UINT32_MAX) return;
        if (p.wideBar) s.bar0 |= uint64_t(view.read(0x14)) << 32;
        if (s.bar0 == s.expectedBar0) s.flags |= RADXA_Q8B_PCIE_BAR;
    }

    void run() const {
        s.expectedId = p.epId;
        s.expectedBar0 = p.barBus | (p.wideBar ? 4u : 0u);
        if (p.upstream.va) s.flags |= RADXA_Q8B_PCIE_SWITCHED;
        if (!p.powered() || !dbi.allowed() || !p.localDecoder() || !Port::rootIdentity(dbi)) return;
        s.rc.id = rootId;
        s.rc.cmd = dbi.read(4);
        s.rc.dev = dbi.read(0x78);
        s.rc.link = dbi.read(0x80);
        s.debug0 = dbi.read(0x728);
        s.debug1 = dbi.read(0x72c);
        const uint32_t buses = dbi.read(0x18);
        rootErrors();
        routes();
        if (s.rc.cmd != UINT32_MAX && s.rc.dev != UINT32_MAX &&
            (s.rc.cmd & (memory | master)) == (memory | master) &&
            (!p.upstream.va || (buses & 0xffffff) == 0x040100) &&
            matches(dbi, 0x3c, 1u << 22, 0) && p.bridgeCovers(dbi, p.barBus + p.barBytes - 1))
            s.flags |= RADXA_Q8B_PCIE_RC_CFG;
        if ((s.flags & RADXA_Q8B_PCIE_BLOCKED) ||
            (s.debug1 & (phyUp | training)) != phyUp || (s.rc.link & 0x10) ||
            !Port::rootLink(buses, s.rc.link)) return;
        s.flags |= RADXA_Q8B_PCIE_RC_LINK;
        if (!(s.flags & RADXA_Q8B_PCIE_RC_CFG) || !(s.flags & RADXA_Q8B_PCIE_CFG0)) return;
        // A fatal AER can precede the Link Down IRQ (pcie-qcom.c:2150).
        if ((s.aerRoot & (1u << 6)) || (s.aerUnc & (1u << 5)) || (s.rc.dev & (1u << 18))) return;
        uint32_t downCaps = 0;
        if (p.upstream.va) {
            uint32_t upCaps;
            if (!bridge(p.upstream, s.up, upCaps) || !(s.flags & RADXA_Q8B_PCIE_CFG1) ||
                !bridge(p.downstream, s.down, downCaps)) return;
        }
        endpoint(downCaps);
    }
};

Port port;
unsigned busy;
} // namespace

extern "C" uintptr_t radxa_q8b_nvme_pcie_start(uint64_t dmaPa, uint32_t dmaBytes) {
    if (__atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return 0;
    uintptr_t result = 0;
    const unsigned el = exceptionLevel();
    if (el != 1) {
        qcom_macos_nvme_log("[q8b-nvme-pcie] unsupported EL%u requires PCIe SMMUv3 sid=%x\n", el, 0x20000 + rid);
    } else if (port.dmaBytes) {
        // The host keeps the original descriptor prepared. Do not rebind a
        // running controller or replay a partially completed handoff.
        if (port.ready && dmaPa == port.dmaPa && dmaBytes == port.dmaBytes &&
            validDma(dmaPa, dmaBytes) && port.resources(master, master) && port.stable())
            result = port.bar.va;
    } else if (!validDma(dmaPa, dmaBytes)) {
        fail("dma-range");
    } else {
        qcom_macos_nvme_log("[q8b-nvme-pcie] J3 EL1 smmu=QHEE dma=bus-pa bytes=%u\n", dmaBytes);
        port.dmaPa = dmaPa;
        port.dmaBytes = dmaBytes;
        port.ready = port.start();
        if (port.ready) result = port.bar.va;
        else port.stop();
    }
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return result;
}

extern "C" bool radxa_q8b_nvme_pcie_snapshot(RadxaQ8BNvmePcieSnapshot *out, uint32_t csts, bool firstFault) {
    if (!out || __atomic_exchange_n(&busy, 1u, __ATOMIC_ACQUIRE)) return false;
    const bool ready = port.ready;
    if (port.fault.flags & RADXA_Q8B_PCIE_FAULT) {
        *out = port.fault;
        out->flags |= RADXA_Q8B_PCIE_REPLAY;
    } else if (ready) {
        *out = {};
        out->csts = csts;
        Capture{port, *out}.run();
        if (firstFault || csts == UINT32_MAX) {
            out->flags |= RADXA_Q8B_PCIE_FAULT;
            port.fault = *out;
        }
    }
    __atomic_store_n(&busy, 0u, __ATOMIC_RELEASE);
    return ready;
}
