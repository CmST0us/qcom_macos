// SPDX-License-Identifier: MIT
#include "../runtime/qcom_macos_hdr10.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

// FFmpeg/libx265, 3840x2160 at 60 Hz, yuv420p10le, limited BT.2020/PQ.
// NALs exclude the Annex B start codes. The second encode used a 2176-line
// picture, hevc_metadata=crop_bottom=16 and HRD with a 30 Mbit VBV.
static const uint8_t sps[] = {
    0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x99, 0xa0, 0x01, 0xe0, 0x20, 0x02, 0x1c,
    0x4d, 0x96, 0x56, 0x54, 0xa4, 0xc2, 0xf0, 0x16, 0xa1, 0x22, 0x01, 0x20,
    0x80, 0x00, 0x00, 0x03, 0x00, 0x80, 0x00, 0x00, 0x1e, 0x04,
};

static const uint8_t padded[] = {
    0x42, 0x01, 0x01, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x99, 0xa0, 0x01, 0xe0, 0x20, 0x02, 0x20,
    0x7c, 0x4b, 0x65, 0x95, 0x95, 0x29, 0x30, 0xbc, 0x05, 0xa8, 0x48, 0x80,
    0x48, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x07, 0x8c, 0x13,
    0x93, 0x0f, 0xc0, 0x00, 0x1c, 0x9c, 0x38, 0x00, 0x03, 0x93, 0x87, 0x10,
};

// Adapt the first SPS to signal a sub-layer profile and level, one explicit
// and two predicted short-term sets, and two long-term POCs (29 and 119).
// Cross-checked with FFmpeg trace_headers.
static const uint8_t references[] = {
    0x42, 0x01, 0x03, 0x02, 0x20, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00,
    0x03, 0x00, 0x00, 0x03, 0x00, 0x99, 0xc0, 0x00, 0x02, 0x20, 0x00, 0x00,
    0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x99, 0xa0,
    0x01, 0xe0, 0x20, 0x02, 0x1c, 0x4d, 0x94, 0x56, 0x54, 0xa4, 0xc0, 0x8d,
    0x6a, 0x94, 0xbf, 0x2d, 0x8e, 0xdd, 0xde, 0x02, 0xd4, 0x24, 0x40, 0x24,
    0x10, 0x00, 0x00, 0x03, 0x00, 0x10, 0x00, 0x00, 0x03, 0x03, 0xc0, 0x80,
};

// BT.2020 primaries, D65, 1000/0.005 cd/m², MaxCLL 1000, MaxFALL 400.
static const uint8_t mdcv[] = {
    0x21, 0x34, 0x9b, 0xaa, 0x19, 0x96, 0x08, 0xfc, 0x8a, 0x48, 0x39, 0x08,
    0x3d, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80, 0x00, 0x00, 0x00, 0x32,
};
static const uint8_t clli[] = {
    0x03, 0xe8, 0x01, 0x90,
};

// The two prefix SEIs are separate in the x265 output. The last luminance
// value in the MDCV requires an emulation prevention byte.
static const uint8_t mastering[] = {
    0x4e, 0x01, 0x89, 0x18, 0x21, 0x34, 0x9b, 0xaa, 0x19, 0x96, 0x08, 0xfc,
    0x8a, 0x48, 0x39, 0x08, 0x3d, 0x13, 0x40, 0x42, 0x00, 0x98, 0x96, 0x80,
    0x00, 0x00, 0x03, 0x00, 0x32, 0x80,
};
static const uint8_t light[] = {
    0x4e, 0x01, 0x90, 0x04, 0x03, 0xe8, 0x01, 0x90, 0x80,
};

static void check_sps(const uint8_t *nal, size_t size)
{
    assert(qcom_macos_hdr10_sps(nal, size));
    for (size_t n = 0; n < size; ++n) assert(!qcom_macos_hdr10_sps(nal, n));
}

static void test_sps(void)
{
    check_sps(sps, sizeof sps);
    check_sps(padded, sizeof padded);
    check_sps(references, sizeof references);
    assert(!qcom_macos_hdr10_sps(NULL, sizeof sps));

    static const struct {
        size_t byte;
        uint8_t mask;
    } changes[] = {
        {0, 0x80}, {0, 2}, {1, 1},  // forbidden bit, wrong type, zero temporal_id_plus1
        {3, 3}, {3, 0x40},          // Main with Main 10 compatibility, profile space
        {7, 3}, {8, 4},              // missing or invalid escape
        {18, 0x10},                  // 4:2:2
        {20, 1}, {23, 2},            // width, height
        {24, 4}, {25, 0x80},         // luma and chroma depths, independently
        {30, 0x20}, {31, 4},         // VUI, video signal
        {32, 0x40}, {32, 0x20},      // full range, absent colour description
        {33, 0x20}, {34, 0x40}, {35, 0x20}, // primaries, HLG, matrix
        {45, 4}, {45, 1},            // stop bit, alignment
    };
    uint8_t copy[sizeof sps + 1] = {0};
    for (size_t i = 0; i < sizeof changes / sizeof changes[0]; ++i) {
        memcpy(copy, sps, sizeof sps);
        copy[changes[i].byte] ^= changes[i].mask;
        assert(!qcom_macos_hdr10_sps(copy, sizeof sps));
    }
    memcpy(copy, sps, sizeof sps);
    assert(!qcom_macos_hdr10_sps(copy, sizeof copy));
    copy[3] |= 0x20; // high tier
    assert(qcom_macos_hdr10_sps(copy, sizeof sps));
    copy[3] = sps[3];
    // A Main 10 encode with both SEIs but unspecified primaries and transfer (2/2/9).
    copy[32] = 0xa0;
    copy[33] = 0x40;
    copy[34] = 0x41;
    assert(!qcom_macos_hdr10_sps(copy, sizeof sps));

    uint8_t crop[sizeof padded];
    memcpy(crop, padded, sizeof crop);
    crop[25] ^= 8; // conf_win_bottom_offset 8 -> 7
    assert(!qcom_macos_hdr10_sps(crop, sizeof crop));
}

static unsigned check_sei(const uint8_t *nal, size_t size)
{
    for (size_t n = 0; n < size; ++n) assert(!qcom_macos_hdr10_sei(nal, n, mdcv, clli));
    return qcom_macos_hdr10_sei(nal, size, mdcv, clli);
}

static void test_sei(void)
{
    assert(!qcom_macos_hdr10_sei(NULL, 6, mdcv, clli));
    unsigned first = check_sei(mastering, sizeof mastering);
    unsigned second = check_sei(light, sizeof light);
    assert(first == 1 && second == 2 && (first | second) == 3);

    uint8_t both[sizeof mastering + sizeof light - 3];
    memcpy(both, mastering, sizeof mastering - 1);
    memcpy(both + sizeof mastering - 1, light + 2, sizeof light - 2);
    assert(check_sei(both, sizeof both) == 3);
    uint8_t other[sizeof mdcv];
    for (size_t i = 0; i < sizeof mdcv; ++i) {
        memcpy(other, mdcv, sizeof mdcv);
        other[i] ^= 1;
        assert(qcom_macos_hdr10_sei(both, sizeof both, other, clli) == 2);
    }
    for (size_t i = 0; i < sizeof clli; ++i) {
        memcpy(other, clli, sizeof clli);
        other[i] ^= 1;
        assert(qcom_macos_hdr10_sei(both, sizeof both, mdcv, other) == 1);
    }

    // An unrelated extended type and size contain an apparent MDCV message.
    // Only the real CLLI following the 259-byte RBSP payload may match.
    uint8_t extended[6 + 260 + sizeof light - 2] = {0x4e, 1, 0xff, 137, 0xff, 4};
    memset(extended + 6, 0x55, 260);
    memcpy(extended + 6, mastering + 2, sizeof mastering - 2);
    memcpy(extended + 6 + 260, light + 2, sizeof light - 2);
    assert(check_sei(extended, sizeof extended) == 2);

    uint8_t longer[sizeof light + 1];
    memcpy(longer, light, sizeof light);
    longer[3] = 5; // a correct four-byte prefix with one extra payload byte
    longer[sizeof light] = 0x80;
    assert(!qcom_macos_hdr10_sei(longer, sizeof longer, mdcv, clli));

    both[0] = 40 << 1; // suffix
    assert(!qcom_macos_hdr10_sei(both, sizeof both, mdcv, clli));
    both[0] = 39 << 1;
    both[1] = 0;
    assert(!qcom_macos_hdr10_sei(both, sizeof both, mdcv, clli));
    both[1] = 1;
    both[sizeof mastering] = 5; // truncated second payload invalidates the first
    assert(!qcom_macos_hdr10_sei(both, sizeof both, mdcv, clli));
    both[sizeof mastering] = 4;
    both[27] = 4; // illegal 00 00 03 04
    assert(!qcom_macos_hdr10_sei(both, sizeof both, mdcv, clli));
}

int main(void)
{
    test_sps();
    test_sei();
    puts("[hdr10] SPS and prefix SEI PASS");
    return 0;
}
