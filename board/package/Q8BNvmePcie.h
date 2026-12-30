// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Call on the root storage worker after UEFI boot from J3 and before the
// network drivers. Keep the contiguous, wired DMA range until reboot, even
// on failure. Both arguments are multiples of 16 KiB, 0 < bytes <= 2 MiB.
// EL1 uses the firmware PCIe DMA domain. Only submit queue and PRP
// addresses within [dmaPa, dmaPa + dmaBytes), with bus address == PA.
// The returned BAR0 covers the registers and queue 0/1 doorbells. A busy
// port, an unsafe handoff or a different DMA range returns zero.
uintptr_t q8b_nvme_pcie_start(uint64_t dmaPa, uint32_t dmaBytes);

#ifdef __cplusplus
}
#endif
