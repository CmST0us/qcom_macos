/* QEMU-only DarwinBoot stand-in. Inspect the RAM handoff without opening
 * any block devices. The host models the kernel stage after QEMU exits. */
#include "../fastboot/fb_uefi_ext.h"
#include "../loader/kernel_volume.h"

static EFI_SYSTEM_TABLE *table;
static UNIXNU_LOADER_PROTOCOL loader;

/* The fixture generator pads each distinct file name to 64 bytes. */
static int payload(const UINT8 *data, UINTN size, const char *name) {
    if (!data || size != 64) return 0;
    for (UINTN i = 0; i < size; ++i) {
        if (data[i] != (UINT8)*name) return 0;
        if (*name) ++name;
    }
    return 1;
}

static int check_volume(EFI_FILE_PROTOCOL *root) {
    static const struct {
        CHAR16 *path;
        const char *name;
    } files[] = {
        {QCOM_MACOS_KERNEL_PATH,                "KERNEL.BIN"},
        {QCOM_MACOS_KERNEL_PATH u".adt",        "TREE.ADT"},
        {QCOM_MACOS_KERNEL_PATH u".vroot",      "ROOT.BIN"},
        {QCOM_MACOS_KERNEL_PATH u".trustcache", "TRUST.BIN"},
        {QCOM_MACOS_KERNEL_PATH u".gpuaddon",   "ADDON.BIN"},
    };
    for (UINTN i = 0; i < sizeof(files) / sizeof(files[0]); ++i) {
        EFI_FILE_PROTOCOL *file = NULL;
        if (root->Open(root, &file, files[i].path, EFI_FILE_MODE_READ, 0)) return 0;
        UINT8 buffer[65];
        UINTN size = sizeof(buffer);
        int valid = !file->Write && !file->Delete && !file->Read(file, &size, buffer) &&
                    payload(buffer, size, files[i].name);
        if (file->Close(file) || !valid) return 0;
    }
    return 1;
}

static EFI_STATUS boot(UNIXNU_LOADER_PROTOCOL *self, const UNIXNU_LOADER_BOOT_REQUEST *request) {
    if (self != &loader || !request || !request->KernelPath || !request->BootArgs ||
        !payload(request->Ramdisk, request->RamdiskSize, "DBRDISK1SEED.DBR") ||
        request->DeviceTree || request->DeviceTreeSize || request->Kexts || request->KextCount)
        return EFI_INVALID_PARAMETER;
    for (UINTN i = 0; i < sizeof(QCOM_MACOS_KERNEL_PATH) / sizeof(CHAR16); ++i)
        if (request->KernelPath[i] != QCOM_MACOS_KERNEL_PATH[i]) return EFI_INVALID_PARAMETER;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    if (table->BootServices->HandleProtocol(request->Volume, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                            (void **)&volume) || volume->OpenVolume(volume, &root))
        return EFI_NOT_FOUND;
    int valid = check_volume(root);
    if (root->Close(root) || !valid) return EFI_DEVICE_ERROR;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = table->ConOut;
    out->OutputString(out, u"\r\nQEMU mock DarwinBoot RAM verified: ");
    out->OutputString(out, (CHAR16 *)request->BootArgs);
    out->OutputString(out, u"\r\nQEMU mock handoff complete\r\n");
    /* A real handoff never returns. Require the caller to propagate this
     * deliberate stop and release the preflight resources. */
    return EFI_TIMEOUT;
}

static EFI_STATUS unload(EFI_HANDLE image) {
    return table->BootServices->UninstallProtocolInterface(image, (EFI_GUID *)&gUniXNULoaderProtocolGuid,
                                                           &loader);
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    table = system;
    EFI_BOOT_SERVICES *bs = table->BootServices;
    EFI_STATUS status = bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (status) return status;
    loaded->Unload = unload;
    loader.Revision = 0x00020000;
    loader.Boot = boot;
    return bs->InstallProtocolInterface(&image, (EFI_GUID *)&gUniXNULoaderProtocolGuid, 0, &loader);
}
