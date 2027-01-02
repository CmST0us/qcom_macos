// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "ShengAudioAbi.h"

// Each 64-bit slot publishes a stereo pair and its lap in a single CAS.
// A producer finishing after retirement cannot replay PCM on the next lap.
#define RADXA_Q8B_AUDIO_RING_VERSION 3u
// Atomic control->state extension, each qualified sink has one bit.
enum {
    RadxaQ8BAudioOnline = 1u << 5,
    RadxaQ8BAudioRouteShift = 6,
    RadxaQ8BAudioDP0 = 1u << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioDP1 = 2u << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioDP2 = 4u << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioRoutes = RadxaQ8BAudioDP0 | RadxaQ8BAudioDP1 | RadxaQ8BAudioDP2
};
typedef uint64_t RadxaQ8BAudioSlot;

static inline uint64_t radxa_q8b_audio_tag(uint64_t frame) {
    return (1 + frame / SHENG_AUDIO_RING_FRAMES) << 32;
}

static inline uint32_t radxa_q8b_audio_pair(RadxaQ8BAudioSlot slot, uint64_t frame) {
    return (slot & ~UINT64_C(0xffffffff)) == radxa_q8b_audio_tag(frame) ? (uint32_t)slot : 0;
}
