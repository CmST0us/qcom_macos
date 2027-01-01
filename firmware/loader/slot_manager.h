// SPDX-License-Identifier: MIT
#pragma once

#include "boot_slots.h"
#include "slot_extents.h"
#include "../probe/uefi.h"

struct q8b_slot_manager;

/* Read-only preflight for installing a slot manager on an unbound target.
 * Never disclose the firmware identifier on the console. */
int q8b_slot_manager_machine_ready(EFI_SYSTEM_TABLE *system);

/* Pass the installed partition handle, including when running from a separate
 * recovery medium. Hold the target ESP exclusively, with all its files closed,
 * until close or handoff. Open may finish initial binding on a pristine ESP.
 * Close and reopen after any failure. The slots pointer is borrowed. */
EFI_STATUS q8b_slot_manager_open(EFI_SYSTEM_TABLE *system, EFI_HANDLE esp,
                                 struct q8b_slot_manager **out);
/* Read-only discovery for external Recovery. A blank pair returns
 * EFI_NOT_FOUND. Never seed or repair either page during this open.
 * The caller can explicitly update or revert the returned slots later. */
EFI_STATUS q8b_slot_manager_open_existing(EFI_SYSTEM_TABLE *system, EFI_HANDLE esp,
                                          struct q8b_slot_manager **out);
/* Revalidate the open state and every referenced payload without
 * selecting, charging an attempt, consuming receipts or writing to the ESP. */
EFI_STATUS q8b_slot_manager_check(struct q8b_slot_manager *manager);
const struct q8b_slot_extents *q8b_slot_manager_extents(const struct q8b_slot_manager *manager);
struct q8b_slots *q8b_slot_manager_slots(struct q8b_slot_manager *manager);
void q8b_slot_manager_close(struct q8b_slot_manager *manager);

/* recovery_slot_writer for recovery_slot_update(..., q8b_slot_manager_write,
 * manager). The update coordinator publishes QBS1 after this callback. */
EFI_STATUS q8b_slot_manager_write(void *ctx, unsigned slot, const void *data, UINTN bytes,
                                  const struct q8b_slot_payload *payload);

/* Only the manager image on the installed ESP may spend a trial and hand
 * off to DarwinBoot. A return from boot indicates failure. */
EFI_STATUS q8b_slot_manager_boot(struct q8b_slot_manager *manager, EFI_HANDLE image,
                                 int force_stable);

/* Resolve the loaded image's J3 partition before offering manual rescue.
 * This check alone never authorizes writes. */
EFI_STATUS q8b_slot_manager_source(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, EFI_HANDLE *esp);
