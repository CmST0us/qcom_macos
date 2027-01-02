// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

typedef struct QcomMacosScanTicket {
    uint32_t writer, serial, target, done, fingerprint;
    uint64_t submittedUs, completedUs;
} QcomMacosScanTicket;

// Ordered 4 KiB PPNs. This is a diagnostic checksum. Admission additionally
// compares every physical page with the GPU import under the device lock.
static inline uint32_t qcom_macos_scan_hash_page(uint32_t hash, uint64_t page) {
    return (hash ^ (uint32_t)(page >> 12)) * 16777619u;
}

static inline uint32_t qcom_macos_scan_fingerprint(const uint64_t *pages, unsigned count) {
    if (!pages || !count) return 0;
    uint32_t hash = 2166136261u;
    for (unsigned i = 0; i < count; ++i) {
        if (!pages[i] || (pages[i] & 4095u) || (pages[i] >> 44)) return 0;
        hash = qcom_macos_scan_hash_page(hash, pages[i]);
    }
    return hash ? hash : 1u;
}

#ifdef __cplusplus
extern "C" {
#endif

// 2025 ordered 4 KiB physical pages, immutable through release. Start with
// a zero ticket and retry the same ticket. Every nonzero serial owns a lease.
// 0 ready, 1 retry, -1 invalid, -2 offline, -3 hardware fault, -4 exhausted.
int radxa_q8b_gpu_scan_reserve(const uint64_t *pages, unsigned count, QcomMacosScanTicket *ticket);
void radxa_q8b_gpu_scan_release(const QcomMacosScanTicket *ticket);

#ifdef __cplusplus
}
#endif
