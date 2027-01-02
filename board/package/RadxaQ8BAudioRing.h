// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "ShengAudioAbi.h"

// Each 64-bit slot publishes a stereo pair and its lap in a single CAS.
// A producer finishing after retirement cannot replay PCM on the next lap.
#define RADXA_Q8B_AUDIO_RING_VERSION 3u

// The scalar command and CoreAudio item IDs use unshifted port bits.
enum {
    RadxaQ8BAudioSelectOutput = 5,
    RadxaQ8BAudioSourceAuto = 0u,
    RadxaQ8BAudioSourceDP0 = 1u,
    RadxaQ8BAudioSourceDP1 = 2u,
    RadxaQ8BAudioSourceHDMI = 4u,
    RadxaQ8BAudioPortMask = RadxaQ8BAudioSourceDP0 | RadxaQ8BAudioSourceDP1 | RadxaQ8BAudioSourceHDMI
};

// Publish all qualified sinks and the selected item in one control->state snapshot.
enum {
    RadxaQ8BAudioOnline = 1u << 5,
    RadxaQ8BAudioRouteShift = 6,
    RadxaQ8BAudioDP0 = RadxaQ8BAudioSourceDP0 << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioDP1 = RadxaQ8BAudioSourceDP1 << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioDP2 = RadxaQ8BAudioSourceHDMI << RadxaQ8BAudioRouteShift,
    RadxaQ8BAudioRoutes = RadxaQ8BAudioDP0 | RadxaQ8BAudioDP1 | RadxaQ8BAudioDP2,
    RadxaQ8BAudioSelectionShift = 9,
    RadxaQ8BAudioSelection = RadxaQ8BAudioPortMask << RadxaQ8BAudioSelectionShift
};

static inline int radxa_q8b_audio_source_available(uint64_t source, unsigned routes) {
    return source == RadxaQ8BAudioSourceAuto || ((source & routes) && !(source & (source - 1)));
}

// macOS routes one stream to one sink. Prefer a connected display with
// negotiated PCM support, falling back to the firmware-owned HDMI link.
static inline unsigned radxa_q8b_audio_output(unsigned selected, unsigned routes) {
    if (selected && radxa_q8b_audio_source_available(selected, routes)) return selected;
    if (routes & RadxaQ8BAudioSourceDP0) return RadxaQ8BAudioSourceDP0;
    if (routes & RadxaQ8BAudioSourceDP1) return RadxaQ8BAudioSourceDP1;
    return routes & RadxaQ8BAudioSourceHDMI;
}

typedef uint64_t RadxaQ8BAudioSlot;

static inline uint64_t radxa_q8b_audio_tag(uint64_t frame) {
    return (1 + frame / SHENG_AUDIO_RING_FRAMES) << 32;
}

static inline uint32_t radxa_q8b_audio_pair(RadxaQ8BAudioSlot slot, uint64_t frame) {
    return (slot & ~UINT64_C(0xffffffff)) == radxa_q8b_audio_tag(frame) ? (uint32_t)slot : 0;
}
