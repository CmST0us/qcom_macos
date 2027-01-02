#ifndef QCOM_MACOS_RECOVERY_MENU_H
#define QCOM_MACOS_RECOVERY_MENU_H

#include "../probe/uefi.h"
#include "../loader/slot_extents.h"

enum qcom_macos_recovery_mode {
    QCOM_MACOS_RECOVERY_EXIT,
    QCOM_MACOS_RECOVERY_PROBE,
    QCOM_MACOS_RECOVERY_CHECK,
    QCOM_MACOS_RECOVERY_INSTALL,
    QCOM_MACOS_RECOVERY_REPAIR,
    QCOM_MACOS_RECOVERY_TCP_INSTALL,
    QCOM_MACOS_RECOVERY_TCP_UPDATE,
    QCOM_MACOS_RECOVERY_LAB = 7,
    QCOM_MACOS_RECOVERY_FINISH = 8,
    QCOM_MACOS_RECOVERY_RESET_DATA = 9,
    QCOM_MACOS_RECOVERY_UPDATE_SLOT,
    QCOM_MACOS_RECOVERY_REVERT_SLOT
};

/* Only the self-contained Data reset application uses these sources. */
enum { QCOM_MACOS_RESET_ALLOWED = 5, QCOM_MACOS_RESET_READY, QCOM_MACOS_RESET_RETRY, QCOM_MACOS_RESET_BLOCKED };
enum { QCOM_MACOS_MEDIA_INVALID = 9, QCOM_MACOS_MEDIA_INCOMPATIBLE };

struct qcom_macos_recovery_disk {
    UINT32 nsid, sector;
    UINT64 sectors, data_blocks;  /* Native sectors and 4 KiB Data blocks. */
    UINT8 fingerprint[32];
    int installed, recovery_pending;
    int slot_media, trial_pending, slot_degraded;
    CHAR16 model[41];
    UINT64 active_release, update_release, previous_release;
    UINT8 update_sha[32], state_sha[32];
    struct qcom_macos_slot_extents slots;
    int ufs;  /* 1 only for UFS LUN 0 (nsid 0, 4096-byte sectors). */
    int slot_disk;  /* A/B on the target ESP, independent of the offline package. */
};

static inline int qcom_macos_recovery_slot_target(const struct qcom_macos_recovery_disk *disk) {
    return disk->slot_disk || disk->active_release;
}

struct qcom_macos_recovery_choice {
    UINT32 mode;
    CHAR16 local_ip[16], peer_ip[16], digest[65];
};

/* Call only with both snapshots. Returns 1 for J3, 2 for UFS LUN 0,
 * or 0 on cancellation or console failure. Selection authorizes no writes. */
int qcom_macos_recovery_select_disk(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *nvme,
                             const struct qcom_macos_recovery_disk *ufs);

/* target is the selected snapshot, or NULL. local is 0 for no offline media,
 * 1 for a full offline package with matching Data, or 2 for EFI rescue
 * (Data absent or mismatched). 3 enables on-board Data creation and,
 * on an installed J3, the RAM-only lab. 4 is a matching Data-ready
 * transaction: allow Finish as the sole write action. Revalidate the
 * selected disk and transaction before I/O. Both single-slot targets accept
 * TCP install and EFI-only update/repair. Boot slot management and the
 * standalone Data reset menu are J3-only.
 * Returns 1 for a selection (including Exit), 0 for a console error. */
int qcom_macos_recovery_menu(EFI_SYSTEM_TABLE *system, const struct qcom_macos_recovery_disk *target,
                      int local, struct qcom_macos_recovery_choice *choice);

/* Report the preceding menu action with its original source. The menu retains
 * the target type for this result even after the snapshot goes out of scope. */
void qcom_macos_recovery_result(EFI_SYSTEM_TABLE *system, UINT32 mode, int local, EFI_STATUS status);

#endif
