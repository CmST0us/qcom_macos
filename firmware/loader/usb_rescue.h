// SPDX-License-Identifier: MIT
#pragma once

#include "boot_log_reader.h"

static const CHAR16 usb_image_path[] = u"\\EFI\\Q8B\\usb.efi";
static const CHAR16 *const usb_asset_paths[] = {
    usb_image_path, u"\\EFI\\Q8B\\usb.dtb", u"\\EFI\\Q8B\\usb.cpio.gz"
};
enum { USB_ASSET_COUNT = sizeof usb_asset_paths / sizeof usb_asset_paths[0] };

static const CHAR16 usb_base_options[] =
    u"acpi=off clk_ignore_unused reboot=cold earlycon console=ttyMSM0,115200 panic=10 "
    u"rdinit=/init dtb=\\EFI\\Q8B\\usb.dtb initrd=\\EFI\\Q8B\\usb.cpio.gz";
static const CHAR16 usb_nvme_option[] = u" q8b-nvme=1";

/* The caller owns the writable, NUL-terminated options through StartImage.
 * Keep the probe results for the single-slot loader's USB_BOOT.LOG. */
struct usb_rescue {
    EFI_HANDLE child;
    CHAR16 options[(sizeof usb_base_options + sizeof usb_nvme_option) / sizeof(CHAR16) - 1];
    UINT64 sizes[USB_ASSET_COUNT];
    const char *step;
};

static EFI_STATUS usb_asset_size(EFI_FILE_PROTOCOL *root, const CHAR16 *path, UINT64 *bytes) {
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS status = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (!file || !file->Close) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    union { EFI_FILE_INFO info; UINT8 bytes[256]; } buf = {0};
    UINTN size = sizeof buf;
    if (!status && !file->GetInfo) status = EFI_UNSUPPORTED;
    if (!status) status = file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &size, &buf);
    EFI_STATUS closed = file->Close(file);
    if (!status) status = closed;
    if (status) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (size < offsetof(EFI_FILE_INFO, FileName) || size > sizeof buf ||
        !buf.info.FileSize || (buf.info.Attribute & EFI_FILE_DIRECTORY)) return EFI_INVALID_PARAMETER;
    *bytes = buf.info.FileSize;
    return EFI_SUCCESS;
}

#define MEDIA_FILEPATH_DP 0x04

/* Append a FilePath node to the ESP's device path, replacing its final End node. */
static EFI_STATUS esp_file_device_path(EFI_BOOT_SERVICES *bs, EFI_HANDLE device,
                                       const CHAR16 *name, UINT16 name_bytes, EFI_DEVICE_PATH_PROTOCOL **out) {
    struct boot_log_partition esp;
    if (!boot_log_path(bs, device, &esp)) return EFI_UNSUPPORTED;
    const EFI_DEVICE_PATH_PROTOCOL *node = dp_next_node(&esp.hd->Header);
    const UINTN prefix = esp.parent_bytes + sizeof(*esp.hd);
    const UINT16 file_len = sizeof(*node) + name_bytes;
    const EFI_DEVICE_PATH_PROTOCOL file = {
        MEDIA_DEVICE_PATH, MEDIA_FILEPATH_DP, { (UINT8)file_len, (UINT8)(file_len >> 8) }
    };
    UINT8 *path = NULL;
    EFI_STATUS st = bs->AllocatePool(EfiLoaderData, prefix + file_len + sizeof(*node), (void **)&path);
    if (st || !path) return EFI_ERROR(st) ? st : EFI_OUT_OF_RESOURCES;
    __builtin_memcpy(path, esp.path, prefix);
    __builtin_memcpy(path + prefix, &file, sizeof(file));
    __builtin_memcpy(path + prefix + sizeof(file), name, name_bytes);
    __builtin_memcpy(path + prefix + file_len, node, sizeof(*node));
    *out = (EFI_DEVICE_PATH_PROTOCOL *)path;
    return EFI_SUCCESS;
}

/* Load the kernel directly from the same ESP the EFI stub will use for the
 * DTB and initrd. Only a successfully prepared child belongs to the caller. */
static EFI_STATUS prepare_usb_rescue(EFI_BOOT_SERVICES *bs, EFI_HANDLE parent, EFI_HANDLE device,
                                     EFI_FILE_PROTOCOL *root, int nvme, struct usb_rescue *rescue) {
    *rescue = (struct usb_rescue){.step = "USB services"};
    if (!root || !root->Open || !root->Close || !bs->AllocatePool || !bs->FreePool ||
        !bs->HandleProtocol || !bs->LoadImage || !bs->UnloadImage || !bs->StartImage)
        return EFI_UNSUPPORTED;
    rescue->step = "USB assets incomplete";
    for (unsigned i = 0; i < USB_ASSET_COUNT; ++i) {
        EFI_STATUS status = usb_asset_size(root, usb_asset_paths[i], &rescue->sizes[i]);
        if (status) return status;
    }

    rescue->step = "FileDevicePath(usb.efi)";
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    EFI_STATUS status = esp_file_device_path(bs, device, usb_image_path, sizeof usb_image_path, &path);
    if (status) return status;
    rescue->step = "LoadImage(usb.efi)";
    EFI_HANDLE child = NULL;
    status = bs->LoadImage(FALSE, parent, path, NULL, 0, &child);
    bs->FreePool(path);
    if (status || !child) goto failed;

    rescue->step = "LoadedImage(usb.efi)";
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    status = bs->HandleProtocol(child, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (status || !loaded) goto failed;
    if (loaded->DeviceHandle != device) {
        rescue->step = "LoadedImage.DeviceHandle does not match ESP";
        status = EFI_UNSUPPORTED;
        goto failed;
    }
    __builtin_memcpy(rescue->options, usb_base_options, sizeof usb_base_options);
    loaded->LoadOptionsSize = sizeof usb_base_options;
    if (nvme) {
        __builtin_memcpy(rescue->options + sizeof usb_base_options / sizeof(CHAR16) - 1,
                         usb_nvme_option, sizeof usb_nvme_option);
        loaded->LoadOptionsSize = sizeof rescue->options;
    }
    loaded->LoadOptions = rescue->options;
    rescue->child = child;
    return EFI_SUCCESS;

failed:
    if (child) bs->UnloadImage(child);
    return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
}

static EFI_STATUS start_usb_rescue(EFI_BOOT_SERVICES *bs, EFI_FILE_PROTOCOL **root, EFI_HANDLE child) {
    EFI_STATUS status = (*root)->Close(*root);
    *root = NULL;
    if (status) {
        bs->UnloadImage(child);
        return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    }
    /* A Linux handoff never returns. Firmware unloads a returned EFI application. */
    return bs->StartImage(child, NULL, NULL);
}
