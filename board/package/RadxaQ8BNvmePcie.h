// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdbool.h>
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
uintptr_t radxa_q8b_nvme_pcie_start(uint64_t dmaPa, uint32_t dmaBytes);

// Successful checks. A missing bit means failed or skipped. Direct J3 has
// no CFG1, UP or DOWN. BLOCKED stops the sample at the first unsafe PARF
// state. Only the PARF fields are current if this happens mid-sample.
// CFG0/CFG1/MEM verify the original outbound banks and blocker ranges.
// DMA checks inbound routing and snoop. BAR compares the endpoint's BAR0.
enum {
    RADXA_Q8B_PCIE_SWITCHED  = 1u << 0,
    RADXA_Q8B_PCIE_PARF      = 1u << 1,
    RADXA_Q8B_PCIE_RC_CFG    = 1u << 2,
    RADXA_Q8B_PCIE_RC_LINK   = 1u << 3,
    RADXA_Q8B_PCIE_CFG0      = 1u << 4,
    RADXA_Q8B_PCIE_CFG1      = 1u << 5,
    RADXA_Q8B_PCIE_MEM       = 1u << 6,
    RADXA_Q8B_PCIE_DMA       = 1u << 7,
    RADXA_Q8B_PCIE_UP_CFG    = 1u << 8,
    RADXA_Q8B_PCIE_UP_LINK   = 1u << 9,
    RADXA_Q8B_PCIE_DOWN_CFG  = 1u << 10,
    RADXA_Q8B_PCIE_DOWN_LINK = 1u << 11,
    RADXA_Q8B_PCIE_EP_CFG    = 1u << 12,
    RADXA_Q8B_PCIE_BAR       = 1u << 13,
    RADXA_Q8B_PCIE_AER       = 1u << 14,
    RADXA_Q8B_PCIE_FAULT     = 1u << 15,
    RADXA_Q8B_PCIE_REPLAY    = 1u << 16,
    RADXA_Q8B_PCIE_BLOCKED   = 1u << 17,
};

// Raw PCI ID, Command/Status, PCIe Device and Link Control/Status.
// Status is in the high half. Skipped reads leave fields zero.
typedef struct {
    uint32_t id, cmd, dev, link;
} RadxaQ8BNvmePcieFunction;

typedef struct {
    uint32_t flags, csts;
    uint32_t ltssm, irq, debug0, debug1;
    uint32_t parfStatus, coreErrors, q2a, axi;
    uint32_t aerUnc, aerCor, aerRoot, aerSource;
    RadxaQ8BNvmePcieFunction rc, up, down, ep;
    uint32_t expectedId;
    uint64_t expectedBar0, bar0; // raw PCI BAR including type bits
} RadxaQ8BNvmePcieSnapshot;

// Pass the CSTS already sampled by the host. No BAR MMIO, writes, logging,
// remapping, allocation or waits. False on contention, null or before start.
// firstFault or all-ones CSTS freezes this sample until reboot. All-ones
// suppresses endpoint config reads. Later calls copy it with REPLAY set.
bool radxa_q8b_nvme_pcie_snapshot(RadxaQ8BNvmePcieSnapshot *out, uint32_t csts, bool firstFault);

#ifdef __cplusplus
}
#endif
