#ifndef Q8B_KERNEL_VOLUME_H
#define Q8B_KERNEL_VOLUME_H

#include "../probe/uefi.h"

#define Q8B_KERNEL_PATH u"\\EFI\\Q8B\\kernel.macho"

struct kernel_file {
    EFI_FILE_PROTOCOL file;
    struct kernel_volume *volume;
    const CHAR16 *name;
    UINT8 *data;
    UINTN length;
    UINTN position;
    int opened;
};

/* The ESP supplies VerifiedRoot. A board runtime may supply its own
 * matching ADT, signed addon and engineering trust module for one boot. */
struct kernel_volume {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
    EFI_FILE_PROTOCOL root;
    struct kernel_file kernel, adt, trust, addon;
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
