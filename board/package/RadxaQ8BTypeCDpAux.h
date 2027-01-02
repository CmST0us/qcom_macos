// SPDX-License-Identifier: BSD-2-Clause-Patent
// Protocol and register references, Linux v7.0:
// drivers/gpu/drm/msm/dp/{dp_aux.c,dp_reg.h,dp_link.c}
// include/drm/display/drm_dp.h, drivers/gpu/drm/display/drm_dp_helper.c
// drivers/gpu/drm/drm_edid.c (DMT 0x52, CTA VIC 16 and detailed timings)
// and sound/core/pcm_drm_eld.c (CTA audio descriptors).
#pragma once
#include "RadxaQ8BTypeCDpHardware.h"

namespace RadxaQ8BTypeCDp {

// The mirror has fixed blanking. DP MSA can describe either sync polarity
// without retiming the DPU. Do not infer a mode from active dimensions alone.
struct Timing {
    uint32_t polarity;
    bool audio;

    bool detailed(const uint8_t *d) {
        // EDID DTD: 10 kHz clock, 12-bit active and blanking fields,
        // separate digital sync, progressive, no stereo or borders.
        if ((d[0] | (d[1] << 8)) != 14850 || (d[17] & 0xf9) != 0x18 ||
            d[15] || d[16]) return false;
        if ((d[2] | ((d[4] & 0xf0) << 4)) != 1920 ||
            (d[3] | ((d[4] & 15) << 8)) != 280 ||
            (d[5] | ((d[7] & 0xf0) << 4)) != 1080 ||
            (d[6] | ((d[7] & 15) << 8)) != 45) return false;
        if (d[8] != 88 || d[9] != 44 || d[10] != 0x45 || d[11]) return false;
        polarity = (d[17] & 2 ? 0 : bit(15)) | (d[17] & 4 ? 0 : bit(31));
        return true;
    }

    bool descriptors(const uint8_t *block, unsigned offset) {
        for (; offset + 18 <= 127; offset += 18)
            if (detailed(block + offset)) return true;
        return false;
    }

    bool base(const uint8_t *block) {
        if (descriptors(block, 54)) return true;
        // EDID standard timing for DMT 0x52, 16:9 1920x1080 at 60 Hz.
        for (unsigned i = 38; i < 54; i += 2) {
            if (block[i] == 0xd1 && block[i + 1] == 0xc0) {
                polarity = bit(31) | bit(15);
                return true;
            }
        }
        return false;
    }

    bool cta(const uint8_t *block) {
        unsigned end = block[2];
        if (block[0] != 2 || (end && end < 4) || end > 127) return false;
        bool stereo = block[1] >= 2 && (block[3] & 0x40); // CTA Basic Audio
        bool rgb = false;
        if (block[1] >= 3) {
            for (unsigned i = 4; i < end;) {
                const unsigned header = block[i++];
                unsigned next = i + (header & 31);
                if (next > end) return false;
                if ((header >> 5) == 1 && (next - i) % 3 == 0) {
                    for (unsigned j = i; j < next; j += 3) {
                        // LPCM, channels minus one, 48 kHz, 16-bit samples.
                        if ((block[j] & 0xf8) == 8 && (block[j] & 7) &&
                            (block[j + 1] & 4) && (block[j + 2] & 1)) stereo = true;
                    }
                } else if ((header >> 5) == 2) {
                    // A 4:2:0-only extended block cannot authorize RGB888.
                    for (unsigned j = i; j < next; ++j)
                        if (block[j] == 16 || block[j] == 0x90) rgb = true;
                }
                i = next;
            }
        }
        audio = audio || stereo;
        if (!rgb) return end && descriptors(block, end);
        polarity = 0;
        return true;
    }
};

struct Receiver {
    uint8_t rev, rate, lanes, interval;
    bool enhanced, branch;
    unsigned pattern;

    int parse(const uint8_t *dpcd) {
        rev = dpcd[0];
        rate = dpcd[1];
        lanes = dpcd[2] & 31;
        interval = dpcd[14] & 0x7f;
        if (rev < 0x10 || rev == 0xff || interval > 4 ||
            (lanes != 1 && lanes != 2 && lanes != 4)) return -EIO;
        if (rate < 6 || rate == 0xff || (dpcd[6] & 3) == 2) return -ENOTSUP;
        enhanced = rev >= 0x11 && (dpcd[2] & 0x80);
        branch = dpcd[5] & 1;
        pattern = 2;
        if (rev >= 0x12 && (dpcd[2] & 0x40)) pattern = 3;
        if (rev >= 0x14 && (dpcd[3] & 0x80)) pattern = 4;
        return 0;
    }

    void delay(bool recovery) const {
        if (interval && (!recovery || rev < 0x14)) IOSleep(4 * interval);
        else IODelay(recovery ? 100 : 400);
    }
};

struct AuxChannel {
    Hardware &hw;
    uint32_t lastInterrupt = 0;
    unsigned lastAddress = 0;

    // AHB interrupt fields are triples: raw status, W1C ack, IRQ enable.
    // Poll raw status with all interrupt enables clear. Enabling DP IRQs
    // would also signal the HDMI scanout's shared MDSS parent.
    static constexpr unsigned intr = 0x20;
    static constexpr unsigned done = bit(3), timeout = bit(9), nackDefer = bit(12);
    static constexpr unsigned i2cNack = bit(18), i2cDefer = bit(21);
    static constexpr unsigned errors = bit(6) | timeout | nackDefer | bit(15) |
                                       i2cNack | i2cDefer | bit(24) | bit(27);
    static constexpr unsigned ctrl = 0x230, fifo = 0x234, transaction = 0x238;
    static constexpr unsigned i2c = bit(8), go = bit(9), noAddress = bit(10), mot = bit(11);

    void reset() const {
        hw.dp.write(transaction, 0);
        hw.dp.write(ctrl, 2);
        IOSleep(1);
        hw.dp.write(ctrl, 0);
        hw.dp.write(0x23c, 0xffff);
        hw.dp.write(0x240, 0xffff);
        hw.dp.write(ctrl, 1);
    }

    int issue(uint32_t flags) {
        const Window &dp = hw.dp;
        dp.write(transaction, 0);
        // The controller's PHY error latch has a separate clear pulse.
        dp.read(0x2bc);
        dp.write(0x24c, 0x1f);
        dp.write(0x24c, 0x9f);
        dp.write(0x24c, 0);
        uint32_t pending = dp.read(intr);
        if (pending == UINT32_MAX) return -EIO;
        dp.write(intr, (pending & (done | errors)) << 1);
        if (!dp.matches(intr, done | errors, 0)) return -EIO;
        dp.write(transaction, flags | go);
        // Typical 16-byte native reads finish in a few hundred us. Yield
        // to the scheduler for a slow adapter or an unplug during transfer.
        for (unsigned i = 0; i < 50; ++i) {
            lastInterrupt = dp.read(intr);
            if (lastInterrupt & (done | errors)) break;
            if (i < 30) IODelay(20);
            else IOSleep(1);
        }
        dp.write(transaction, flags);
        if (lastInterrupt == UINT32_MAX) return -EIO;
        const unsigned event = lastInterrupt & (done | errors);
        dp.write(intr, event << 1);
        if (event == done) return 0;
        if (!event || (event & timeout)) return -ETIMEDOUT;
        if (event & (bit(6) | bit(15) | bit(24) | bit(27))) return -EIO;
        if ((event & i2cNack) || ((event & i2cDefer) && (event & done))) return -ENXIO;
        return -EAGAIN; // Native NACK/DEFER share a bit. Retry only a bounded number.
    }

    int transfer(unsigned address, uint8_t *data, unsigned length, bool read,
                 bool overI2c = false) {
        if (!length || length > 16 || address > 0xfffff) return -EINVAL;
        lastAddress = address;
        const Window &dp = hw.dp;
        const unsigned flags = overI2c ? (i2c | noAddress | (read ? 0 : mot)) : 0;
        for (unsigned attempt = 0; attempt < 8; ++attempt) {
            // A single AUX request, big-endian 20-bit address and byte count minus one.
            dp.write(fifo, bit(31) | (read ? bit(12) : 0) | ((address >> 16) << 8));
            dp.write(fifo, address & 0xff00);
            dp.write(fifo, (address & 0xff) << 8);
            dp.write(fifo, (length - 1) << 8);
            if (!read)
                for (unsigned i = 0; i < length; ++i) dp.write(fifo, uint32_t(data[i]) << 8);
            int rc = issue(flags);
            // A native timeout leaves the AUX FIFO stalled on some hubs.
            // Repeat the same DPCD transaction once with a fresh FIFO.
            if (rc == -ETIMEDOUT && !overI2c && !attempt) {
                reset();
                continue;
            }
            if (rc == -EAGAIN) {
                IODelay(500);
                continue;
            }
            if (rc || !read) return rc;
            dp.write(fifo, bit(31) | 1);
            dp.read(fifo); // Reply byte precedes the indexed payload.
            for (unsigned i = 0; i < length; ++i) {
                const uint32_t word = dp.read(fifo);
                if (((word >> 16) & 0xff) != i) return -EIO;
                data[i] = uint8_t(word >> 8);
            }
            return 0;
        }
        return -EAGAIN;
    }

    int read(unsigned address, uint8_t *data, unsigned count) {
        return transfer(address, data, count, true);
    }

    int write(unsigned address, uint8_t value) {
        return transfer(address, &value, 1, false);
    }

    int readBlock(unsigned block, uint8_t *data) {
        // Qualcomm ends each I2C read with STOP. Resend segment and
        // offset for each 16-byte chunk, including after a bus reset.
        for (unsigned start = 0; start < 128; start += 16) {
            uint8_t segment = uint8_t(block >> 1);
            uint8_t offset = uint8_t(block * 128 + start);
            int rc = 0;
            for (unsigned attempt = 0; attempt < 3; ++attempt) {
                rc = segment ? transfer(0x30, &segment, 1, false, true) : 0;
                if (!rc) rc = transfer(0x50, &offset, 1, false, true);
                if (!rc) rc = transfer(0x50, data + start, 16, true, true);
                if (!rc) break;
                reset();
            }
            if (rc) return rc;
        }
        unsigned sum = 0;
        for (unsigned i = 0; i < 128; ++i) sum += data[i];
        return (sum & 255) ? -EBADMSG : 0;
    }

    int findTiming(Timing &timing) {
        uint8_t block[128];
        int rc = readBlock(0, block);
        if (rc) return rc;
        constexpr uint8_t signature[] = {0, 255, 255, 255, 255, 255, 255, 0};
        for (unsigned i = 0; i < sizeof(signature); ++i)
            if (block[i] != signature[i]) return -EBADMSG;
        if (block[18] != 1) return -ENOTSUP;
        bool matched = timing.base(block);
        const unsigned extensions = block[126];
        for (unsigned i = 1; i <= extensions; ++i) {
            rc = readBlock(i, block);
            if (rc == -EBADMSG) continue;
            if (rc) return matched ? 0 : rc;
            if (timing.cta(block)) matched = true;
            if (matched && timing.audio) break;
        }
        return matched ? 0 : -ENOTSUP;
    }

    int capabilities(Receiver &sink) {
        uint8_t base[16], extended[16];
        constexpr uint8_t trims[] = {0x13, 0x23, 0x1d, 0x20};
        int rc = -EIO;
        for (uint8_t trim : trims) {
            hw.auxCalibration = trim;
            hw.phy.write(Hardware::auxTrim, trim);
            reset();
            rc = read(0, base, sizeof(base));
            if (!rc) break;
        }
        if (rc) return rc;
        const uint8_t *caps = base;
        if (base[14] & 0x80) {
            rc = read(0x2200, extended, sizeof(extended));
            if (rc) return rc;
            if (extended[0] >= base[0]) caps = extended;
        }
        return sink.parse(caps);
    }

    int wake(const Receiver &sink) {
        uint8_t value;
        int rc;
        if (sink.rev >= 0x11) {
            rc = read(0x600, &value, 1);
            if (rc) return rc;
            for (unsigned i = 0; i < 3; ++i) {
                rc = write(0x600, (value & ~3u) | 1);
                IOSleep(1);
                if (!rc) break;
            }
            if (rc) return rc;
        }
        if (!sink.branch) return 0;
        // The upstream side of a hub must present an SST sink before DDC.
        if (sink.rev >= 0x12) {
            rc = read(0x21, &value, 1);
            if (rc) return rc;
            if (value & 1) {
                rc = write(0x111, 0);
                if (rc) return rc;
            }
        }
        rc = read(0x200, &value, 1);
        if (rc) return rc;
        return (value & 0xbf) ? 0 : -ENXIO;
    }
};

} // namespace RadxaQ8BTypeCDp
