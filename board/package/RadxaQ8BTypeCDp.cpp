// SPDX-License-Identifier: BSD-2-Clause-Patent
// MDSS0 DP0/1 SST, SC8280XP. Register semantics and link protocol:
// Linux v7.0 drivers/gpu/drm/msm/dp/{dp_ctrl.c,dp_panel.c,dp_reg.h},
// drivers/gpu/drm/display/drm_dp_helper.c and include/drm/display/drm_dp.h.
// The fixed mirror permits integer MSA and transfer-unit calculations.
#include "RadxaQ8BTypeCDp.h"
#include "RadxaQ8BTypeCDpAux.h"
#include "RadxaQ8BDpu.h"

namespace {
using namespace RadxaQ8BTypeCDp;

constexpr unsigned linkCtrl = 0x400, state = 0x404, config = 0x408, ready = 0x440;
constexpr unsigned streamEvents = 0x24, videoReady = 1, idleSent = 8;
constexpr unsigned clockRecovered = 1, equalized = 7;

unsigned nibble(const uint8_t *bytes, unsigned lane) {
    return (bytes[lane / 2] >> (4 * (lane % 2))) & 15;
}

bool trained(const uint8_t *status, unsigned lanes, unsigned required) {
    for (unsigned lane = 0; lane < lanes; ++lane)
        if ((nibble(status, lane) & required) != required) return false;
    return required == clockRecovered || (status[2] & 1); // interlane alignment
}

struct Drive {
    unsigned swing, pre;

    void adjust(const uint8_t *status, unsigned lanes) {
        // One DAC setting per TX bank. Use the worst request across all
        // active lanes and clip to the allowed DP drive triangle.
        swing = pre = 0;
        for (unsigned lane = 0; lane < lanes; ++lane) {
            unsigned request = nibble(status + 4, lane);
            if ((request & 3) > swing) swing = request & 3;
            if ((request >> 2) > pre) pre = request >> 2;
        }
        if (swing + pre > 3) pre = 3 - swing;
    }

    int apply(AuxChannel &aux, const LinkMode &mode) const {
        aux.hw.levels(mode, swing, pre);
        uint8_t value = uint8_t(swing | (pre << 3));
        if (swing == 3) value |= bit(2);
        if (pre == 3) value |= bit(5);
        uint8_t settings[] = {value, value, value, value};
        return aux.transfer(0x103, settings, mode.lanes, false);
    }
};

struct Port {
    IOLock *gate;
    Hardware hw;
    Receiver sink;
    const LinkMode *mode;
    unsigned index;
    uint32_t version;
    bool controller, mainEnabled, mirrorRequested, streaming;
    bool audioReady;
    const char *stage;

    IOLock *lock() {
        IOLock *current = __atomic_load_n(&gate, __ATOMIC_ACQUIRE);
        if (current) return current;
        IOLock *created = IOLockAlloc();
        if (!created) return nullptr;
        if (__atomic_compare_exchange_n(&gate, &current, created, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return created;
        IOLockFree(created);
        return current;
    }

    void resetController() const {
        const uint32_t reset = hw.dp.read(0x10);
        hw.dp.write(0x10, reset | 1);
        IOSleep(1);
        hw.dp.write(0x10, reset & ~1u);
        hw.dp.write(AuxChannel::intr, 0);
        hw.dp.write(streamEvents, 0);
    }

    int begin(unsigned number, bool flipped, unsigned lanes) {
        index = number;
        stage = "map";
        if (!hw.open(index, flipped, lanes)) return -ENOMEM;
        stage = "power";
        if (!hw.powered()) return -EAGAIN;
        stage = "mux";
        if (!hw.routed()) return -EAGAIN;
        stage = "clocks";
        if (!hw.available()) return -EBUSY;
        if (!hw.enableAux()) return -ETIMEDOUT;
        stage = "controller";
        version = hw.dp.read(0);
        if ((version >> 28) != 1) return -ENODEV;
        controller = true;
        resetController();
        // DP controller-local PLL/PHY reset. USB and the common mux
        // remain owned by the USB worker for the entire connection.
        hw.dp.write(0x14, 5);
        IOSleep(1);
        hw.dp.write(0x14, 0);
        hw.initAux();
        return 0;
    }

    bool linkClocked() const {
        return hw.clockOn(Link) && hw.clockOn(Interface) && hw.phyReady();
    }

    // The DPU may still be waiting for its release edge after a clock
    // fault. Restore the transmitter clocks locally, even with HPD low.
    // This path needs no AUX transaction with the disconnected sink.
    bool restoreMirrorClocks() {
        if (!hw.phyReady()) {
            if (!hw.powerDown()) return false;
            hw.initAux();
            if (!hw.startPhy(*mode)) return false;
        }
        if (!hw.enableLink()) return false;
        return hw.clockOn(Pixel) || hw.enablePixel(*mode);
    }

    // Keep clocks running until the DPU has positively released this
    // interface. A failed disable leaves the exact remaining claims for
    // the next worker call, including a partially armed mirror.
    int dropLink(bool sendIdle = false) {
        if (mirrorRequested) {
            if (!linkClocked() || !hw.clockOn(Pixel)) {
                if (!restoreMirrorClocks()) return -EAGAIN;
            } else if (sendIdle) {
                hw.dp.write(streamEvents, idleSent << 1);
                hw.dp.write(state, bit(8));
                if (!hw.dp.wait(streamEvents, idleSent, idleSent, 30))
                    IOLog("[Q8B] DP%u idle timeout\n", index);
                hw.dp.write(streamEvents, idleSent << 1);
            }
            if (!radxa_q8b_typec_mirror(index, false)) return -EBUSY;
            mirrorRequested = false;
        }
        if (mainEnabled) {
            if (linkClocked()) {
                hw.dp.write(state, 0);
                if (!hw.dp.replace(linkCtrl, 1, 0)) return -EIO;
            }
            // Reset before releasing LINK. If the PLL has already dropped,
            // only the AHB window above the link block is accessible.
            resetController();
            mainEnabled = false;
        }
        if (!hw.disable(Pixel) || !hw.disable(Interface) || !hw.disable(Link)) return -EIO;
        return 0;
    }

    int stop() {
        __atomic_store_n(&audioReady, false, __ATOMIC_RELEASE);
        const bool sendIdle = streaming;
        streaming = false;
        if (!hw.port) return 0;
        if (hw.owned && !hw.powered()) return -EAGAIN;
        if (controller) {
            if (!hw.routed()) return -EAGAIN;
            // The shared domains may have collapsed while unplug was
            // pending. Restore our local register clock before cleanup.
            if (!hw.clockOn(Aux) && !hw.enableAux()) return -EAGAIN;
            int rc = dropLink(sendIdle);
            if (rc) return rc;
            hw.dp.write(AuxChannel::transaction, 0);
            hw.dp.write(AuxChannel::ctrl, 0);
            if (!hw.dp.matches(AuxChannel::ctrl, 1, 0) || !hw.powerDown()) return -EIO;
            controller = false;
        }
        if (!hw.disable(Aux)) return -EIO;
        hw.close();
        mode = nullptr;
        sink = {};
        return 0;
    }

    int phase(AuxChannel &aux, Drive &drive, bool recovery) {
        stage = recovery ? "cr-ready" : "eq-ready";
        const unsigned pattern = recovery ? 1 : sink.pattern;
        const unsigned select = bit(pattern - 1);
        hw.dp.write(state, 0);
        hw.dp.write(state, select);
        if (!hw.dp.wait(ready, select << 3, select << 3, 10)) return -ETIMEDOUT;
        stage = recovery ? "cr-pattern" : "eq-pattern";
        // TPS4 uses DPCD encoding 7 and scrambling enabled.
        int rc = aux.write(0x102, uint8_t(pattern == 4 ? 7 : (pattern | 0x20)));
        if (rc) return rc;
        unsigned repeats = 0;
        const unsigned tries = recovery ? 10 : 6;
        for (unsigned i = 0; i < tries; ++i) {
            if (recovery || i) {
                stage = recovery ? "cr-drive" : "eq-drive";
                rc = drive.apply(aux, *mode);
                if (rc) return rc;
            }
            sink.delay(recovery);
            stage = recovery ? "cr-status" : "eq-status";
            uint8_t status[6];
            rc = aux.read(0x202, status, sizeof(status));
            if (rc) return rc;
            if (trained(status, mode->lanes, recovery ? clockRecovered : equalized)) return 0;
            if (!recovery && !trained(status, mode->lanes, clockRecovered)) return -ENOLINK;
            if (recovery && drive.swing == 3) return -ENOLINK;
            const unsigned previous = drive.swing;
            drive.adjust(status, mode->lanes);
            repeats = previous == drive.swing ? repeats + 1 : 0;
            if (recovery && repeats >= 5) break;
        }
        return -ENOLINK;
    }

    int train(AuxChannel &aux) {
        stage = "pll";
        if (!hw.startPhy(*mode)) return -ETIMEDOUT;
        stage = "link-clock";
        if (!hw.enableLink()) return -ETIMEDOUT;
        const Window &dp = hw.dp;
        mainEnabled = true;
        constexpr uint32_t trainingFlags = bit(22) | bit(12) | bit(8) | bit(4) | 3u;
        const uint32_t base = dp.read(linkCtrl) & ~trainingFlags; // SST, no FEC
        dp.write(linkCtrl, base);
        dp.write(linkCtrl, base | 2);
        dp.write(linkCtrl, base);
        dp.write(linkCtrl, base | bit(25) | 1);
        // SC8280XP retains PUSH_IDLE across a MAINLINK reset. Pulse the
        // controller with LINK running before TPS1 (Radxa d054b30afa13).
        resetController();
        if (!dp.matches(linkCtrl, 3, 1)) return -EIO;
        dp.write(0x438, 0xe4); // DT data-lanes <0 1 2 3>, orientation at QMP
        // LSCLK /4, 8 bpc, progressive, synchronous static Mvid.
        dp.write(config, 0x4107 | ((mode->lanes - 1) << 4) | (sink.enhanced ? 0x40 : 0));
        stage = "link-config";
        uint8_t settings[] = {uint8_t(mode->rateCode),
                              uint8_t(mode->lanes | (sink.enhanced ? 0x80 : 0))};
        int rc = aux.transfer(0x100, settings, sizeof(settings), false);
        if (rc) return rc;
        uint8_t coding[] = {0, 1}; // no spread spectrum, ANSI 8b/10b
        rc = aux.transfer(0x107, coding, sizeof(coding), false);
        if (rc) return rc;

        Drive drive = {};
        rc = phase(aux, drive, true);
        if (!rc) rc = phase(aux, drive, false);
        if (rc) {
            IOLog("[Q8B] DP%u %s rc=%d state=%x ready=%x aux=%x/%x\n", index, stage, rc,
                  dp.read(state), dp.read(ready), aux.lastAddress, aux.lastInterrupt);
        }
        dp.write(state, 0);
        // Keep the original AUX result for the caller if training failed.
        AuxChannel cleanup{hw};
        const int cleared = cleanup.write(0x102, 0);
        if (cleared) {
            if (rc) return rc;
            stage = "train-clear";
            aux.lastAddress = cleanup.lastAddress;
            aux.lastInterrupt = cleanup.lastInterrupt;
            return cleared;
        }
        sink.delay(false);
        return rc;
    }

    int chooseLink(AuxChannel &aux) {
        stage = "bandwidth";
        int rc = -ENOTSUP;
        for (const LinkMode &candidate : modes) {
            if (candidate.lanes > hw.allocation || candidate.lanes > sink.lanes ||
                candidate.rateCode > sink.rate) continue;
            if (mode) {
                // The sink completed the previous AUX request but its lanes
                // failed training. Retry on fewer lanes with sufficient bandwidth.
                rc = dropLink();
                if (rc) return rc;
                if (!hw.powerDown()) return -EIO;
                hw.initAux();
            }
            mode = &candidate;
            rc = train(aux);
            if (rc != -ENOLINK) return rc;
        }
        return rc;
    }

    void programStream(const Timing &timing) const {
        const Window &dp = hw.dp;
        const uint32_t flush = version >= 0x10020000 ? 3 : 1;
        dp.write(linkCtrl, bit(25) | (flush << 23) | 1);
        dp.write(0x42c, 0x21); // 8 bpc, full range RGB, synchronous
        dp.write(0x41c, (1125u << 16) | 2200);
        dp.write(0x420, (41u << 16) | 192);
        dp.write(0x424, timing.polarity | (5u << 16) | 44);
        dp.write(0x428, (1080u << 16) | 1920);
        dp.write(0x107c, 0); // P0 DSC DTO, uncompressed SST

        // Mvid/Nvid uses the full pixel rate, twice the wide bus clock.
        // Scale the exact reduced fraction to the hardware's 0x8000 target.
        const unsigned n = mode->pixelDenominator() / 2;
        const unsigned scale = 0x8000 / n;
        dp.write(0x410, 55 * scale);
        dp.write(0x418, n * scale * mode->vcoDiv);

        // TU payload is exactly 22 or 33 symbols. Launch after the
        // filler plus four pixel clocks of buffering in link symbols.
        constexpr unsigned pixelKHz = 148500;
        const unsigned symbol = mode->symbolKHz();
        const unsigned valid = mode->tu * 3 * pixelKHz / (mode->lanes * symbol);
        const unsigned delay = mode->tu - valid + (4 * symbol + pixelKHz - 1) / pixelKHz;
        dp.write(0x430, (delay << 16) | valid);
        dp.write(0x44c, mode->tu - 1);
        dp.write(0x434, 0);
    }

    int video(AuxChannel &aux, const Timing &timing) {
        stage = "pixel-clock";
        if (!hw.enablePixel(*mode)) return -ETIMEDOUT;
        if (!hw.dp.replace(0x1014, bit(4), bit(4))) return -EIO; // P0 wide bus
        programStream(timing);
        hw.dp.write(streamEvents, videoReady << 1);
        hw.dp.write(state, bit(7)); // SEND_VIDEO
        // The transmitter must accept SEND_VIDEO before the timing
        // engine starts. IRQs remain masked on the shared MDSS parent.
        stage = "video-ready";
        if (!hw.dp.wait(ready, 1, 1, 500)) return -ETIMEDOUT;
        hw.dp.write(streamEvents, videoReady << 1);
        stage = "mirror";
        mirrorRequested = true;
        if (!radxa_q8b_typec_mirror(index, true)) return -EAGAIN;
        stage = "video-status";
        uint8_t status[6];
        int rc = aux.read(0x202, status, sizeof(status));
        if (rc) return rc;
        if (!trained(status, mode->lanes, equalized)) return -ENOLINK;
        stage = "streaming";
        streaming = true;
        __atomic_store_n(&audioReady, timing.audio, __ATOMIC_RELEASE);
        return 0;
    }

    int connect(unsigned number, bool reversed, unsigned lanes) {
        AuxChannel aux{hw};
        Timing timing = {};
        int rc = begin(number, reversed, lanes);
        if (!rc) {
            stage = "dpcd";
            rc = aux.capabilities(sink);
        }
        if (!rc) {
            stage = "sink";
            rc = aux.wake(sink);
        }
        if (!rc) {
            stage = "edid";
            rc = aux.findTiming(timing);
        }
        if (!rc) rc = chooseLink(aux);
        if (!rc) rc = video(aux, timing);
        if (rc) {
            IOLog("[Q8B] DP%u %s rc=%d dpcd=%x rate=%u lanes=%u aux=%x/%x\n",
                  index, stage, rc, unsigned(sink.rev), mode ? mode->rateCode : 0,
                  mode ? mode->lanes : 0, aux.lastAddress, aux.lastInterrupt);
            int cleanup = stop();
            return cleanup ? cleanup : rc;
        }
        IOLog("[Q8B] DP%u 1080p60 CC%u dpcd=%x lanes=%u symbol=%ukHz audio=%u\n",
              index, reversed ? 2u : 1u, unsigned(sink.rev), mode->lanes, mode->symbolKHz(),
              unsigned(timing.audio));
        return 0;
    }

    int checkIrq() {
        AuxChannel aux{hw};
        uint8_t service[8]; // SINK_COUNT, SERVICE_IRQ_VECTOR and six link status bytes
        int rc = aux.read(0x200, service, sizeof(service));
        if (rc) return rc;
        if (service[1] & 2) {
            // Decline automated compliance requests. Only acknowledge the
            // event we consumed, leaving unrelated sink services untouched.
            rc = aux.write(0x260, 2);
            if (!rc) rc = aux.write(0x201, 2);
            if (rc) return rc;
        }
        if (sink.branch && !(service[0] & 0xbf)) return -ENXIO;
        if ((service[4] & bit(6)) || !trained(service + 2, mode->lanes, equalized))
            return -ENOLINK;
        return 0;
    }

    int update(unsigned number, bool reversed, unsigned lanes, bool hpd, bool irq) {
        if (!lanes || !hpd) return stop();
        if (streaming && hw.flipped == reversed && hw.allocation == lanes &&
            hw.powered() && hw.routed() && hw.clockOn(Aux) && hw.clockOn(Pixel) &&
            linkClocked() && hw.dp.matches(ready, 1, 1)) {
            if (!irq) return 0;
            const int rc = checkIrq();
            if (!rc) return 0;
            if (rc != -ENOLINK) {
                int cleanup = stop();
                return cleanup ? cleanup : rc;
            }
        }
        int rc = stop();
        if (rc) return rc;
        return connect(number, reversed, lanes);
    }
};

Port ports[2];
} // namespace

extern "C" int radxa_q8b_typec_dp_update(unsigned index, bool flipped, unsigned lanes,
                                         bool hpd, bool hpdIrq) {
    if (index >= 2 || (lanes && lanes != 2 && lanes != 4)) return -EINVAL;
    Port &port = ports[index];
    IOLock *lock = port.lock();
    if (!lock) return -ENOMEM;
    IOLockLock(lock);
    int rc = port.update(index, flipped, lanes, hpd, hpdIrq);
    IOLockUnlock(lock);
    return rc;
}

extern "C" bool radxa_q8b_typec_dp_audio_capable(unsigned index) {
    return index < 2 && __atomic_load_n(&ports[index].audioReady, __ATOMIC_ACQUIRE);
}
