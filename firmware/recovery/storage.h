#ifndef QCOM_MACOS_RECOVERY_STORAGE_H
#define QCOM_MACOS_RECOVERY_STORAGE_H

#include "menu.h"

struct recovery_identity {
    UINT8 controller[32], primary[32], backup[32];
};

/* Snapshot after positive namespace or LU identification. Native LBAs are used at
 * this boundary. Each transfer checks the original UEFI media generation. */
struct recovery_io {
    EFI_HANDLE target;
    UINT8 *buffer;
    UINT8 *readback;
    EFI_STATUS (*transfer)(UINT64 lba, UINT32 bytes, UINT8 *data, int writing);
    EFI_STATUS (*flush)(void);
    EFI_STATUS (*revalidate)(const struct qcom_macos_recovery_disk *selection);
    const struct recovery_identity *identity;
};

void nvme_digest(const void *src, UINTN bytes, UINT8 out[32]);
int recovery_installed(EFI_BOOT_SERVICES *bs, const struct qcom_macos_recovery_disk *disk,
                       const struct recovery_io *io);
int recovery_has_files(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, struct qcom_macos_recovery_disk *disk,
                       const struct recovery_io *io);
EFI_STATUS recovery_local(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, UINT32 mode,
                          const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io);
#ifdef QCOM_MACOS_RECOVERY_RESET
EFI_STATUS recovery_cable(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, EFI_FILE_PROTOCOL **marker,
                          const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io);
int recovery_reset_probe(EFI_BOOT_SERVICES *bs, EFI_HANDLE image, const struct qcom_macos_recovery_disk *disk,
                         const struct recovery_io *io);
EFI_STATUS recovery_reset_data(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, UINT32 mode, int source,
                               const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io);
#endif

#endif
