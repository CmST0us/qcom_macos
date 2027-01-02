// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Geometry is in native LBAs. commandBlocks is the single-command 4 KiB
// limit, including both controller MDTS and the available DMA buffer.
// The caller verifies the disk identity, GPT and permitted partition ranges.
bool qcom_macos_nvme_start(uint32_t *sectorBytes, uint64_t *sectorCount, uint32_t *nsid, uint32_t *commandBlocks);

#if __has_include(<QcomMacosRecoveryBuild.h>) || (defined(QCOM_MACOS_RECOVERY_BUILD) && QCOM_MACOS_RECOVERY_BUILD == 1)
#define QCOM_MACOS_NVME_RECOVERY 1
// Kernel-only fingerprint input. Hash all 20 Identify Controller SN bytes,
// including padding, then clear the caller's copy. Failure clears the output.
bool qcom_macos_nvme_recovery_serial(uint8_t serial[20]);
// TX-only status, including the panic path. Never touches storage.
void qcom_macos_recovery_uart(const char *stage, uint32_t value);
#endif

// GPT reads use native LBAs, including a partial final 4 KiB unit.
bool qcom_macos_nvme_read_sectors(uint64_t first, uint32_t sectors, void *dst);

// Synchronous transfers in 4096-byte units. Each write command uses FUA.
// A failed multi-command transfer may have completed an earlier prefix.
bool qcom_macos_nvme_read(uint64_t first4k, uint32_t count4k, void *dst);
// Optional only after the storage driver has checked the boot log window.
bool qcom_macos_nvme_read_previous_log(uint64_t first4k, uint32_t count4k, void *dst);
bool qcom_macos_nvme_write(uint64_t first4k, uint32_t count4k, const void *src);
bool qcom_macos_nvme_flush(void);
// Arm the final platform callback only after the clean reboot or power-off
// hook has drained storage, including any Recovery target I/O.
void qcom_macos_nvme_arm_shutdown(void);
bool qcom_macos_nvme_shutdown(void);

#ifdef QCOM_MACOS_BOOT_BENCH
// Cached diagnostics only. No hardware or blocking I/O on the UART thread.
bool qcom_macos_nvme_health_status(char *row, unsigned capacity);
bool qcom_macos_nvme_link_status(char *row, unsigned capacity);
#endif

// Before the log partition is available, also mirror startup diagnostics
// to the resident TX-only serial port. The regular log remains authoritative.
void qcom_macos_nvme_log(const char *format, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif
