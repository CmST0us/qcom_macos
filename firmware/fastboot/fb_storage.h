#ifndef QCOM_MACOS_FB_STORAGE_H
#define QCOM_MACOS_FB_STORAGE_H

#include "fb_uefi_ext.h"
#include "fb_proto.h"

#define FB_MAX_GPT_PARTS 32

typedef struct {
    char name[36];
    EFI_HANDLE handle;
    EFI_BLOCK_IO_PROTOCOL *bio;
    EFI_BLOCK_IO_MEDIA media;
    UINT64 first_lba, size_bytes;
    const char *type;
} fb_gpt_part_t;

typedef struct {
    EFI_SYSTEM_TABLE *st;
    EFI_BOOT_SERVICES *bs;
    EFI_HANDLE image_handle;
    EFI_HANDLE esp_handle;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs;
    EFI_FILE_PROTOCOL *root;
    EFI_BLOCK_IO_PROTOCOL *lun0_disk;
    EFI_BLOCK_IO_MEDIA lun0_media;
    int legacy_earlylog;
    EFI_BLOCK_IO_PROTOCOL *part_efi;
    EFI_BLOCK_IO_PROTOCOL *part_userdata;
    fb_gpt_part_t parts[FB_MAX_GPT_PARTS];
    UINTN part_count;
    int has_auto_boot;
} fb_storage_t;

EFI_STATUS fb_storage_init(fb_storage_t *stor, EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st);
void fb_storage_close(fb_storage_t *stor);
EFI_STATUS fb_storage_write_flag(fb_storage_t *stor, const CHAR16 *path, const char *content);
int fb_storage_target_info(void *user, const char *target, const char **out_type, uint64_t *out_size);
void fb_storage_list_partitions(void *user, fb_part_emit_fn emit, void *emit_ctx);
int fb_storage_flash_target(void *user, const char *target, const uint8_t *data, size_t size,
                            char *err, size_t err_cap);
int fb_storage_erase_target(void *user, const char *target, char *err, size_t err_cap);
int fb_storage_oem_cmd(void *user, const char *args, fb_info_fn info, void *info_ctx,
                       char *err, size_t err_cap);
EFI_STATUS fb_storage_boot_darwin(fb_storage_t *stor, EFI_HANDLE volume);

#endif
