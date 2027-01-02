// SPDX-License-Identifier: MIT
/* QEMU-only DarwinBoot endpoint. Recovery has already checked FILES.IDX and
 * every payload digest. Consume the actual RAM files in release index order. */
#include "../fastboot/fb_uefi_ext.h"
#include "../loader/kernel_volume.h"

static EFI_SYSTEM_TABLE *table;
static UNIXNU_LOADER_PROTOCOL loader;
static const UINTN lengths[] = {QCOM_MACOS_RELEASE_SIZES};
static CHAR16 *const paths[] = {
    QCOM_MACOS_KERNEL_PATH, QCOM_MACOS_KERNEL_PATH u".adt", QCOM_MACOS_KERNEL_PATH u".vroot",
    QCOM_MACOS_KERNEL_PATH u".trustcache", QCOM_MACOS_KERNEL_PATH u".gpuaddon"
};
enum { FILE_COUNT = sizeof(paths) / sizeof(paths[0]) };
_Static_assert(sizeof(lengths) / sizeof(lengths[0]) == FILE_COUNT + 1, "RAM files and seed");

static int consume(EFI_FILE_PROTOCOL *file, UINTN remaining) {
    static UINT8 buffer[65536];
    if (file->Write || file->Delete || !file->Read) return 0;
    for (;;) {
        UINTN count = sizeof(buffer);
        if (file->Read(file, &count, buffer) || count > remaining) return 0;
        if (!count) return !remaining;
        remaining -= count;
    }
}

static EFI_STATUS boot(UNIXNU_LOADER_PROTOCOL *self, const UNIXNU_LOADER_BOOT_REQUEST *request) {
    if (self != &loader || !request || !request->KernelPath || !request->BootArgs ||
        !request->Ramdisk || request->RamdiskSize != lengths[FILE_COUNT] ||
        request->DeviceTree || request->DeviceTreeSize || request->Kexts || request->KextCount)
        return EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < sizeof(QCOM_MACOS_KERNEL_PATH) / sizeof(CHAR16); ++i)
        if (request->KernelPath[i] != QCOM_MACOS_KERNEL_PATH[i]) return EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < 8; ++i)
        if (((UINT8 *)request->Ramdisk)[i] != "DBRDISK1"[i]) return EFI_INVALID_PARAMETER;

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    if (table->BootServices->HandleProtocol(request->Volume, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                            (void **)&volume) || !volume || volume->OpenVolume(volume, &root) || !root)
        return EFI_NOT_FOUND;
    UINTN i = 0;
    for (; i < FILE_COUNT; ++i) {
        EFI_FILE_PROTOCOL *file = NULL;
        if (root->Open(root, &file, paths[i], EFI_FILE_MODE_READ, 0) || !file) break;
        int valid = consume(file, lengths[i]);
        if (file->Close(file) || !valid) break;
    }
    if (root->Close(root) || i != FILE_COUNT) return EFI_DEVICE_ERROR;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = table->ConOut;
    out->OutputString(out, u"\r\nQEMU mock DarwinBoot RAM verified: ");
    out->OutputString(out, (CHAR16 *)request->BootArgs);
    out->OutputString(out, u"\r\nQEMU mock handoff complete\r\n");
    return EFI_TIMEOUT;
}

static EFI_STATUS unload(EFI_HANDLE image) {
    return table->BootServices->UninstallProtocolInterface(image, (EFI_GUID *)&gUniXNULoaderProtocolGuid,
                                                           &loader);
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    table = system;
    EFI_BOOT_SERVICES *bs = table->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    EFI_STATUS status = bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (status) return status;
    loaded->Unload = unload;
    loader.Revision = 0x00020000;
    loader.Boot = boot;
    return bs->InstallProtocolInterface(&image, (EFI_GUID *)&gUniXNULoaderProtocolGuid, 0, &loader);
}
