#ifndef Q8B_BOOT_LOG_READER_H
#define Q8B_BOOT_LOG_READER_H

#include "../fastboot/fb_uefi_ext.h"

/* The release GPT and the native UFS reader both allow 128 entries. */
enum { BOOT_LOG_GPT_ENTRIES = 128 };

struct boot_log_partition {
    EFI_HANDLE handle;
    const EFI_DEVICE_PATH_PROTOCOL *path;
    UINTN parent_bytes;
    const HARDDRIVE_DEVICE_PATH *hd;
};

static int boot_log_equal(const void *left, const void *right, UINTN size) {
    const UINT8 *a = left, *b = right;
    for (UINTN i = 0; i < size; i++) {
        if (a[i] != b[i]) return 0;
    }
    return 1;
}

/* Require a full, single-instance path ending in HD()/End. The prefix
 * includes the controller and LUN, even on disks with identical GPTs. */
static int boot_log_path(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, struct boot_log_partition *part) {
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    if (bs->HandleProtocol(handle, (EFI_GUID *)&gEfiDevicePathProtocolGuid,
                           (void **)&path) != EFI_SUCCESS || !path) return 0;

    const EFI_DEVICE_PATH_PROTOCOL *node = path;
    UINTN prefix = 0;
    while (node->Type != END_DEVICE_PATH_TYPE) {
        UINT16 length = dp_node_len(node);
        if (length < sizeof(*node) || prefix + length + sizeof(*node) > 4096) return 0;
        if (node->Type == MEDIA_DEVICE_PATH && node->SubType == MEDIA_HARDDRIVE_DP) {
            if (!prefix || length != sizeof(HARDDRIVE_DEVICE_PATH)) return 0;
            const EFI_DEVICE_PATH_PROTOCOL *end = dp_next_node(node);
            if (end->Type != END_DEVICE_PATH_TYPE || end->SubType != 0xff ||
                dp_node_len(end) != sizeof(*end)) return 0;
            part->handle = handle;
            part->path = path;
            part->parent_bytes = prefix;
            part->hd = (const HARDDRIVE_DEVICE_PATH *)node;
            return 1;
        }
        prefix += length;
        node = dp_next_node(node);
    }
    return 0;
}

static EFI_BLOCK_IO_PROTOCOL *boot_log_io(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *part) {
    EFI_BLOCK_IO_PROTOCOL *io = NULL;
    if (bs->HandleProtocol(part->handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                           (void **)&io) != EFI_SUCCESS || !io || !io->Media) return NULL;
    const EFI_BLOCK_IO_MEDIA *media = io->Media;
    if (!media->MediaPresent || !media->LogicalPartition ||
        (media->BlockSize != 4096 && media->BlockSize != 512) ||
        !part->hd->PartitionSize || media->LastBlock != part->hd->PartitionSize - 1) return NULL;
    return io;
}

static int boot_log_valid_extent(const HARDDRIVE_DEVICE_PATH *hd, UINT32 block_size) {
    /* Both the exclusive end LBA and its byte offset must be representable. */
    UINT64 limit = UINT64_MAX / block_size;
    return hd->MBRType == 2 && hd->SignatureType == SIGNATURE_TYPE_GUID &&
           hd->PartitionNumber && hd->PartitionNumber <= BOOT_LOG_GPT_ENTRIES &&
           hd->PartitionStart >= 2 && hd->PartitionStart < limit &&
           hd->PartitionSize && hd->PartitionSize <= limit - hd->PartitionStart;
}

static EFI_STATUS boot_log_find_userdata(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *esp,
                                         UINT32 block_size, EFI_HANDLE *handles, UINTN count,
                                         struct boot_log_partition *userdata) {
    /* Unique partition GUID from ./scripts/lib/mk_edl_bundle.py, in GPT byte order. */
    static const UINT8 userdata_guid[16] = {
        0x01, 0x0c, 0xa5, 0x91, 0x42, 0x7d, 0x88, 0x48,
        0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70
    };
    /* Validate all same-disk extents before reading, regardless of enumeration order. */
    const HARDDRIVE_DEVICE_PATH *seen[BOOT_LOG_GPT_ENTRIES];
    UINTN used = 0;
    seen[used++] = esp->hd;
    for (UINTN i = 0; i < count; i++) {
        struct boot_log_partition part;
        if (handles[i] == esp->handle || !boot_log_path(bs, handles[i], &part)) continue;
        if (part.parent_bytes != esp->parent_bytes ||
            !boot_log_equal(part.path, esp->path, esp->parent_bytes)) continue;

        const HARDDRIVE_DEVICE_PATH *hd = part.hd;
        if (used == BOOT_LOG_GPT_ENTRIES || !boot_log_valid_extent(hd, block_size))
            return EFI_UNSUPPORTED;
        for (UINTN j = 0; j < used; j++) {
            const HARDDRIVE_DEVICE_PATH *other = seen[j];
            if (hd->PartitionNumber == other->PartitionNumber ||
                boot_log_equal(hd->Signature, other->Signature, sizeof(hd->Signature)) ||
                (hd->PartitionStart < other->PartitionStart + other->PartitionSize &&
                 other->PartitionStart < hd->PartitionStart + hd->PartitionSize))
                return EFI_UNSUPPORTED;
        }
        seen[used++] = hd;
        if (boot_log_equal(hd->Signature, userdata_guid, sizeof(userdata_guid))) *userdata = part;
    }
    return userdata->handle ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/* Copy the raw first 4 KiB of the last 32 MiB of userdata. Only the caller
 * interprets the header. Both outputs are committed together on success. */
static EFI_STATUS read_boot_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE esp, void *block, UINT64 *first_lba) {
    enum { log_block_bytes = 4096, log_window_blocks = 8192 };
    static const UINT8 esp_guid[16] = {
        0xc3, 0x1c, 0xa2, 0xb8, 0x53, 0xff, 0xf4, 0x4a,
        0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda
    };
    if (!bs || !esp || !block || !first_lba || !bs->HandleProtocol ||
        !bs->LocateHandleBuffer || !bs->AllocatePool || !bs->FreePool) return EFI_INVALID_PARAMETER;

    struct boot_log_partition source, userdata = {0};
    if (!boot_log_path(bs, esp, &source) ||
        !boot_log_equal(source.hd->Signature, esp_guid, sizeof(esp_guid))) return EFI_UNSUPPORTED;
    EFI_BLOCK_IO_PROTOCOL *esp_io = boot_log_io(bs, &source);
    if (!esp_io) return EFI_UNSUPPORTED;
    UINT32 block_size = esp_io->Media->BlockSize;
    if (!boot_log_valid_extent(source.hd, block_size)) return EFI_UNSUPPORTED;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                               NULL, &count, &handles);
    if (EFI_ERROR(status)) return status;
    if (!handles) return EFI_NOT_FOUND;
    if (status == EFI_SUCCESS)
        status = boot_log_find_userdata(bs, &source, block_size, handles, count, &userdata);
    bs->FreePool(handles);
    if (status != EFI_SUCCESS) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;

    EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, &userdata);
    if (!io || !io->ReadBlocks || io->Media->BlockSize != block_size) return EFI_UNSUPPORTED;
    const UINT64 sectors_per_4k = log_block_bytes / block_size;
    const UINT64 window = log_window_blocks * sectors_per_4k;
    if (userdata.hd->PartitionSize < window) return EFI_UNSUPPORTED;
    UINT64 relative = userdata.hd->PartitionSize - window;
    UINT64 absolute = userdata.hd->PartitionStart + relative;
    if (absolute % sectors_per_4k) return EFI_UNSUPPORTED;

    /* IoAlign 0 and 1 both allow byte alignment. Keep the original pointer for FreePool. */
    UINT32 media_id = io->Media->MediaId;
    UINTN alignment = io->Media->IoAlign;
    UINTN mask = alignment ? alignment - 1 : 0;
    if (alignment & mask) return EFI_UNSUPPORTED;
    void *pool = NULL;
    status = bs->AllocatePool(EfiLoaderData, log_block_bytes + mask, &pool);
    if (EFI_ERROR(status)) return status;
    if (!pool) return EFI_OUT_OF_RESOURCES;
    void *aligned = (void *)(((uintptr_t)pool + mask) & ~mask);
    if (status == EFI_SUCCESS) status = io->ReadBlocks(io, media_id, relative, log_block_bytes, aligned);
    if (status == EFI_SUCCESS) {
        memcpy(block, aligned, log_block_bytes);
        *first_lba = absolute / sectors_per_4k;
    } else if (!EFI_ERROR(status)) {
        status = EFI_DEVICE_ERROR;
    }
    bs->FreePool(pool);
    return status;
}

#endif
