// SPDX-License-Identifier: MIT
#include "slot_manager.h"
#include "usb_rescue.h"

#if !__STDC_HOSTED__
/* The standalone application supplies its own freestanding primitives.
 * Recovery links slot_manager.c with the installer's implementation. */
void *memcpy(void *dst, const void *src, size_t bytes) {
    UINT8 *d = dst;
    const UINT8 *s = src;
    while (bytes--) *d++ = *s++;
    return dst;
}

void *memset(void *dst, int value, size_t bytes) {
    UINT8 *d = dst;
    while (bytes--) *d++ = (UINT8)value;
    return dst;
}
#endif

static void print(EFI_SYSTEM_TABLE *system, CHAR16 *text) {
    if (system->ConOut && system->ConOut->OutputString)
        system->ConOut->OutputString(system->ConOut, text);
}

enum request { AUTOMATIC, STABLE, USB_RESCUE };

static enum request boot_request(EFI_SYSTEM_TABLE *system) {
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input = system->ConIn;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!input || !input->ReadKeyStroke) return AUTOMATIC;
    print(system, u"QcomMacosSlotStart: [S] stable  [F] USB Fastboot  [Enter] automatic\r\n");
    for (unsigned i = 0; i < 200; ++i) {
        EFI_INPUT_KEY key;
        if (input->ReadKeyStroke(input, &key) == EFI_SUCCESS) {
            if (key.UnicodeChar == 's' || key.UnicodeChar == 'S') return STABLE;
            if (key.UnicodeChar == 'f' || key.UnicodeChar == 'F') return USB_RESCUE;
            if (key.UnicodeChar == '\r') return AUTOMATIC;
        }
        if (!bs->Stall || bs->Stall(10000)) break;
    }
    return AUTOMATIC;
}

/* The source check already identified the J3 NVMe ESP. Its public rescue
 * files must remain usable even if neither QBS1 page or slot can be read. */
static EFI_STATUS usb_fastboot(EFI_BOOT_SERVICES *bs, EFI_HANDLE image, EFI_HANDLE esp) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_STATUS status = bs->HandleProtocol(esp, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&fs);
    if (status || !fs || !fs->OpenVolume) return EFI_ERROR(status) ? status : EFI_UNSUPPORTED;
    EFI_FILE_PROTOCOL *root = NULL;
    status = fs->OpenVolume(fs, &root);
    if (!root || !root->Close) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    struct usb_rescue rescue;
    if (!status) status = prepare_usb_rescue(bs, image, esp, root, TRUE, &rescue);
    if (status) {
        root->Close(root);
        return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    }
    return start_usb_rescue(bs, &root, rescue.child);
}

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    EFI_HANDLE esp = NULL;
    EFI_STATUS status = qcom_macos_slot_manager_source(system, image, &esp);
    if (status) return status;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (bs->SetWatchdogTimer) bs->SetWatchdogTimer(0, 0, 0, NULL);
    enum request request = boot_request(system);
    if (request == USB_RESCUE) return usb_fastboot(bs, image, esp);
    struct qcom_macos_slot_manager *manager = NULL;
    status = qcom_macos_slot_manager_open(system, esp, &manager);
    if (status) {
        print(system, u"QcomMacosSlotStart: cannot open installed slots\r\n");
        return status;
    }
    status = qcom_macos_slot_manager_boot(manager, image, request == STABLE);
    qcom_macos_slot_manager_close(manager);
    print(system, u"QcomMacosSlotStart: boot failed\r\n");
    return status;
}
