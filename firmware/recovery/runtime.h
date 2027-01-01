#ifndef Q8B_RECOVERY_RUNTIME_H
#define Q8B_RECOVERY_RUNTIME_H

#include "../probe/uefi.h"

/* Preflight replaces any previous load. On success the entire handoff is in
 * RAM and all source files are closed. Call close if installation stops. */
EFI_STATUS recovery_runtime_load(EFI_SYSTEM_TABLE *system, EFI_HANDLE image,
                                 const UINT8 index_digest[32]);

/* All-in-one, read-only laboratory image for boards without a second disk. */
EFI_STATUS recovery_lab_load(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, const UINT8 *payload, UINTN size);

/* One shot, using the unique J3 namespace identified by the caller.
 * A zero attempt selects the read-only trial.
 * Any return is a failure and releases the preflight resources. */
EFI_STATUS recovery_runtime_boot(UINT32 nsid, UINT64 attempt);
void recovery_runtime_close(void);

#endif
