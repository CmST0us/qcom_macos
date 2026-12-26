#ifndef Q8B_KERNEL_VOLUME_H
#define Q8B_KERNEL_VOLUME_H

#include "../probe/uefi.h"

#define Q8B_KERNEL_PATH u"\\EFI\\Q8B\\kernel.macho"

/* A private SimpleFS volume for the synchronous DarwinBoot call. The original
 * ESP remains available for the sidecars with the same kernel basename. */
struct kernel_volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
    EFI_FILE_PROTOCOL root;
    EFI_FILE_PROTOCOL file;
    EFI_BOOT_SERVICES *bs;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *esp;
    EFI_FILE_PROTOCOL *esp_root;
    EFI_HANDLE handle;
    UINT8 *data;
    UINTN length;
    UINTN position;
    int opened;
    void (*on_read)(EFI_FILE_PROTOCOL *, void *);
    void *log;
};

EFI_STATUS kernel_volume_install(struct kernel_volume *volume);
void kernel_volume_close(struct kernel_volume *volume);

#endif
