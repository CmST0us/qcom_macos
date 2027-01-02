// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>
#include <sys/errno.h>
#ifndef QCOM_MACOS_VIDEO_POWER_TEST
#include <IOKit/IOLib.h>
#endif

// Radxa linux-7.0.11 d054b30afa13: gcc-sc8280xp, videocc-sm8350, gdsc,
// clk-alpha-pll, clk-rcg2 and iris_vpu_common. Offsets are bytes.
// Serialized by the Iris lock. Hold the video interconnect and RPMh votes
// from before controllerOn through shutdown. sc8280xp.dtsi iris_opp_table
// requires MX/MMCX >= SVS/LOW_SVS at 240 MHz or NOM/TURBO_L1 at 560 MHz.
class RadxaQ8BVideoPower {
public:
    // First failed step and its unmodified register sample survive unwind.
    enum Step : uint32_t {
        Mapping = 1, Sequence, GccAhb, GccXo, VideoAhb, VideoXo,
        CheckAxi, CheckCore, CheckCodec, CoreDivider, CodecDivider, Park,
        CorePower, BusReset, CoreReset, AxiClock, PllCheck, PllConfig,
        PllCalibration, PllLock, RootSelect, CoreClock, CodecPower, CodecClock,
        HardwareMode, SoftwareMode, CodecGate, CodecCollapse, CoreGate,
        RootPark, PllStandby, AxiGate, CoreCollapse, PllLatch
    };
    uint32_t stage = 0;
    uint32_t status = 0;

    RadxaQ8BVideoPower() = default;
    RadxaQ8BVideoPower(const RadxaQ8BVideoPower &) = delete;
    RadxaQ8BVideoPower &operator=(const RadxaQ8BVideoPower &) = delete;

    // GCC base 0x00100000 (through 0x2802b), VIDEO_CC base 0x0abf0000.
    // Mapping is allowed before the RPMh votes. Defer all MMIO until power-on.
    bool setup(volatile uint8_t *gcc, volatile uint8_t *videocc, bool fast = false) {
        if (level != Idle) return false;
        stage = status = 0;
        gccBase = videoBase = nullptr;
        if (!gcc || !videocc || gcc == videocc ||
            ((reinterpret_cast<uintptr_t>(gcc) | reinterpret_cast<uintptr_t>(videocc)) & 3)) {
            stage = Mapping;
            return false;
        }
        gccBase = gcc;
        videoBase = videocc;
        // ftbl_video_cc_mvs0_clk_src_8280xp, PLL0 main at 720 or 1680 MHz.
        // Both use a 19.2 MHz reference and a fractional multiplier of 1/2.
        pllL = fast ? 0x57 : 0x25;
        return true;
    }

    // A start failure can be fully unwound while stage retains its cause.
    bool idle() const { return level == Idle; }

    int controllerOn() {
        if (!gccBase || level != Idle) return invalidSequence();
        stage = status = 0;
        if (startController()) return 0;
        failed();
        controllerOff();
        return -EIO;
    }

    int hardwareOn() {
        if (level != CoreRunning || stage) return invalidSequence();
        step = CodecPower;
        level = CodecDomain;
        if (powerUp(Mvs0Gdsc)) {
            step = CodecClock;
            level = CodecRunning;
            if (enable(Mvs0)) return 0;
        }
        // IrisCore calls only power_off_controller on this error path.
        failed();
        hardwareOff();
        return -EIO;
    }

    int hwmode() {
        if (level != CodecRunning || stage) return invalidSequence();
        step = HardwareMode;
        level = HardwareControlled;
        if (!modify(Mvs0Gdsc, HwControl, HwControl)) return failed();
        delay(1);
        // Hardware may have collapsed the domain already.
        if (!matches(Mvs0Gdsc, HwControl | Collapse, HwControl)) return failed();
        return 0;
    }

    void hardwareOff() {
        if (level == HardwareControlled) {
            step = SoftwareMode;
            if (!modify(Mvs0Gdsc, HwControl, 0)) { failed(); return; }
            delay(1);
            if (!poll(Mvs0Gdsc, PowerOn | HwControl | Collapse, PowerOn, 2000)) {
                failed();
                return;
            }
            level = CodecRunning;
        }
        if (level == CodecRunning) {
            step = CodecGate;
            if (!modify(Mvs0, Enable, 0)) { failed(); return; }
            // Voted branch, another voter may keep CLK_OFF deasserted.
            delay(10);
            level = CodecDomain;
        }
        if (level == CodecDomain) {
            step = CodecCollapse;
            if (!powerDown(Mvs0Gdsc)) { failed(); return; }
            level = CoreRunning;
        }
    }

    void controllerOff() {
        if (level > CoreRunning) {
            hardwareOff();
            if (level > CoreRunning) return;
        }
        if (level == CoreRunning) {
            step = CoreGate;
            if (!modify(Mvs0c, Enable, 0) || !poll(Mvs0c, ClockOff, ClockOff, 200)) {
                failed();
                return;
            }
            level = Root;
        }
        if (level == Root) {
            step = RootPark;
            if (!selectRoot(0)) { failed(); return; }
            level = Pll;
        }
        if (level == Pll) {
            step = PllStandby;
            if (ownPll && !standby()) { failed(); return; }
            ownPll = false;
            level = Bus;
        }
        if (level == Bus) {
            step = AxiGate;
            if (!modify(Axi, Enable, 0)) { failed(); return; }
            level = ControllerDomain;
        }
        // A failed reset readback can leave the pulse asserted. Complete
        // its release before collapsing the domain or allowing a retry.
        if (level == ResettingBus || level == ResettingCore) {
            if (!modify(level == ResettingBus ? Axi : Mvs0c, Ares, 0)) {
                failed();
                return;
            }
            level = ControllerDomain;
        }
        if (level == ControllerDomain) {
            step = CoreCollapse;
            if (!powerDown(Mvs0cGdsc)) { failed(); return; }
            level = Idle;
        }
        if (level == Parking) {
            step = Park;
            if (!selectRoot(0)) { failed(); return; }
            level = Idle;
        }
    }

private:
    // Record the acquired prefix before requesting transitions so a timeout
    // can be unwound. A failed teardown stops at the first unsafe dependency.
    enum Level : uint8_t {
        Idle, Parking, ControllerDomain, ResettingBus, ResettingCore, Bus, Pll, Root, CoreRunning,
        CodecDomain, CodecRunning, HardwareControlled
    };
    Level level = Idle;
    bool ownPll = false;
    bool latchPending = false;
    uint16_t pllL = 0;
    volatile uint8_t *gccBase = nullptr;
    volatile uint8_t *videoBase = nullptr;
    Step step = Mapping;
    uint32_t sample = 0;

    enum Register : uint32_t {
        GccVideoAhb = 0x28004, Axi = 0x28010, GccVideoXo = 0x28028,
        Mode = 0x42c, L = 0x430, CalL = 0x434, User = 0x438, UserHi = 0x43c,
        Config = 0x444, ConfigHi = 0x448, ConfigHi1 = 0x44c, TestHi1 = 0x458,
        OpMode = 0x464, Alpha = 0x46c,
        Cmd = 0xb94, Cfg = 0xb98, Mvs0cGdsc = 0xbf8, Mvs0c = 0xc34,
        Mvs0cDiv = 0xc54, Mvs0Gdsc = 0xd18, Mvs0 = 0xd34, Mvs0Div = 0xd54,
        Ahb = 0xe58, Xo = 0xf34
    };
    static constexpr uint32_t Enable = 1, Hwcg = 2, Ares = 4, ClockOff = 1u << 31;
    static constexpr uint32_t Collapse = 1, HwControl = 2, Retain = 1u << 11, PowerOn = 1u << 31;
    static constexpr uint32_t Update = 1, Force = 2, Dirty = 16, RootOff = 1u << 31;
    static constexpr uint32_t Output = 1, ResetN = 4, Calibrated = 1u << 11, Lock = 1u << 31;
    static constexpr uint32_t AckLatch = 1u << 13, Latch = 1u << 14, UpdateBypass = 1u << 23;
    static constexpr uint32_t HalfAlpha = 0x8000;

    int invalidSequence() {
        if (!stage) {
            stage = Sequence;
            status = level;
        }
        return -EINVAL;
    }

    int failed() {
        if (!stage) {
            stage = step;
            status = sample;
        }
        return -EIO;
    }

    static void delay(unsigned us) {
#ifdef QCOM_MACOS_VIDEO_POWER_TEST
        RadxaQ8BVideoPowerTestIO::delay(us);
#else
        IODelay(us);
#endif
    }

    bool read(Register reg) {
        volatile uint8_t *base = reg >= GccVideoAhb ? gccBase : videoBase;
#ifdef QCOM_MACOS_VIDEO_POWER_TEST
        sample = RadxaQ8BVideoPowerTestIO::read(base, reg);
#else
        sample = *reinterpret_cast<volatile uint32_t *>(base + reg);
#endif
        return sample != UINT32_MAX;
    }

    void write(Register reg, uint32_t value) {
        volatile uint8_t *base = reg >= GccVideoAhb ? gccBase : videoBase;
#ifdef QCOM_MACOS_VIDEO_POWER_TEST
        RadxaQ8BVideoPowerTestIO::write(base, reg, value);
#else
        *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
        __asm__ volatile("dsb sy" ::: "memory");
#endif
    }

    bool matches(Register reg, uint32_t mask, uint32_t expected) {
        return read(reg) && (sample & mask) == expected;
    }

    bool modify(Register reg, uint32_t mask, uint32_t bits) {
        if (!read(reg)) return false;
        if ((sample & mask) == bits) return true;
        write(reg, (sample & ~mask) | bits);
        return matches(reg, mask, bits);
    }

    bool poll(Register reg, uint32_t mask, uint32_t expected, unsigned timeout) {
        for (unsigned i = 0; ; ++i) {
            if (!read(reg)) return false;
            if ((sample & mask) == expected) return true;
            if (i == timeout) return false;
            delay(1);
        }
    }

    bool running(Register reg) {
        for (unsigned i = 0; i < 200; ++i) {
            if (!read(reg)) return false;
            if (!(sample & ClockOff) || ((sample >> 28) & 7) == 2) return true;
            delay(1);
        }
        return false;
    }

    bool enable(Register reg) {
        if (!modify(reg, Enable, Enable)) return false;
        // GCC_VIDEO_AXI0 is BRANCH_HALT_SKIP, MVS0 is voted with HWCG.
        if (reg == Axi || (reg == Mvs0 && (sample & Hwcg))) return true;
        return running(reg);
    }

    bool videoAccessClocks() {
        // Like qcom_branch_set_clk_en(), issue both always-on requests.
        // Q8B can read back zero at 0xe58. Use CLK_OFF / NoC FSM as the
        // running indication rather than treating the request as an ACK.
        step = VideoAhb;
        if (!read(Ahb)) return false;
        if (!(sample & Enable)) write(Ahb, sample | Enable);
        step = VideoXo;
        if (!read(Xo)) return false;
        if (!(sample & Enable)) write(Xo, sample | Enable);
        step = VideoAhb;
        if (!running(Ahb)) return false;
        step = VideoXo;
        return running(Xo);
    }

    bool powerUp(Register reg) {
        // EN_REST_WAIT=2, EN_FEW_WAIT=8, CLK_DIS_WAIT=2, software control.
        if (!modify(reg, 0xfff006, 0x282000) || !modify(reg, Collapse, 0) ||
            !poll(reg, PowerOn | Collapse, PowerOn, 2000)) return false;
        delay(1);
        return modify(reg, Retain, Retain);
    }

    bool powerDown(Register reg) {
        return modify(reg, Collapse, Collapse) &&
               poll(reg, PowerOn | Collapse, Collapse, 2000);
    }

    bool reset(Register reg) {
        if (!read(reg)) return false;
        level = reg == Axi ? ResettingBus : ResettingCore;
        write(reg, sample | Ares);
        const bool asserted = matches(reg, Ares, Ares);
        if (!asserted) failed();
        delay(400);
        if (!modify(reg, Ares, 0)) return false;
        level = ControllerDomain;
        return asserted;
    }

    bool selectRoot(uint32_t cfg) {
        // RCG2 shared parent. Only drop the PLL after the active mux has
        // acknowledged parking on XO, even if the CFG shadow reads as XO.
        constexpr uint32_t fields = (1u << 20) | (3u << 12) | (7u << 8) | 31u;
        if (!poll(Cmd, Update, 0, 500)) return false;
        if (level == Idle) level = Parking;
        write(Cmd, Force);
        if (!poll(Cmd, Force | RootOff, Force, 500) || !modify(Cfg, fields, cfg)) return false;
        write(Cmd, Force | Update);
        if (!poll(Cmd, Update | Dirty, 0, 500) || !matches(Cfg, fields, cfg)) return false;
        write(Cmd, 0);
        return matches(Cmd, Force | Dirty | Update, 0);
    }

    bool runPll() {
        write(OpMode, 1);
        return matches(OpMode, 1, 1) && poll(Mode, Lock, Lock, 1500) &&
               modify(User, 7, 7) && modify(Mode, Output, Output);
    }

    bool standby() {
        if (!modify(Mode, Output | Latch, 0) || !modify(User, 7, 0)) return false;
        write(OpMode, 0);
        return matches(OpMode, 1, 0);
    }

    bool setStandbyRate(Register reg, uint32_t value) {
        if (!read(reg)) return false;
        if ((sample & 0xffff) == value) return true;
        // A shadow readback can match even after a failed latch. Keep the
        // request pending across unwind until hardware acknowledges it.
        latchPending = true;
        write(reg, (sample & ~0xffffu) | value);
        return matches(reg, 0xffff, value);
    }

    bool configurePll(uint32_t mode) {
        constexpr uint32_t retained = ResetN | Calibrated | UpdateBypass;
        if ((mode & retained) == retained) {
            return matches(CalL, 0xffff, 0x44) && matches(UserHi, 0x805, 0x805) &&
                   setStandbyRate(L, pllL) && setStandbyRate(Alpha, HalfAlpha);
        }
        // Cold configuration takes effect on RESET_N. A PLL already out
        // of reset also needs the 5LPE latch after restoring lost state.
        latchPending = (mode & ResetN) != 0;
        write(L, pllL);
        write(CalL, 0x44);
        write(Alpha, HalfAlpha);
        write(Config, 0x20485699);
        write(ConfigHi, 0x2261);
        write(ConfigHi1, 0x2a9a699c);
        write(UserHi, 0x805);
        write(TestHi1, 0x01800000);
        return matches(L, 0xffff, pllL) && matches(CalL, 0xffff, 0x44) &&
               matches(Alpha, 0xffff, HalfAlpha) && matches(UserHi, 0x805, 0x805) &&
               modify(Mode, UpdateBypass, UpdateBypass) && modify(Mode, ResetN, ResetN);
    }

    bool startPll() {
        step = PllCheck;
        if (!matches(Mode, Latch, 0)) return false;
        const uint32_t mode = sample;
        if (!read(OpMode)) return false;
        // Preserve a bootloader-owned PLL. A different live rate would
        // invalidate both the fixed dividers and the voltage assumptions.
        if ((sample & 1) || (mode & Output))
            return (sample & 1) && (mode & Output) && !latchPending &&
                   matches(L, 0xffff, pllL) && matches(Alpha, 0xffff, HalfAlpha) &&
                   matches(User, 1, 1) && poll(Mode, Lock, Lock, 1500);
        if (!matches(User, 1u << 21, 0)) return false; // Lucid 5LPE vote-run

        step = PllConfig;
        if (!configurePll(mode)) return false;
        ownPll = true;
        if (latchPending) {
            // Lucid 5LPE set_rate, with the root parked and outputs gated.
            step = PllLatch;
            if (!matches(Mode, AckLatch, 0) || !modify(Mode, Latch, Latch)) return false;
            delay(1);
            if (!matches(Mode, AckLatch, AckLatch) || !modify(Mode, Latch, 0)) return false;
            delay(100);
            latchPending = false;
        }
        if (!matches(Mode, ResetN | Latch, ResetN)) return false;
        if (!(sample & Calibrated)) {
            step = PllCalibration;
            if (!runPll() || !standby()) return false;
        }
        step = PllLock;
        return runPll();
    }

    bool startController() {
        // Keep the four access clocks on across collapse as Linux does.
        step = GccAhb;
        if (!enable(GccVideoAhb)) return false;
        step = GccXo;
        if (!enable(GccVideoXo)) return false;
        if (!videoAccessClocks()) return false;

        // Refuse to reset or reparent a live engine.
        step = CheckAxi;
        if (!matches(Axi, Enable, 0)) return false;
        step = CheckCore;
        if (!matches(Mvs0c, Enable, 0)) return false;
        step = CheckCodec;
        if (!matches(Mvs0, Enable, 0) || !matches(Mvs0Gdsc, HwControl, 0)) return false;
        // Both dividers are read-only. Reject an unexpected ratio before reset.
        step = CoreDivider;
        if (!matches(Mvs0cDiv, 15, 1)) return false; // /2, 360 or 840 MHz
        step = CodecDivider;
        if (!matches(Mvs0Div, 15, 2)) return false;  // /3, 240 or 560 MHz
        step = Park;
        if (!selectRoot(0)) return false;

        step = CorePower;
        level = ControllerDomain;
        if (!powerUp(Mvs0cGdsc)) return false;
        step = BusReset;
        if (!reset(Axi)) return false;
        step = CoreReset;
        if (!reset(Mvs0c)) return false;
        step = AxiClock;
        level = Bus;
        if (!enable(Axi)) return false;
        level = Pll;
        if (!startPll()) return false;
        step = RootSelect;
        level = Root;
        if (!selectRoot(0x101)) return false; // PLL0 main, HID divide by 1
        step = CoreClock;
        level = CoreRunning;
        return enable(Mvs0c);
    }
};
