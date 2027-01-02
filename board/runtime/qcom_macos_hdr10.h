// SPDX-License-Identifier: MIT
#ifndef QCOM_MACOS_HDR10_H
#define QCOM_MACOS_HDR10_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Read RBSP bytes directly from one escaped NAL. Errors are sticky so a
// truncated optional field cannot turn into a valid sequence of zero flags.
struct qcom_macos_hdr10_reader {
    const uint8_t *next;
    size_t left;
    unsigned zeros, byte, bits;
    bool failed;
};

static inline unsigned qcom_macos_hdr10_byte(struct qcom_macos_hdr10_reader *r)
{
    if (r->failed || !r->left) {
        r->failed = true;
        return 0;
    }
    if (r->zeros == 2 && r->next[0] <= 3) {
        if (r->next[0] != 3 || r->left < 2 || r->next[1] > 3) {
            r->failed = true;
            return 0;
        }
        ++r->next;
        --r->left;
        r->zeros = 0;
    }
    unsigned value = *r->next++;
    --r->left;
    r->zeros = value ? 0 : r->zeros + 1;
    return value;
}

static inline uint32_t qcom_macos_hdr10_bits(struct qcom_macos_hdr10_reader *r, unsigned count)
{
    uint32_t value = 0;
    for (unsigned i = 0; i < count; ++i) {
        if (!r->bits) {
            r->byte = qcom_macos_hdr10_byte(r);
            r->bits = 8;
        }
        --r->bits;
        value = (value << 1) | ((r->byte >> r->bits) & 1);
    }
    return value;
}

static inline uint32_t qcom_macos_hdr10_ue(struct qcom_macos_hdr10_reader *r, uint32_t limit)
{
    unsigned zeros = 0;
    while (!qcom_macos_hdr10_bits(r, 1)) {
        if (r->failed || ++zeros > 31) {
            r->failed = true;
            return 0;
        }
    }
    uint32_t value = (UINT32_C(1) << zeros) - 1 + qcom_macos_hdr10_bits(r, zeros);
    if (value > limit) {
        r->failed = true;
        return 0;
    }
    return value;
}

static inline bool qcom_macos_hdr10_profile(struct qcom_macos_hdr10_reader *r, unsigned layers)
{
    // profile_space 0, either tier, general_profile_idc 2 (Main 10).
    if ((qcom_macos_hdr10_byte(r) & 0xdf) != 2) return false;
    for (unsigned i = 0; i < 11; ++i) qcom_macos_hdr10_byte(r); // compatibility, constraints, level

    unsigned bytes = 0;
    for (unsigned i = 0; i < layers; ++i) {
        if (qcom_macos_hdr10_bits(r, 1)) bytes += 11; // sub_layer_profile_present_flag
        if (qcom_macos_hdr10_bits(r, 1)) ++bytes;     // sub_layer_level_present_flag
    }
    if (layers && qcom_macos_hdr10_bits(r, 2 * (8 - layers))) return false;
    for (unsigned i = 0; i < bytes; ++i) qcom_macos_hdr10_byte(r);
    return !r->failed;
}

static inline void qcom_macos_hdr10_scaling_lists(struct qcom_macos_hdr10_reader *r)
{
    for (unsigned size = 0; size < 4; ++size) {
        unsigned matrices = size == 3 ? 2 : 6;
        for (unsigned i = 0; i < matrices; ++i) {
            if (!qcom_macos_hdr10_bits(r, 1)) {
                qcom_macos_hdr10_ue(r, i);
                continue;
            }
            // Signed Exp-Golomb coefficients have the same code lengths as ue(v).
            if (size > 1) qcom_macos_hdr10_ue(r, 493); // scaling_list_dc_coef_minus8
            unsigned coefficients = size ? 64 : 16;
            for (unsigned j = 0; j < coefficients; ++j) qcom_macos_hdr10_ue(r, 256);
        }
    }
}

// H.265 7.4.8 orders negative POC differences first, nearest picture first
// on each side. A shifted difference of zero drops out of the next RPS.
static inline bool qcom_macos_hdr10_poc_before(int32_t a, int32_t b)
{
    if ((a < 0) != (b < 0)) return a < 0;
    return a < 0 ? a > b : a < b;
}

static inline bool qcom_macos_hdr10_references(struct qcom_macos_hdr10_reader *r, unsigned max_refs,
                                        unsigned poc_bits)
{
    int32_t poc[15];
    unsigned count = 0;
    unsigned sets = qcom_macos_hdr10_ue(r, 64);
    for (unsigned i = 0; i < sets; ++i) {
        if (i && qcom_macos_hdr10_bits(r, 1)) {
            // In an SPS, prediction always uses the immediately preceding set.
            bool negative = qcom_macos_hdr10_bits(r, 1);
            int32_t shift = (int32_t)qcom_macos_hdr10_ue(r, 32767) + 1;
            if (negative) shift = -shift;
            unsigned previous = count;
            count = 0;
            for (unsigned j = 0; j <= previous; ++j) {
                bool used = qcom_macos_hdr10_bits(r, 1);
                if (!used && !qcom_macos_hdr10_bits(r, 1)) continue; // use_delta_flag
                int32_t delta = shift + (j < previous ? poc[j] : 0);
                if (!delta) continue;
                if (count == max_refs) return false;
                // At most j entries have survived. Only overwrite consumed slots.
                unsigned pos = count++;
                while (pos && qcom_macos_hdr10_poc_before(delta, poc[pos - 1])) {
                    poc[pos] = poc[pos - 1];
                    --pos;
                }
                poc[pos] = delta;
            }
        } else {
            unsigned negative = qcom_macos_hdr10_ue(r, max_refs);
            unsigned positive = qcom_macos_hdr10_ue(r, max_refs - negative);
            count = negative + positive;
            int32_t delta = 0;
            for (unsigned j = 0; j < count; ++j) {
                if (j == negative) delta = 0;
                int32_t step = (int32_t)qcom_macos_hdr10_ue(r, 32767) + 1;
                delta += j < negative ? -step : step;
                poc[j] = delta;
                qcom_macos_hdr10_bits(r, 1); // used_by_curr_pic_flag
            }
        }
        if (r->failed) return false;
    }
    if (qcom_macos_hdr10_bits(r, 1)) {
        unsigned long_term = qcom_macos_hdr10_ue(r, 32);
        for (unsigned i = 0; i < long_term; ++i) qcom_macos_hdr10_bits(r, poc_bits + 1);
    }
    return !r->failed;
}

static inline void qcom_macos_hdr10_hrd(struct qcom_macos_hdr10_reader *r, unsigned layers)
{
    unsigned nal = qcom_macos_hdr10_bits(r, 1);
    unsigned vcl = qcom_macos_hdr10_bits(r, 1);
    bool sub_pic = false;
    if (nal || vcl) {
        sub_pic = qcom_macos_hdr10_bits(r, 1);
        if (sub_pic) qcom_macos_hdr10_bits(r, 19);
        qcom_macos_hdr10_bits(r, sub_pic ? 27 : 23); // scales and delay lengths
    }
    for (unsigned i = 0; i <= layers; ++i) {
        bool fixed = qcom_macos_hdr10_bits(r, 1); // fixed_pic_rate_general_flag
        if (!fixed) fixed = qcom_macos_hdr10_bits(r, 1); // fixed_pic_rate_within_cvs_flag
        bool low_delay = false;
        if (fixed) qcom_macos_hdr10_ue(r, 2047);
        else low_delay = qcom_macos_hdr10_bits(r, 1);
        unsigned cpbs = low_delay ? 1 : qcom_macos_hdr10_ue(r, 31) + 1;
        for (unsigned j = 0; j < cpbs * (nal + vcl); ++j) {
            unsigned values = sub_pic ? 4 : 2;
            for (unsigned k = 0; k < values; ++k) qcom_macos_hdr10_ue(r, UINT32_MAX);
            qcom_macos_hdr10_bits(r, 1); // cbr_flag
        }
    }
}

static inline bool qcom_macos_hdr10_vui(struct qcom_macos_hdr10_reader *r, unsigned layers)
{
    if (qcom_macos_hdr10_bits(r, 1) && qcom_macos_hdr10_bits(r, 8) == 255) qcom_macos_hdr10_bits(r, 32);
    if (qcom_macos_hdr10_bits(r, 1)) qcom_macos_hdr10_bits(r, 1); // overscan
    if (!qcom_macos_hdr10_bits(r, 1)) return false; // video_signal_type_present_flag
    qcom_macos_hdr10_bits(r, 3); // video_format
    bool full_range = qcom_macos_hdr10_bits(r, 1);
    bool colour_present = qcom_macos_hdr10_bits(r, 1);
    if (full_range || !colour_present) return false;
    if (qcom_macos_hdr10_bits(r, 8) != 9 || qcom_macos_hdr10_bits(r, 8) != 16 ||
        qcom_macos_hdr10_bits(r, 8) != 9) return false; // BT.2020, PQ, BT.2020 NCL

    if (qcom_macos_hdr10_bits(r, 1)) {
        qcom_macos_hdr10_ue(r, 5);
        qcom_macos_hdr10_ue(r, 5);
    }
    qcom_macos_hdr10_bits(r, 3); // neutral chroma, field sequence, frame field info
    if (qcom_macos_hdr10_bits(r, 1)) {
        for (unsigned i = 0; i < 4; ++i) qcom_macos_hdr10_ue(r, 0); // no further display crop
    }
    if (qcom_macos_hdr10_bits(r, 1)) {
        uint32_t units_in_tick = qcom_macos_hdr10_bits(r, 32);
        uint32_t time_scale = qcom_macos_hdr10_bits(r, 32);
        if (!units_in_tick || !time_scale) return false;
        if (qcom_macos_hdr10_bits(r, 1)) qcom_macos_hdr10_ue(r, UINT32_MAX);
        if (qcom_macos_hdr10_bits(r, 1)) qcom_macos_hdr10_hrd(r, layers);
    }
    if (qcom_macos_hdr10_bits(r, 1)) { // bitstream_restriction_flag
        qcom_macos_hdr10_bits(r, 3);
        qcom_macos_hdr10_ue(r, 4095);
        for (unsigned i = 0; i < 4; ++i) qcom_macos_hdr10_ue(r, 16);
    }
    return !r->failed;
}

// One base-layer SPS from CMVideoFormatDescription. nal starts at the
// two-byte HEVC NAL header, after any length field or Annex B start code.
static inline bool qcom_macos_hdr10_sps(const uint8_t *nal, size_t len)
{
    if (!nal || len < 3 || nal[0] != (33 << 1) || nal[1] != 1) return false;
    struct qcom_macos_hdr10_reader r = {nal + 2, len - 2, 0, 0, 0, false};
    qcom_macos_hdr10_bits(&r, 4); // sps_video_parameter_set_id
    unsigned layers = qcom_macos_hdr10_bits(&r, 3); // sps_max_sub_layers_minus1
    bool nested = qcom_macos_hdr10_bits(&r, 1);
    if (layers > 6 || (!layers && !nested) || !qcom_macos_hdr10_profile(&r, layers)) return false;
    qcom_macos_hdr10_ue(&r, 15); // sps_seq_parameter_set_id
    if (qcom_macos_hdr10_ue(&r, 3) != 1) return false; // 4:2:0

    uint32_t width = qcom_macos_hdr10_ue(&r, UINT16_MAX);
    uint32_t height = qcom_macos_hdr10_ue(&r, UINT16_MAX);
    uint32_t crop_x = 0, crop_y = 0;
    if (qcom_macos_hdr10_bits(&r, 1)) {
        crop_x = qcom_macos_hdr10_ue(&r, width / 2);
        crop_x += qcom_macos_hdr10_ue(&r, width / 2);
        crop_y = qcom_macos_hdr10_ue(&r, height / 2);
        crop_y += qcom_macos_hdr10_ue(&r, height / 2);
    }
    if (width != 3840 + 2 * crop_x || height != 2160 + 2 * crop_y) return false;
    unsigned luma_depth = 8 + qcom_macos_hdr10_ue(&r, 8);
    unsigned chroma_depth = 8 + qcom_macos_hdr10_ue(&r, 8);
    if (luma_depth != 10 || chroma_depth != 10) return false;
    unsigned poc_bits = qcom_macos_hdr10_ue(&r, 12) + 4;
    unsigned first = qcom_macos_hdr10_bits(&r, 1) ? 0 : layers;
    unsigned max_refs = 0;
    for (unsigned i = first; i <= layers; ++i) {
        max_refs = qcom_macos_hdr10_ue(&r, 15);
        qcom_macos_hdr10_ue(&r, max_refs);
        qcom_macos_hdr10_ue(&r, UINT32_MAX);
    }
    for (unsigned i = 0; i < 6; ++i) qcom_macos_hdr10_ue(&r, 4); // block sizes and transform depths
    bool scaling_enabled = qcom_macos_hdr10_bits(&r, 1);
    if (scaling_enabled && qcom_macos_hdr10_bits(&r, 1)) qcom_macos_hdr10_scaling_lists(&r);
    qcom_macos_hdr10_bits(&r, 2); // AMP, SAO
    if (qcom_macos_hdr10_bits(&r, 1)) { // PCM
        qcom_macos_hdr10_bits(&r, 8);
        qcom_macos_hdr10_ue(&r, 2);
        qcom_macos_hdr10_ue(&r, 2);
        qcom_macos_hdr10_bits(&r, 1);
    }
    if (!qcom_macos_hdr10_references(&r, max_refs, poc_bits)) return false;
    qcom_macos_hdr10_bits(&r, 2); // temporal MVP, strong intra smoothing
    if (!qcom_macos_hdr10_bits(&r, 1) || !qcom_macos_hdr10_vui(&r, layers)) return false;
    if (qcom_macos_hdr10_bits(&r, 1) && qcom_macos_hdr10_bits(&r, 8)) return false; // Main 10 only
    if (!qcom_macos_hdr10_bits(&r, 1) || r.left) return false; // rbsp_stop_one_bit in final byte
    return !qcom_macos_hdr10_bits(&r, r.bits) && !r.failed;
}

static inline size_t qcom_macos_hdr10_sei_number(struct qcom_macos_hdr10_reader *r)
{
    size_t value = 0;
    unsigned byte;
    do {
        byte = qcom_macos_hdr10_byte(r);
        if (value > SIZE_MAX - byte) {
            r->failed = true;
            return 0;
        }
        value += byte;
    } while (byte == 255);
    return value;
}

// OR the results across prefix SEI NALs. Compare the unescaped payloads to
// the big-endian metadata bytes supplied to VideoToolbox. A broken NAL
// contributes no matches, even if a complete message preceded the error.
static inline unsigned qcom_macos_hdr10_sei(const uint8_t *nal, size_t len,
                                     const uint8_t mdcv[24], const uint8_t clli[4])
{
    if (!nal || len < 3 || nal[0] != (39 << 1) || !nal[1] || nal[1] > 7 ||
        nal[len - 1] != 0x80) return 0;
    struct qcom_macos_hdr10_reader r = {nal + 2, len - 3, 0, 0, 0, false}; // exclude rbsp_trailing_bits
    unsigned matches = 0;
    while (r.left) {
        size_t type = qcom_macos_hdr10_sei_number(&r);
        size_t size = qcom_macos_hdr10_sei_number(&r);
        if (r.failed || size > r.left) return 0;
        const uint8_t *expected = NULL;
        if (type == 137 && size == 24) expected = mdcv;
        if (type == 144 && size == 4) expected = clli;
        for (size_t i = 0; i < size; ++i) {
            unsigned byte = qcom_macos_hdr10_byte(&r);
            if (r.failed) return 0;
            if (expected && expected[i] != byte) expected = NULL;
        }
        if (expected) matches |= type == 137 ? 1u : 2u;
    }
    return matches;
}

#endif
