// SPDX-License-Identifier: MIT
#pragma once
#include "storage.h"

int recovery_slot_index_digest(EFI_FILE_PROTOCOL *source, const UINT8 boot_index[32], UINT8 digest[32]);
EFI_STATUS recovery_boot_preflight(EFI_SYSTEM_TABLE *system, const struct recovery_io *io,
                                   EFI_FILE_PROTOCOL *source, const UINT8 boot_index[32], int require_slots);

/* The external volume is already opened and proven distinct from the selected
 * target. Probe is read-only, including for unbound or damaged boot pages. */
void recovery_probe_slots(EFI_SYSTEM_TABLE *system, struct qcom_macos_recovery_disk *disk,
                          const struct recovery_io *io, EFI_FILE_PROTOCOL *source,
                          const UINT8 boot_index[32]);
EFI_STATUS recovery_use_slots(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *disk,
                              const struct recovery_io *io, EFI_FILE_PROTOCOL *source,
                              const UINT8 boot_index[32], UINT32 mode);
