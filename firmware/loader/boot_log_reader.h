#ifndef Q8B_BOOT_LOG_READER_H
#define Q8B_BOOT_LOG_READER_H

#include "../fastboot/fb_uefi_ext.h"

/* The release GPT and the native UFS reader both allow 128 entries. */
enum { BOOT_LOG_GPT_ENTRIES = 128, Q8B_LUN_BLOCKS = 31246336, Q8B_ROOT_BLOCKS = 4297728 };

/* GPT slots in disk order. v3 and v2 share every extent and unique GUID.
 * HD() only carries the unique GUID. Fastboot checks the type in the GPT. */
enum { Q8B_EFI, Q8B_SYSTEM, Q8B_DATA, Q8B_LOG, Q8B_PARTITIONS };
struct q8b_partition {
    const char *name;
    UINT32 first_4k, blocks_4k;
    EFI_GUID type, unique;
};

static const struct q8b_partition q8b_full[Q8B_PARTITIONS] = {
    [Q8B_EFI] = {
        "efi", 256, 131072,
        {0xc12a7328, 0xf81f, 0x11d2, {0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b}},
        {0xb8a21cc3, 0xff53, 0x4af4, {0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda}}
    },
    [Q8B_SYSTEM] = {
        "macos-system", 131328, Q8B_ROOT_BLOCKS + 1024,
        {0x5d59b988, 0xf356, 0x5bc0, {0x89, 0x7b, 0xdc, 0x32, 0xe8, 0xb6, 0x98, 0xde}},
        {0xe5d704f9, 0x4d0c, 0x5c18, {0x9e, 0x4f, 0x2a, 0x93, 0x4a, 0x36, 0x9d, 0x89}}
    },
    [Q8B_DATA] = {
        "macos-data", 4430080, 26807808,
        {0x7c3457ef, 0x0000, 0x11aa, {0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac}},
        {0x5f5ca125, 0xa768, 0x5251, {0x8f, 0x14, 0x8f, 0x43, 0x1f, 0x07, 0xcd, 0x73}}
    },
    [Q8B_LOG] = {
        "q8b-log", 31237888, 8192,
        {0x51da5b7e, 0xaf33, 0x58e7, {0x8b, 0x27, 0x68, 0x3b, 0xbe, 0xf0, 0x4f, 0x77}},
        {0x8f127ff0, 0x8f61, 0x55b4, {0xab, 0x10, 0xe6, 0x8c, 0x04, 0xac, 0xbb, 0x6a}}
    }
};

static const EFI_GUID q8b_userdata_guid = {
    0x91a50c01, 0x7d42, 0x4888, {0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70}
};
static const EFI_GUID q8b_dual_userdata_guid = {
    0x124c6960, 0x40fe, 0x4d48, {0x8d, 0x66, 0x27, 0x4c, 0x51, 0xe5, 0x9c, 0xea}
};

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

/* Block I/O may require stricter alignment than AllocatePool provides.
 * Keep the allocation base for FreePool, including on a failed transfer. */
static inline EFI_STATUS q8b_io_buffer(EFI_BOOT_SERVICES *bs, UINTN bytes, UINTN alignment,
                                       void **pool, void **aligned) {
    const UINTN mask = alignment ? alignment - 1 : 0;
    if ((alignment & mask) || bytes > UINT64_MAX - mask) return EFI_UNSUPPORTED;
    EFI_STATUS status = bs->AllocatePool(EfiLoaderData, bytes + mask, pool);
    if (EFI_ERROR(status)) return status;
    if (!*pool) return EFI_OUT_OF_RESOURCES;
    if (status != EFI_SUCCESS) {
        bs->FreePool(*pool);
        return EFI_DEVICE_ERROR;
    }
    *aligned = (void *)(((uintptr_t)*pool + mask) & ~mask);
    return EFI_SUCCESS;
}

static EFI_STATUS boot_log_find_userdata(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *esp,
                                         UINT32 block_size, EFI_HANDLE *handles, UINTN count,
                                         struct boot_log_partition *userdata) {
    /* Validate all same-disk extents before reading, regardless of enumeration order. */
    const HARDDRIVE_DEVICE_PATH *seen[BOOT_LOG_GPT_ENTRIES];
    const UINT64 scale = 4096 / block_size;
    UINTN used = 0;
    int full = 0;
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
        for (UINTN slot = Q8B_SYSTEM; slot < Q8B_PARTITIONS; slot++) {
            if (boot_log_equal(hd->Signature, &q8b_full[slot].unique, sizeof(EFI_GUID))) full = 1;
        }
        int dual = boot_log_equal(hd->Signature, &q8b_dual_userdata_guid, sizeof(EFI_GUID));
        if (dual && (hd->PartitionNumber != 3 || hd->PartitionStart != 23658752 * scale ||
                     hd->PartitionSize != 7587328 * scale || esp->hd->PartitionNumber != 1 ||
                     esp->hd->PartitionStart != 256 * scale || esp->hd->PartitionSize != 65536 * scale))
            return EFI_UNSUPPORTED;
        if (dual || boot_log_equal(hd->Signature, &q8b_userdata_guid, sizeof(EFI_GUID)) ||
            boot_log_equal(hd->Signature, &q8b_full[Q8B_LOG].unique, sizeof(EFI_GUID))) {
            if (userdata->handle) return EFI_UNSUPPORTED;
            *userdata = part;
        }
    }
    /* A partially enumerated four-partition disk must never fall back to
     * legacy userdata. Every visible HD() must agree with its slot. */
    if (full) {
        for (UINTN i = 0; i < used; i++) {
            const HARDDRIVE_DEVICE_PATH *hd = seen[i];
            if (hd->PartitionNumber > Q8B_PARTITIONS) return EFI_UNSUPPORTED;
            const struct q8b_partition *expected = &q8b_full[hd->PartitionNumber - 1];
            if (!boot_log_equal(hd->Signature, &expected->unique, sizeof(EFI_GUID)) ||
                hd->PartitionStart != expected->first_4k * scale ||
                hd->PartitionSize != expected->blocks_4k * scale) return EFI_UNSUPPORTED;
        }
    }
    return userdata->handle ? EFI_SUCCESS : EFI_NOT_FOUND;
}

/* The same 32 MiB window occupies all of q8b-log or the tail of legacy
 * userdata. Both outputs are committed together after a single 4 KiB read. */
static inline EFI_STATUS read_boot_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE esp, void *block, UINT64 *first_lba) {
    enum { log_block_bytes = 4096 };
    if (!bs || !esp || !block || !first_lba || !bs->HandleProtocol ||
        !bs->LocateHandleBuffer || !bs->AllocatePool || !bs->FreePool) return EFI_INVALID_PARAMETER;

    struct boot_log_partition source, userdata = {0};
    if (!boot_log_path(bs, esp, &source) ||
        !boot_log_equal(source.hd->Signature, &q8b_full[Q8B_EFI].unique, sizeof(EFI_GUID))) return EFI_UNSUPPORTED;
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
    const UINT64 window = q8b_full[Q8B_LOG].blocks_4k * sectors_per_4k;
    if (userdata.hd->PartitionSize < window) return EFI_UNSUPPORTED;
    UINT64 relative = userdata.hd->PartitionSize - window;
    UINT64 absolute = userdata.hd->PartitionStart + relative;
    if (absolute % sectors_per_4k) return EFI_UNSUPPORTED;

    UINT32 media_id = io->Media->MediaId;
    void *pool = NULL, *aligned = NULL;
    status = q8b_io_buffer(bs, log_block_bytes, io->Media->IoAlign, &pool, &aligned);
    if (EFI_ERROR(status)) return status;
    status = io->ReadBlocks(io, media_id, relative, log_block_bytes, aligned);
    if (status == EFI_SUCCESS) {
        __builtin_memcpy(block, aligned, log_block_bytes);
        *first_lba = absolute / sectors_per_4k;
    } else if (!EFI_ERROR(status)) {
        status = EFI_DEVICE_ERROR;
    }
    bs->FreePool(pool);
    return status;
}

#endif
