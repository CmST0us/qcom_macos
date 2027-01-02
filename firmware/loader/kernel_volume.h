#ifndef QCOM_MACOS_KERNEL_VOLUME_H
#define QCOM_MACOS_KERNEL_VOLUME_H

#include "../probe/uefi.h"

#define QCOM_MACOS_KERNEL_PATH u"\\EFI\\Q8B\\kernel.macho"

struct kernel_file {
    EFI_FILE_PROTOCOL file;
    struct kernel_volume *volume;
    const CHAR16 *name;
    UINT8 *data;
    UINTN length;
    UINTN position;
    int opened;
};

/* Missing sidecars come from the ESP when present. Recovery supplies every
 * file in memory and leaves esp NULL. */
struct kernel_volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
    EFI_FILE_PROTOCOL root;
    struct kernel_file kernel, adt, trust, addon, vroot;
    EFI_BOOT_SERVICES *bs;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *esp;
    EFI_FILE_PROTOCOL *esp_root;
    EFI_HANDLE handle;
    void (*on_read)(EFI_FILE_PROTOCOL *, void *);
    void *log;
};

EFI_STATUS kernel_volume_install(struct kernel_volume *volume);
void kernel_volume_close(struct kernel_volume *volume);

#endif
