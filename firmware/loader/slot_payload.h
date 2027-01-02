// SPDX-License-Identifier: MIT
#pragma once

#include "slot_format.h"
#include "../probe/uefi.h"

/* Inspect a complete incoming candidate before writing it. Read derives
 * the same identity from a preallocated ESP slot. Verify checks it against
 * QBS1. All three are read-only and never execute the EFI driver. */
EFI_STATUS qcom_macos_slot_inspect(const void *data, UINTN bytes, struct qcom_macos_slot_payload *out);
EFI_STATUS qcom_macos_slot_read(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                         unsigned slot, struct qcom_macos_slot_payload *out);
EFI_STATUS qcom_macos_slot_verify(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                           unsigned slot, const struct qcom_macos_slot_payload *expected);

/* After qcom_macos_slots_select, keep exclusive access to the bound ESP through
 * handoff. Pass its NSID (0 for UFS) and a nonzero q8b-boot ID. For a trial
 * this must be choice->attempt. For stable boots the manager supplies the ID
 * independently and the ADT retains attempt == 0. Any return is a failure. */
EFI_STATUS qcom_macos_slot_boot(EFI_SYSTEM_TABLE *system, EFI_HANDLE image,
                         EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                         const struct qcom_macos_slot_binding *binding,
                         const struct qcom_macos_slot_choice *choice, UINT32 nsid, UINT64 boot_attempt);
