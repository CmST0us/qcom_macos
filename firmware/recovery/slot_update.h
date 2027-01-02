// SPDX-License-Identifier: MIT
#pragma once

#include "../loader/boot_slots.h"
#include "../probe/uefi.h"

/* Synchronously write, flush and verify the indicated inactive slot.
 * Both data and payload are borrowed until the callback returns. */
typedef EFI_STATUS (*recovery_slot_writer)(void *ctx, unsigned slot, const void *data,
                                           UINTN bytes, const struct qcom_macos_slot_payload *payload);

/* Hold exclusive access to the installed ESP from open through return.
 * The caller owns file on the separate recovery medium and closes it.
 * Reopen slots after any failure. Success stages a trial boot. */
EFI_STATUS recovery_slot_update(EFI_BOOT_SERVICES *bs, struct qcom_macos_slots *slots,
                                EFI_FILE_PROTOCOL *file, recovery_slot_writer write,
                                void *ctx);

/* Switch to the retained confirmed version. EFI_NOT_FOUND means there is
 * no previous release. Both operations return EFI_NOT_READY during a trial. */
EFI_STATUS recovery_slot_revert(struct qcom_macos_slots *slots);
