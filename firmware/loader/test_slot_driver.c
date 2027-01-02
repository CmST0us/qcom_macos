// SPDX-License-Identifier: MIT
/* QEMU-only DarwinBoot. The two slots carry distinct EFI drivers. Read the
 * loader's RAM volume and return the actual ADT to the host over ConOut. */
#include "../fastboot/fb_uefi_ext.h"
#include "kernel_volume.h"

#if !defined(QCOM_MACOS_TEST_SLOT) || (QCOM_MACOS_TEST_SLOT != 0 && QCOM_MACOS_TEST_SLOT != 1)
#error "Build this test driver for slot 0 or 1"
#endif

static EFI_SYSTEM_TABLE *table;
static UNIXNU_LOADER_PROTOCOL loader;

static void print(CHAR16 *text) {
    table->ConOut->OutputString(table->ConOut, text);
}

static void print_hex(const UINT8 *data, UINTN count) {
    static const CHAR16 digits[] = u"0123456789abcdef";
    CHAR16 line[65];
    while (count) {
        UINTN bytes = count < 32 ? count : 32;
        for (UINTN i = 0; i < bytes; ++i) {
            line[2 * i] = digits[data[i] >> 4];
            line[2 * i + 1] = digits[data[i] & 15];
        }
        line[2 * bytes] = 0;
        print(line);
        print(u"\r\n");
        data += bytes;
        count -= bytes;
    }
}

static int check_volume(EFI_FILE_PROTOCOL *root) {
    static const struct {
        CHAR16 *path;
        UINT8 marker;
    } files[] = {
        {QCOM_MACOS_KERNEL_PATH,                'K'},
        {QCOM_MACOS_KERNEL_PATH u".vroot",      'R'},
        {QCOM_MACOS_KERNEL_PATH u".trustcache", 'T'},
        {QCOM_MACOS_KERNEL_PATH u".gpuaddon",   'G'},
        {QCOM_MACOS_KERNEL_PATH u".adt",         0},
    };
    UINT8 buffer[1024];
    for (UINTN i = 0; i < sizeof files / sizeof files[0]; ++i) {
        EFI_FILE_PROTOCOL *file = NULL;
        if (root->Open(root, &file, files[i].path, EFI_FILE_MODE_READ, 0) || !file) return 0;
        UINTN bytes = sizeof buffer;
        int valid = !file->Write && !file->Delete && !file->Read(file, &bytes, buffer) &&
                    bytes && bytes < sizeof buffer;
        if (file->Close(file) || !valid) return 0;
        if (!files[i].marker) {
            /* The host checks the complete tree, including /chosen/q8b-slot,
             * against the on-disk binding and independently expected choice. */
            print(u"Q8B slot ADT\r\n");
            print_hex(buffer, bytes);
        } else if (bytes != 56 || buffer[54] != files[i].marker || buffer[55] != 'A' + QCOM_MACOS_TEST_SLOT) {
            return 0;
        }
    }
    return 1;
}

static EFI_STATUS boot(UNIXNU_LOADER_PROTOCOL *self, const UNIXNU_LOADER_BOOT_REQUEST *request) {
    if (self != &loader || !request || !request->KernelPath || !request->BootArgs ||
        request->Ramdisk || request->RamdiskSize || request->DeviceTree || request->DeviceTreeSize ||
        request->Kexts || request->KextCount) return EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < sizeof QCOM_MACOS_KERNEL_PATH / sizeof(CHAR16); ++i)
        if (request->KernelPath[i] != QCOM_MACOS_KERNEL_PATH[i]) return EFI_INVALID_PARAMETER;

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    if (table->BootServices->HandleProtocol(request->Volume, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                            (void **)&volume) || !volume || volume->OpenVolume(volume, &root) ||
        !root) return EFI_NOT_FOUND;
    print(QCOM_MACOS_TEST_SLOT ? u"\r\nQ8B slot driver B\r\n" : u"\r\nQ8B slot driver A\r\n");
    int valid = check_volume(root);
    if (root->Close(root) || !valid) return EFI_DEVICE_ERROR;
    print(u"Q8B slot args ");
    print((CHAR16 *)request->BootArgs);
    print(u"\r\nQ8B slot complete\r\n");
    /* A successful handoff never returns to the manager. */
    table->RuntimeServices->ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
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
