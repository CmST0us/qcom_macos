// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

// Run on a sleeping worker after board GCC setup has finished. The port
// retains its MMIO mappings until reboot. A busy or failed probe returns 0.
// A repeat probe checks the live mapping without resetting a running device.
uintptr_t radxa_q8b_pcie_wifi_start(void);

// Return the verified endpoint ID, subsystem ID and BAR0 size in bytes after
// radxa_q8b_pcie_wifi_start succeeds. Returns false before a successful start.
bool radxa_q8b_pcie_wifi_info(uint32_t *vendorDevice, uint32_t *subsys, uint32_t *bar0Bytes);

// Enable only after installing the device's DMA buffers and address policy.
// Stop DMA before disabling. A false result requires keeping the buffers.
bool radxa_q8b_pcie_wifi_master(bool enable);

#ifdef __cplusplus
}
#endif
