// SPDX-License-Identifier: BSD-2-Clause-Patent
// Q8B connector wiring: sc8280xp-radxa-dragon-q8b.dts, usb_0/1 and their PHYs.
// Register and timing references in Linux 4282ca8931bb:
// arch/arm64/boot/dts/qcom/sc8280xp.dtsi, drivers/clk/qcom/{gcc-sc8280xp,
// gdsc,clk-alpha-pll,clk-rcg2,clk-branch}.c, drivers/usb/dwc3/dwc3-qcom.c
// and drivers/phy/qualcomm/phy-qcom-{snps-femto-v2,qmp-combo}.c.
#pragma once
#include "RadxaQ8BTypeCPhyTuning.h"
#include "RadxaQ8BUsbPorts.h"
#include <sys/errno.h>
#ifndef RADXA_Q8B_TYPEC_PHY_TEST
#include "RadxaQ8BPcieWindow.h"
#endif

// One instance per connector. Serialize on the USB worker. Call power()
// before reading DWC3. Halt the firmware xHCI/UDC before prepare(), and
// halt the target host or UDC before remuxing or retrying SuperSpeed.
// Finish DP shutdown (including AUX) before changing its allocation. Run
// DP training after prepare()/orient(), with the same flipped and dpLanes.
// The board supplies CX, XO and the analog rails across firmware handoff.
class RadxaQ8BTypeCPhy {
public:
    RadxaQ8BTypeCPhy() = default;
    RadxaQ8BTypeCPhy(const RadxaQ8BTypeCPhy &) = delete;
    RadxaQ8BTypeCPhy &operator=(const RadxaQ8BTypeCPhy &) = delete;

    // 0: requested route ready (four DP lanes imply USB2). A positive
    // result keeps the requested DP allocation and runs USB on UTMI only.
    // prepare() also reports this for a live firmware four-lane display.
    // Negative errno: leave the controller stopped.
    static constexpr int kUsb2Only = 1;

    // Bring up only the wrapper and its clocks. No PHY or QSCRATCH access.
    int power(unsigned index) {
        const int rc = mapPort(index);
        if (rc) return rc;
        if (enableController(false)) return 0;
        if (!prepared) close();
        return -ETIMEDOUT;
    }

    // Use the negotiated allocation from the first connector snapshot.
    // In particular, a cold C/E attach must skip all USB3 lane tuning.
    int prepare(unsigned index, bool flipped, unsigned dpLanes = 0) {
        if (!validLanes(dpLanes)) return -EINVAL;
        const int rc = mapPort(index);
        if (rc) return rc;
        const int result = configure(flipped, dpLanes, !prepared);
        if (result >= 0) prepared = true;
        else if (!prepared) close();
        return result;
    }

    int orient(bool flipped, unsigned dpLanes) {
        if (!prepared) return -ENXIO;
        if (!validLanes(dpLanes)) return -EINVAL;
        return configure(flipped, dpLanes, false);
    }

    // Call after prepare/orient and before starting DWC3. Only an attached
    // UFP may assert the session. Clear after stopping UDC on detach or
    // role change, before close(). These are controller inputs, not VBUS.
    int role(bool device) {
        if (!prepared) return -ENXIO;
        if (!controllerReady()) return -EIO;
        return session(device) ? 0 : -EIO;
    }

    // Only after both clients are idle. Leave the AP's shared votes in
    // place for USB MP, the other port and the firmware power policy.
    void close() {
        qmp.close();
        hs.close();
        scratch.close();
        gcc.close();
        port = nullptr;
        prepared = false;
    }

private:
    static bool validLanes(unsigned lanes) {
        return lanes == 0 || lanes == 2 || lanes == 4;
    }

    struct Port {
        unsigned scratch, hs, qmp;
        unsigned usb, hsReset, ssReset, commonReset, ref;
    };
    static constexpr unsigned gccBase = 0x00100000, qscratchOffset = 0xf8800;
    static constexpr Port ports[] = {
        {radxaUsbC[0].core + qscratchOffset, 0x088e5000, 0x088eb000,
         radxaUsbC[0].clockBase - gccBase, 0x12000, 0x50000, 0x4a008, 0x8c02c},
        {radxaUsbC[1].core + qscratchOffset, 0x08902000, 0x08903000,
         radxaUsbC[1].clockBase - gccBase, 0x12004, 0x5000c, 0xb9020, 0x8c010}
    };
    const Port *port = nullptr;
    bool prepared = false;

    // Reuse the board's 16 KiB-aligned, uncached MMIO and device barriers.
    struct Window : RadxaQ8BPcieWindow {
        void close() {
            if (mapping) mapping->release();
            mapping = nullptr;
            va = 0;
        }

        bool matches(unsigned reg, uint32_t mask, uint32_t bits) const {
            const uint32_t value = read(reg);
            return value != UINT32_MAX && (value & mask) == bits;
        }

        bool update(unsigned reg, uint32_t mask, uint32_t bits) {
            const uint32_t value = read(reg);
            if (value == UINT32_MAX) return false;
            if ((value & mask) == bits) return true;
            write(reg, (value & ~mask) | bits);
            return matches(reg, mask, bits);
        }

        bool wait(unsigned reg, uint32_t mask, uint32_t bits, unsigned us,
                  unsigned interval = 1) const {
            for (unsigned elapsed = 0; elapsed < us; elapsed += interval) {
                const uint32_t value = read(reg);
                if (value == UINT32_MAX) return false;
                if ((value & mask) == bits) return true;
                IODelay(interval);
            }
            return matches(reg, mask, bits);
        }
    };
    Window gcc{}, scratch{}, hs{}, qmp{};

    int mapPort(unsigned index) {
        if (index > 1) return -EINVAL;
        if (port) return port == &ports[index] ? 0 : -EBUSY;
        port = &ports[index];
        if (gcc.open(gccBase, 0xc0000) && scratch.open(port->scratch, 0x400) &&
            hs.open(port->hs, 0x400) && qmp.open(port->qmp, 0x4000)) return 0;
        close();
        return -ENOMEM;
    }

    static constexpr uint32_t powerOn = 1u << 31, clockOff = 1u << 31;
    enum GccOffset : unsigned {
        controllerReset = 0, gdsc = 4, master = 0x10, sleepClock = 0x18,
        mockUtmi = 0x1c, masterRoot = 0x20, mockRoot = 0x38, mockPostDiv = 0x50,
        aux = 0x54, comAux = 0x58, pipe = 0x5c, pipeMux = 0x60,
        usb34Mux = 0x64, auxRoot = 0x68, aggreAxi = 0x80, cfgAxi = 0x84
    };

    bool powerDomain() {
        const unsigned reg = port->usb + gdsc;
        // GDSCR EN_REST/EN_FEW/CLK_DIS, software control, then release
        // SW_COLLAPSE. An already powered domain keeps its firmware timings.
        if (!gcc.matches(reg, powerOn | 7, powerOn)) {
            if (!gcc.update(reg, 0xfff006, 0x282000) || !gcc.update(reg, 1, 0) ||
                !gcc.wait(reg, powerOn | 7, powerOn, 2000)) return false;
            IODelay(1);
        }
        return gcc.update(reg, 1u << 11, 1u << 11); // RETAIN_FF_ENABLE
    }

    bool branch(unsigned reg, bool fabric = false) {
        if (!gcc.update(reg, 1, 1)) return false;
        for (unsigned i = 0; i < 200; ++i) {
            const uint32_t value = gcc.read(reg);
            if (value == UINT32_MAX || !(value & 1)) return false;
            // CBCR CLK_OFF can be set at idle with HWCG or NoC FSM_ON.
            if (!(value & clockOff) || ((value >> 28) & 7) == 2 ||
                (fabric && (value & 2))) return true;
            IODelay(1);
        }
        IOLog("[q8b-typec] GCC branch +%x stalled (%x)\n", reg, gcc.read(reg));
        return false;
    }

    bool masterParent() {
        // GPLL0 is shared. In Lucid vote mode request only its AP enable.
        // Direct mode requires the system's existing locked 600 MHz clock.
        constexpr unsigned user = 0x0c, vote = 0x52028;
        const uint32_t control = gcc.read(user);
        if (control == UINT32_MAX) return false;
        if ((control & (1u << 21)) && !gcc.update(vote, 1, 1)) return false;
        return gcc.wait(0, 1u << 31, 1u << 31, 1500);
    }

    bool root(unsigned offset, uint32_t config) {
        constexpr uint32_t mask = 0x10371f, force = 2, dirty = 1u << 4;
        const unsigned cmd = port->usb + offset;
        if (!gcc.wait(cmd, 1, 0, 500)) return false;
        const uint32_t before = gcc.read(cmd);
        if (before == UINT32_MAX) return false;
        if (!(before & dirty) && gcc.matches(cmd + 4, mask, config)) return true;
        // CMD_UPDATE clears itself. Restore a pre-existing force vote on
        // all paths, including an RCG whose parent did not start.
        bool ok = gcc.update(cmd, force, force) && gcc.wait(cmd, clockOff, 0, 500) &&
                  gcc.update(cmd + 4, mask, config);
        if (ok) {
            const uint32_t command = gcc.read(cmd);
            if (command != UINT32_MAX) gcc.write(cmd, command | 1);
            ok = command != UINT32_MAX && gcc.wait(cmd, dirty | 1, 0, 500) &&
                 gcc.matches(cmd + 4, mask, config);
        }
        return gcc.update(cmd, force, before & force) && ok;
    }

    bool pulse(unsigned reg, unsigned delayUs) {
        if (!gcc.update(reg, 1, 1)) return false;
        IODelay(delayUs);
        return gcc.update(reg, 1, 0);
    }

    bool controllerReady() const {
        const unsigned usb = port->usb;
        return gcc.matches(usb + gdsc, powerOn | 7, powerOn) &&
               gcc.matches(usb + controllerReset, 1, 0) &&
               gcc.matches(usb + master, clockOff | 1, 1) &&
               gcc.matches(usb + cfgAxi, 1, 1) && gcc.matches(usb + aggreAxi, 1, 1) &&
               gcc.matches(usb + sleepClock, clockOff | 1, 1) &&
               gcc.matches(usb + mockUtmi, clockOff | 1, 1);
    }

    bool enableController(bool halted) {
        const unsigned usb = port->usb;
        // Only release an already held BCR. The firmware's DMA and core
        // state must survive power() until the controller owner halts it.
        if (!powerDomain() || !gcc.update(usb + controllerReset, 1, 0)) return false;
        // Use running firmware clocks to drain xHCI/UDC. Set the assigned
        // rates only on cold roots or after the controller owner has halted.
        // GPLL0 / 3 = 200 MHz, XO / 1 = 19.2 MHz. HID = 2 * divisor - 1.
        if (halted || !gcc.matches(usb + master, clockOff | 1, 1)) {
            if (!masterParent() || !root(masterRoot, 0x105)) return false;
        }
        if (halted || !gcc.matches(usb + mockUtmi, clockOff | 1, 1)) {
            if (!root(mockRoot, 1) || !gcc.matches(usb + mockPostDiv, 0xf, 0)) return false;
        }
        constexpr unsigned sharedNoc[] = {0x5d024, 0x5d020, 0x5d01c, 0x5d000};
        for (unsigned reg : sharedNoc)
            if (!branch(reg, true)) return false;
        return branch(usb + cfgAxi, true) && branch(usb + master) &&
               branch(usb + aggreAxi, true) && branch(usb + sleepClock) &&
               branch(usb + mockUtmi) && controllerReady();
    }

    bool enableAux() {
        return root(auxRoot, 1) && branch(port->usb + aux) && branch(port->ref) &&
               branch(port->usb + comAux);
    }

    bool enablePipe() {
        const unsigned usb = port->usb;
        // Both muxes select input 0 (QMP -> USB3 -> USB34). PIPE uses
        // BRANCH_HALT_DELAY and may report CLK_OFF until PCS startup.
        if (gcc.matches(usb + pipeMux, 3, 0) && gcc.matches(usb + usb34Mux, 3, 0) &&
            gcc.matches(usb + pipe, 1, 1)) return true;
        if (!gcc.update(usb + pipeMux, 3, 0) || !gcc.update(usb + usb34Mux, 3, 0) ||
            !gcc.update(usb + pipe, 1, 1)) return false;
        IODelay(10);
        return gcc.matches(usb + pipe, 1, 1);
    }

    enum HsOffset : unsigned {
        utmi = 0x3c, utmiReset = 0x50, common0 = 0x54, common1 = 0x58,
        common2 = 0x5c, valid = 0x60, suspend = 0x64, overrides = 0x94, refClock = 0xa0
    };

    bool hsReady() const {
        return hs.matches(utmiReset, 2, 0) && hs.matches(common0, 0x74, 0) &&
               hs.matches(common1, 0x30, 0x30) && hs.matches(refClock, 3, 2) &&
               hs.matches(valid, 1, 1) && hs.matches(common2, 1, 1) &&
               hs.matches(utmi, 1, 1) && hs.matches(suspend, 8, 0) &&
               hs.matches(overrides, 3, 0);
    }

    bool enableHs() {
        // GCC calls the reset QUSB2PHY. The actual macro is SNPS HS 5 nm.
        if (gcc.matches(port->hsReset, 1, 0) && hsReady()) return true;
        if (!pulse(port->hsReset, 100)) return false;
        // Hold common control and POR. Set FSEL and PLLBTUNE for the board
        // reference. VBUSVLDEXT is an internal PHY input, never a rail switch.
        if (!hs.update(overrides, 3, 2) || !hs.update(utmiReset, 2, 2) ||
            !hs.update(common0, 0x70, 0) || !hs.update(common1, 0x20, 0x20) ||
            !hs.update(refClock, 3, 2) || !hs.update(common1, 0x10, 0x10) ||
            !hs.update(valid, 1, 1) || !hs.update(common2, 1, 1)) return false;
        // Force SUSPEND_N while exiting SIDDQ. Return control to UTMI.
        return hs.update(suspend, 12, 12) && hs.update(utmi, 1, 1) &&
               hs.update(common0, 4, 0) && hs.update(utmiReset, 2, 0) &&
               hs.update(suspend, 8, 0) && hs.update(overrides, 2, 0) && hsReady();
    }

    bool session(bool device) {
        // dwc3_qcom_vbus_override_enable: LANE0_PWR_PRESENT first, then
        // SW_SESSVLD_SEL and UTMI_OTG_VBUS_VALID in one masked operation.
        constexpr unsigned ssControl = 0x30, hsControl = 0x10;
        constexpr uint32_t present = 1u << 24, sessionValid = (1u << 28) | (1u << 20);
        if (device && scratch.update(ssControl, present, present) &&
            scratch.update(hsControl, sessionValid, sessionValid)) return true;
        // On a partial enable withdraw both signals, even if one write fails.
        const bool ssOff = scratch.update(ssControl, present, 0);
        const bool hsOff = scratch.update(hsControl, sessionValid, 0);
        return !device && ssOff && hsOff;
    }

    bool selectUtmi(bool useUtmi) {
        // QSCRATCH_GENERAL_CFG clock handover. See also the 2026-11-19
        // dwc3-qcom DP-only UTMI clock proposal, v4 2/2. Gate while changing
        // PIPE_UTMI_CLK_SEL and PIPE3_PHYSTATUS_SW, then always ungate.
        constexpr uint32_t general = 8, disable = 1u << 8, select = 9;
        const uint32_t target = useUtmi ? select : 0;
        if (scratch.matches(general, disable | select, target)) return true;
        if (!scratch.update(general, disable, disable)) return false;
        IODelay(100);
        const bool switched = scratch.update(general, select, target);
        IODelay(100);
        return scratch.update(general, disable, 0) && switched &&
               scratch.matches(general, disable | select, target);
    }

    enum ComboOffset : unsigned {
        mode = 0, comReset = 4, comPower = 8, swi = 0xc, typeC = 0x10, resetMux = 0x1c,
        txA = 0x400, rxA = 0x600, txB = 0xa00, rxB = 0xc00, serdes = 0x1000,
        pcsBase = 0x1400, pcsStatus = 0x1414, pcsPower = 0x1440, pcsStart = 0x1444,
        pcsClamp = 0x148c, usbBase = 0x1700, autonomous = 0x1708, clearIrq = 0x1714,
        dpPower = 0x2218
    };
    static constexpr unsigned usbMode = 1, dpMode = 2, usb4Mode = 4;
    static constexpr unsigned dpHold = 3, ssHold = 12, phyStatus = 1u << 6;

    bool routed(unsigned target, unsigned direction) const {
        // Firmware may hand off a disabled DP half in hardware reset mode.
        const unsigned held = target == dpMode ? ssHold : 0;
        const unsigned mask = target == usbMode ? ssHold : dpHold | ssHold;
        return qmp.matches(comPower, 1, 1) && qmp.matches(comReset, 1, 0) &&
               qmp.matches(mode, 7, target) && qmp.matches(typeC, 7, direction) &&
               qmp.matches(resetMux, mask, held) && qmp.matches(swi, 3, 0);
    }

    bool usbRunning() const {
        return qmp.matches(pcsPower, 1, 1) && qmp.matches(pcsBase, 1, 0) &&
               qmp.matches(pcsStart, 3, 3) && qmp.matches(pcsStatus, phyStatus, 0);
    }

    bool resumeUsb() {
        if (qmp.matches(autonomous, 0x13, 0)) return true;
        if (!qmp.update(pcsClamp, 1, 1) || !qmp.update(autonomous, 0x13, 0)) return false;
        const uint32_t value = qmp.read(clearIrq);
        if (value == UINT32_MAX) return false;
        qmp.write(clearIrq, value | 1);
        qmp.write(clearIrq, value & ~1u);
        return true;
    }

    bool stopUsb() {
        return qmp.update(pcsBase, 1, 1) && qmp.update(pcsStart, 3, 0) &&
               qmp.update(pcsPower, 1, 0);
    }

    bool route(unsigned target, unsigned direction) {
        // The DP client has released both pairs. Hold the local PCS blocks
        // across PORTSELECT and MODE, then release only assigned functions.
        const unsigned release = ((target & usbMode) ? ssHold : 0) |
                                 ((target & dpMode) ? dpHold : 0);
        return qmp.update(comPower, 1, 1) && qmp.update(resetMux, 15, 15) &&
               qmp.update(typeC, 7, direction) && qmp.update(mode, 7, target) &&
               qmp.update(resetMux, release, 0) && qmp.update(swi, 3, 0) &&
               qmp.update(comReset, 1, 0) && qmp.update(pcsPower, 1, 1) &&
               routed(target, direction);
    }

    template <unsigned N>
    void tune(unsigned bank, const RadxaQ8BTypeCPhyTuning::Trim (&settings)[N]) {
        for (const auto &trim : settings) qmp.write(bank + trim.offset, trim.value);
    }

    int startUsb(bool flipped, bool shared) {
        using namespace RadxaQ8BTypeCPhyTuning;
        tune(serdes, usbPll);
        // DP owns B on CC1 and A on CC2. Its TX termination and lane-mode
        // registers overlap USB3's. Pure USB initializes both directions.
        if (!shared || !flipped) tune(txA, usbTx);
        if (!shared || flipped) tune(txB, usbTx);
        if (!shared || !flipped) tune(rxA, usbRx);
        if (!shared || flipped) tune(rxB, usbRx);
        tune(pcsBase, pcs);
        tune(usbBase, pcsUsb);
        if (!resumeUsb() || !qmp.update(pcsBase, 1, 0) ||
            !qmp.update(pcsStart, 3, 3)) return -EIO;
        if (qmp.wait(pcsStatus, phyStatus, 0, 10000, 200))
            return usbRunning() && selectUtmi(false) ? 0 : -EIO;
        const uint32_t status = qmp.read(pcsStatus);
        IOLog("[q8b-typec] QMP %x PCS status=%x\n", port->qmp, status);
        if (status == UINT32_MAX || !stopUsb() || !hsReady() || !selectUtmi(true)) return -EIO;
        return kUsb2Only;
    }

    int configure(bool flipped, unsigned lanes, bool first) {
        if (!enableController(true)) return -ETIMEDOUT;
        if (!enableAux()) return -EIO;
        const uint32_t common = gcc.read(port->commonReset);
        const uint32_t usb = gcc.read(port->ssReset);
        if (common == UINT32_MAX || usb == UINT32_MAX) return -EIO;
        // The common block can belong to DP even with USB3 held in reset.
        // Check its owner before touching the USB PLL, PIPE muxes or lanes.
        // Ignore stale lane and DP power bits while COM itself is down.
        uint32_t current = 0;
        if (!(common & 1)) {
            const uint32_t powerState = qmp.read(comPower);
            const uint32_t reset = qmp.read(comReset);
            if (powerState == UINT32_MAX || reset == UINT32_MAX) return -EIO;
            if ((powerState & 1) && !(reset & 1)) current = qmp.read(mode);
        }
        if (current == UINT32_MAX) return -EIO;
        if (current & usb4Mode) return -EBUSY;
        // DP_PHY_PD_CTL is read-only here. The DP owner writes PSR_PWRDN
        // (2) once both the transmitter and AUX are idle.
        const bool activeDp = (current & dpMode) && !qmp.matches(resetMux, dpHold, dpHold) &&
                              !qmp.matches(dpPower, 1, 0);
        const unsigned direction = flipped ? 3 : 2;
        unsigned target = usbMode;
        if (lanes == 2) target |= dpMode;
        if (lanes == 4) target = dpMode;
        const bool inherited = first && !lanes && activeDp;
        if (inherited) target = current & 3;
        const bool same = current && !(usb & 1) && routed(target, direction);
        if (activeDp && !same) return -EBUSY;
        if (!enableHs() || (first && !session(false))) return -EIO;

        if (same && (target == dpMode || usbRunning())) {
            if (!enablePipe()) return -EIO;
            if (target == dpMode) {
                if (!selectUtmi(true)) return -EIO;
                return inherited ? kUsb2Only : 0;
            }
            return resumeUsb() && selectUtmi(false) ? 0 : -EIO;
        }
        if (activeDp) {
            // Preserve a running DP link even if firmware left SS down.
            if (!enablePipe() || !selectUtmi(true)) return -EIO;
            return kUsb2Only;
        }
        if (!selectUtmi(true)) return -EIO;
        if ((current & usbMode) && !(usb & 1) && !stopUsb()) return -EIO;

        // Keep the core clocked from UTMI while USB3 restarts. The common
        // USB4/DP BCR is only released if firmware left it asserted. Never
        // pulse it, a DP PLL, another wrapper, or a shared fabric reset.
        if (!pulse(port->ssReset, 1) || !gcc.update(port->commonReset, 1, 0) ||
            !enablePipe() || !route(target, direction)) return -EIO;
        // Keep GCC PIPE enabled even with all four pairs assigned to DP.
        if (target == dpMode) return 0;
        return startUsb(flipped, target == (usbMode | dpMode));
    }
};
