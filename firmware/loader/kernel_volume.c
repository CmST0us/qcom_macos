#include "kernel_volume.h"

#define OWNER(ptr, field) ((struct kernel_volume *)((UINT8 *)(ptr) - offsetof(struct kernel_volume, field)))

static EFI_STATUS file_close(EFI_FILE_PROTOCOL *file) {
    struct kernel_file *entry = (struct kernel_file *)file;
    /* DarwinBoot now owns its copy. Return this allocation before it picks
     * the physical XNU window from the firmware memory map. */
    if (entry->data) entry->volume->bs->FreePool(entry->data);
    entry->data = NULL;
    entry->opened = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    struct kernel_file *entry = (struct kernel_file *)file;
    struct kernel_volume *volume = entry->volume;
    const CHAR16 *name = entry->name;
    UINTN chars = 0;
    while (name[chars]) chars++;
    UINTN name_size = (chars + 1) * sizeof(CHAR16);
    if (!guid || !size) return EFI_INVALID_PARAMETER;
    if (!guid_eq(guid, &gEfiFileInfoGuid)) return EFI_UNSUPPORTED;
    UINTN needed = offsetof(EFI_FILE_INFO, FileName) + name_size;
    if (*size < needed) {
        *size = needed;
        return EFI_BUFFER_TOO_SMALL;
    }
    if (!buffer) return EFI_INVALID_PARAMETER;
    EFI_FILE_INFO *info = buffer;
    volume->bs->SetMem(info, needed, 0);
    info->Size = needed;
    info->FileSize = entry->length;
    info->PhysicalSize = entry->length;
    info->Attribute = 1; /* EFI_FILE_READ_ONLY */
    volume->bs->CopyMem(info->FileName, name, name_size);
    *size = needed;
    return EFI_SUCCESS;
}

static EFI_STATUS file_read(EFI_FILE_PROTOCOL *file, UINTN *size, void *buffer) {
    struct kernel_file *entry = (struct kernel_file *)file;
    struct kernel_volume *volume = entry->volume;
    if (!size || (*size && !buffer)) return EFI_INVALID_PARAMETER;
    UINTN remaining = entry->length - entry->position;
    if (*size > remaining) *size = remaining;
    if (*size) {
        volume->bs->CopyMem(buffer, entry->data + entry->position, *size);
        entry->position += *size;
        if (entry == &volume->kernel && entry->position == entry->length && volume->on_read)
            volume->on_read(volume->esp_root, volume->log);
    }
    return EFI_SUCCESS;
}

static int same_path(const CHAR16 *a, const CHAR16 *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static EFI_STATUS root_open(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, UINT64 mode, UINT64 attributes) {
    struct kernel_volume *volume = OWNER(root, root);
    if (!out || !path) return EFI_INVALID_PARAMETER;
    if (mode != EFI_FILE_MODE_READ || attributes) return EFI_UNSUPPORTED;
    struct kernel_file *entry = NULL;
    if (same_path(path, QCOM_MACOS_KERNEL_PATH)) entry = &volume->kernel;
    if (volume->adt.length && same_path(path, QCOM_MACOS_KERNEL_PATH u".adt")) entry = &volume->adt;
    if (volume->trust.length && same_path(path, QCOM_MACOS_KERNEL_PATH u".trustcache")) entry = &volume->trust;
    if (volume->addon.length && same_path(path, QCOM_MACOS_KERNEL_PATH u".gpuaddon")) entry = &volume->addon;
    if (volume->vroot.length && same_path(path, QCOM_MACOS_KERNEL_PATH u".vroot")) entry = &volume->vroot;
    if (entry) {
        if (!entry->data || entry->opened) return EFI_NOT_READY;
        entry->opened = 1;
        entry->position = 0;
        *out = &entry->file;
        return EFI_SUCCESS;
    }
    /* Never fall back to a similarly named installed kernel on a FAT volume. */
    if (!volume->esp_root) return EFI_NOT_FOUND;
    static const CHAR16 *const sidecars[] = {
        QCOM_MACOS_KERNEL_PATH u".adt", QCOM_MACOS_KERNEL_PATH u".trustcache",
        QCOM_MACOS_KERNEL_PATH u".gpuaddon", QCOM_MACOS_KERNEL_PATH u".vroot"
    };
    for (UINTN i = 0; i < sizeof(sidecars) / sizeof(sidecars[0]); i++) {
        if (same_path(path, sidecars[i]))
            return volume->esp_root->Open(volume->esp_root, out, path, mode, attributes);
    }
    return EFI_NOT_FOUND;
}

static EFI_STATUS root_close(EFI_FILE_PROTOCOL *root) {
    struct kernel_volume *volume = OWNER(root, root);
    EFI_FILE_PROTOCOL *backing = volume->esp_root;
    volume->esp_root = NULL;
    return backing ? backing->Close(backing) : EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, EFI_FILE_PROTOCOL **root) {
    struct kernel_volume *volume = OWNER(fs, fs);
    if (!root) return EFI_INVALID_PARAMETER;
    if (volume->esp_root) return EFI_NOT_READY;
    if (volume->esp) {
        EFI_STATUS st = volume->esp->OpenVolume(volume->esp, &volume->esp_root);
        if (st != EFI_SUCCESS) return st;
        if (!volume->esp_root) return EFI_DEVICE_ERROR;
    }
    *root = &volume->root;
    return EFI_SUCCESS;
}

static void init_file(struct kernel_volume *volume, struct kernel_file *entry, const CHAR16 *name) {
    entry->file = (EFI_FILE_PROTOCOL) {
        .Revision = 0x10000, .Close = file_close, .GetInfo = file_info, .Read = file_read
    };
    entry->volume = volume;
    entry->name = name;
}

EFI_STATUS kernel_volume_install(struct kernel_volume *volume) {
    volume->fs = (EFI_SIMPLE_FILE_SYSTEM_PROTOCOL) { .Revision = 0x10000, .OpenVolume = open_volume };
    volume->root = (EFI_FILE_PROTOCOL) { .Revision = 0x10000, .Open = root_open, .Close = root_close };
    init_file(volume, &volume->kernel, u"kernel.macho");
    init_file(volume, &volume->adt, u"kernel.macho.adt");
    init_file(volume, &volume->trust, u"kernel.macho.trustcache");
    init_file(volume, &volume->addon, u"kernel.macho.gpuaddon");
    init_file(volume, &volume->vroot, u"kernel.macho.vroot");
    return volume->bs->InstallProtocolInterface(&volume->handle,
            (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, 0, &volume->fs);
}

void kernel_volume_close(struct kernel_volume *volume) {
    struct kernel_file *entries[] = {
        &volume->kernel, &volume->adt, &volume->trust, &volume->addon, &volume->vroot
    };
    for (UINTN i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        if (entries[i]->data) volume->bs->FreePool(entries[i]->data);
        entries[i]->data = NULL;
    }
    if (volume->esp_root) root_close(&volume->root);
    if (volume->handle) {
        volume->bs->UninstallProtocolInterface(volume->handle,
                (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, &volume->fs);
        volume->handle = NULL;
    }
}
