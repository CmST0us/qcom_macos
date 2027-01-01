#ifndef Q8B_RECOVERY_MENU_H
#define Q8B_RECOVERY_MENU_H

#include "../probe/uefi.h"
#include "../loader/slot_extents.h"

enum q8b_recovery_mode {
    Q8B_RECOVERY_EXIT,
    Q8B_RECOVERY_PROBE,
    Q8B_RECOVERY_CHECK,
    Q8B_RECOVERY_INSTALL,
    Q8B_RECOVERY_REPAIR,
    Q8B_RECOVERY_TCP_INSTALL,
    Q8B_RECOVERY_TCP_UPDATE,
    Q8B_RECOVERY_LAB = 7,
    Q8B_RECOVERY_FINISH = 8,
    Q8B_RECOVERY_RESET_DATA = 9,
    Q8B_RECOVERY_UPDATE_SLOT,
    Q8B_RECOVERY_REVERT_SLOT
};

/* Only the self-contained Data reset application uses these sources. */
enum { Q8B_RESET_ALLOWED = 5, Q8B_RESET_READY, Q8B_RESET_RETRY, Q8B_RESET_BLOCKED };
enum { Q8B_MEDIA_INVALID = 9, Q8B_MEDIA_INCOMPATIBLE };

struct q8b_recovery_disk {
    UINT32 nsid, sector;
    UINT64 sectors, data_blocks;  /* Native sectors and 4 KiB Data blocks. */
    UINT8 fingerprint[32];
    int installed, recovery_pending;
    int slot_media, trial_pending, slot_degraded;
    CHAR16 model[41];
    UINT64 active_release, update_release, previous_release;
    UINT8 update_sha[32], state_sha[32];
    struct q8b_slot_extents slots;
};

struct q8b_recovery_choice {
    UINT32 mode;
    CHAR16 local_ip[16], peer_ip[16], digest[65];
};

/* target is the current J3 snapshot, or NULL. local is 0 for wired only,
 * 1 for a full offline package with matching Data, or 2 for EFI rescue
 * (Data absent or mismatched). 3 enables on-board Data creation and,
 * on an installed disk, the RAM-only lab. 4 is a matching Data-ready
 * transaction: allow Finish as the sole write action. Revalidate the
 * selected disk and transaction before I/O.
 * Returns 1 for a selection (including Exit), 0 for a console error. */
int q8b_recovery_menu(EFI_SYSTEM_TABLE *system, const struct q8b_recovery_disk *target,
                      int local, struct q8b_recovery_choice *choice);

#endif
