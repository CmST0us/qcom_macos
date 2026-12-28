// SPDX-License-Identifier: MIT
// One completed Aqua animation per RAM boot. All timestamps are uptime microseconds.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#ifdef KERNEL
#include <sys/systm.h>
#else
#include <stdio.h>
#endif
#include <string.h>
#include <uuid/uuid.h>

#define Q8B_MOTION_PATH "/private/tmp/q8b-motion-v2"
enum {
    // One second of motion on each side of a fixed 24 s measurement.
    Q8B_MOTION_UID = 501, Q8B_MOTION_SECONDS = 26, Q8B_MOTION_SAMPLES = 3,
    Q8B_MOTION_TRAVEL = 6240,
    Q8B_MOTION_INTERVAL_US = Q8B_MOTION_SECONDS * 1000000 / (Q8B_MOTION_SAMPLES + 1)
};

struct q8b_motion_report {
    uint64_t begin_us, end_us, cpu_us;
    uint64_t at_us[Q8B_MOTION_SAMPLES];
    uint32_t pid, pixels[Q8B_MOTION_SAMPLES];
    uuid_t boot_uuid;
};
_Static_assert(sizeof(struct q8b_motion_report) == 80, "Q8B motion report ABI");

// Both the agent and the reader require literal, unique selectors. A snapshot
// also uses RAM Data and must never opt in, even with a malformed q8s value.
static inline bool q8b_motion_trial(const char *args, unsigned seconds)
{
    if (!args || seconds < 100 || seconds > 1440) return false;
    char duration[5];
    snprintf(duration, sizeof duration, "%u", seconds);
    const struct { const char *key, *value; } rules[] = {
        {"q8b-ram", "1"}, {"data-persist", "0"}, {"lab", "1"}, {"q8b-login-trace", "1"},
        {"autoreset", duration}, {"q8b-gpu", "4"}, {"q8b-metal", "2"}, {"q8b-dpu", "2"},
        {"q8s", NULL}, {"data-reset", NULL}, {"data-init-empty", NULL}, {"data-fua", NULL}
    };
    for (unsigned i = 0; i < sizeof rules / sizeof rules[0]; ++i) {
        const size_t key = strlen(rules[i].key);
        const char *expected = rules[i].value;
        bool seen = false;
        for (const char *p = args; *p;) {
            while (*p && strchr(" \t\r\n", *p)) ++p;
            const char *word = p;
            while (*p && !strchr(" \t\r\n", *p)) ++p;
            size_t length = (size_t)(p - word);
            if (length < key || memcmp(word, rules[i].key, key) || (length > key && word[key] != '='))
                continue;
            if (seen || !expected || length != key + 1 + strlen(expected)) return false;
            const char *value = word + key + 1;
            if (memcmp(value, expected, length - key - 1) &&
                (strcmp(rules[i].key, "q8b-dpu") || *value != '3')) return false;
            seen = true;
        }
        if (expected && !seen) return false;
    }
    return true;
}

static inline bool q8b_motion_report_valid(const struct q8b_motion_report *s, unsigned seconds, uint64_t now_us)
{
    if (uuid_is_null(s->boot_uuid) || s->pid < 2 || s->pid > 99999 ||
        seconds < 100 || seconds > 1440 || !s->begin_us || s->end_us <= s->begin_us ||
        s->end_us > now_us || s->end_us >= seconds * 1000000ULL)
        return false;
    uint64_t elapsed = s->end_us - s->begin_us;
    // Process CPU time sums threads across the eight cores.
    if (elapsed < (Q8B_MOTION_SECONDS - 1) * 1000000ULL ||
        elapsed >= (Q8B_MOTION_SECONDS + 4) * 1000000ULL || !s->cpu_us || s->cpu_us > 8 * elapsed)
        return false;
    uint64_t previous_us = s->begin_us;
    uint32_t previous_px = 0;
    for (unsigned i = 0; i < Q8B_MOTION_SAMPLES; ++i) {
        if (s->at_us[i] <= previous_us || s->at_us[i] >= s->end_us ||
            s->at_us[i] < s->begin_us + (i + 1) * Q8B_MOTION_INTERVAL_US ||
            s->pixels[i] <= previous_px || s->pixels[i] > Q8B_MOTION_TRAVEL)
            return false;
        previous_us = s->at_us[i];
        previous_px = s->pixels[i];
    }
    return true;
}
