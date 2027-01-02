#ifndef QCOM_MACOS_BOOT_LOG_READER_H
#define QCOM_MACOS_BOOT_LOG_READER_H

#include "../fastboot/fb_uefi_ext.h"
#include "../../board/package/QcomMacosRecoveryTransaction.h"

/* The release GPT and the native UFS reader both allow 128 entries. */
enum { BOOT_LOG_GPT_ENTRIES = 128, QCOM_MACOS_ROOT_BLOCKS = 4297728 };

/* Fixed image extents and identities. Zero denotes the variable Data length
 * or log start. Resolve both from the selected disk's native-sector edges. */
enum { QCOM_MACOS_EFI, QCOM_MACOS_SYSTEM, QCOM_MACOS_DATA, QCOM_MACOS_LOG, QCOM_MACOS_PARTITIONS };
struct qcom_macos_partition {
    const char *name;
    UINT32 first_4k, blocks_4k;
    EFI_GUID type, unique;
};

static const struct qcom_macos_partition qcom_macos_full[QCOM_MACOS_PARTITIONS] = {
    [QCOM_MACOS_EFI] = {
        "efi", 256, 131072,
        {0xc12a7328, 0xf81f, 0x11d2, {0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b}},
        {0xb8a21cc3, 0xff53, 0x4af4, {0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda}}
    },
    [QCOM_MACOS_SYSTEM] = {
        "macos-system", 131328, QCOM_MACOS_ROOT_BLOCKS + 1024,
        {0x5d59b988, 0xf356, 0x5bc0, {0x89, 0x7b, 0xdc, 0x32, 0xe8, 0xb6, 0x98, 0xde}},
        {0xe5d704f9, 0x4d0c, 0x5c18, {0x9e, 0x4f, 0x2a, 0x93, 0x4a, 0x36, 0x9d, 0x89}}
    },
    [QCOM_MACOS_DATA] = {
        "macos-data", 4430080, 0,
        {0x7c3457ef, 0x0000, 0x11aa, {0xaa, 0x11, 0x00, 0x30, 0x65, 0x43, 0xec, 0xac}},
        {0x5f5ca125, 0xa768, 0x5251, {0x8f, 0x14, 0x8f, 0x43, 0x1f, 0x07, 0xcd, 0x73}}
    },
    [QCOM_MACOS_LOG] = {
        "q8b-log", 0, 8192,
        {0x51da5b7e, 0xaf33, 0x58e7, {0x8b, 0x27, 0x68, 0x3b, 0xbe, 0xf0, 0x4f, 0x77}},
        {0x8f127ff0, 0x8f61, 0x55b4, {0xab, 0x10, 0xe6, 0x8c, 0x04, 0xac, 0xbb, 0x6a}}
    }
};

static const EFI_GUID qcom_macos_userdata_guid = {
    0x91a50c01, 0x7d42, 0x4888, {0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70}
};
static const EFI_GUID qcom_macos_dual_userdata_guid = {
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

static const EFI_DEVICE_PATH_PROTOCOL *boot_log_device_path(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle) {
    EFI_DEVICE_PATH_PROTOCOL *path = NULL;
    if (!handle || bs->HandleProtocol(handle, (EFI_GUID *)&gEfiDevicePathProtocolGuid,
                                      (void **)&path) != EFI_SUCCESS) return NULL;
    return path;
}

/* A whole disk ends at the parent prefix. A partition appends HD()/End.
 * Reject short-form HD() paths and multiple device path instances. */
static int boot_log_parse_device(EFI_HANDLE handle, const EFI_DEVICE_PATH_PROTOCOL *path,
                                 struct boot_log_partition *part) {
    const EFI_DEVICE_PATH_PROTOCOL *node = path;
    const HARDDRIVE_DEVICE_PATH *hd = NULL;
    UINTN prefix = 0;
    while (node->Type != END_DEVICE_PATH_TYPE) {
        UINT16 length = dp_node_len(node);
        if (length < sizeof(*node) || prefix + length + sizeof(*node) > 4096) return 0;
        if (node->Type == MEDIA_DEVICE_PATH && node->SubType == MEDIA_HARDDRIVE_DP) {
            if (length != sizeof(HARDDRIVE_DEVICE_PATH)) return 0;
            hd = (const HARDDRIVE_DEVICE_PATH *)node;
            node = dp_next_node(node);
            break;
        }
        prefix += length;
        node = dp_next_node(node);
    }
    if (!prefix || node->Type != END_DEVICE_PATH_TYPE || node->SubType != 0xff ||
        dp_node_len(node) != sizeof(*node)) return 0;
    *part = (struct boot_log_partition){handle, path, prefix, hd};
    return 1;
}

static int boot_log_device(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, struct boot_log_partition *part) {
    const EFI_DEVICE_PATH_PROTOCOL *path = boot_log_device_path(bs, handle);
    return path && boot_log_parse_device(handle, path, part);
}

static int boot_log_path(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, struct boot_log_partition *part) {
    struct boot_log_partition device;
    if (!boot_log_device(bs, handle, &device) || !device.hd) return 0;
    *part = device;
    return 1;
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
static inline EFI_STATUS qcom_macos_io_buffer(EFI_BOOT_SERVICES *bs, UINTN bytes, UINTN alignment,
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

/* limit is the exclusive end of the dedicated log, in native sectors. */
static int boot_log_partition_edges(UINT64 scale, UINT64 limit, UINT64 edges[QCOM_MACOS_PARTITIONS + 1]) {
    const UINT64 mib = 256 * scale;
    const UINT64 log_blocks = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k * scale;
    if (limit % mib || limit > (1ULL << 32) * scale - mib ||
        limit <= qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale + log_blocks) return 0;
    for (UINTN i = 0; i < QCOM_MACOS_LOG; ++i) edges[i] = qcom_macos_full[i].first_4k * scale;
    edges[QCOM_MACOS_LOG] = limit - log_blocks;
    edges[QCOM_MACOS_PARTITIONS] = limit;
    return 1;
}

/* Only the partition area rounds down to MiB. The backup GPT header stays
 * at the physical LastBlock, including a fractional MiB at the tail. */
static inline int boot_log_full_edges(UINT32 sector, UINT64 last, UINT64 edges[QCOM_MACOS_PARTITIONS + 1]) {
    if ((sector != 512 && sector != 4096) || last >= UINT64_MAX / sector) return 0;
    const UINT64 mib = (1 << 20) / sector;
    const UINT64 aligned_end = (last + 1) / mib * mib;
    return aligned_end > mib && boot_log_partition_edges(4096 / sector, aligned_end - mib, edges);
}

static int boot_log_slot_matches(const HARDDRIVE_DEVICE_PATH *hd, UINTN slot, const UINT64 *edges) {
    return slot < QCOM_MACOS_PARTITIONS && hd->PartitionNumber == slot + 1 &&
           boot_log_equal(hd->Signature, &qcom_macos_full[slot].unique, sizeof(EFI_GUID)) &&
           hd->PartitionStart == edges[slot] && hd->PartitionSize == edges[slot + 1] - edges[slot];
}

static EFI_STATUS boot_log_find_userdata(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *esp,
                                         UINT32 block_size, EFI_HANDLE *handles, UINTN count,
                                         struct boot_log_partition *userdata) {
    /* Validate all same-disk extents before reading, regardless of enumeration order. */
    const HARDDRIVE_DEVICE_PATH *seen[BOOT_LOG_GPT_ENTRIES];
    const UINT64 scale = 4096 / block_size;
    EFI_HANDLE parent = NULL;
    UINTN used = 0;
    int full = 0;
    seen[used++] = esp->hd;
    for (UINTN i = 0; i < count; i++) {
        struct boot_log_partition part;
        if (handles[i] == esp->handle || !boot_log_device(bs, handles[i], &part)) continue;
        if (part.parent_bytes != esp->parent_bytes ||
            !boot_log_equal(part.path, esp->path, esp->parent_bytes)) continue;
        if (!part.hd) {
            if (parent) return EFI_UNSUPPORTED;
            parent = part.handle;
            continue;
        }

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
        for (UINTN slot = QCOM_MACOS_SYSTEM; slot < QCOM_MACOS_PARTITIONS; slot++) {
            if (!boot_log_equal(hd->Signature, &qcom_macos_full[slot].unique, sizeof(EFI_GUID))) continue;
            EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, &part);
            if (!io || io->Media->BlockSize != block_size) return EFI_UNSUPPORTED;
            full = 1;
            break;
        }
        int dual = boot_log_equal(hd->Signature, &qcom_macos_dual_userdata_guid, sizeof(EFI_GUID));
        if (dual && (hd->PartitionNumber != 3 || hd->PartitionStart != 23658752 * scale ||
                     hd->PartitionSize != 7587328 * scale || esp->hd->PartitionNumber != 1 ||
                     esp->hd->PartitionStart != 256 * scale || esp->hd->PartitionSize != 65536 * scale))
            return EFI_UNSUPPORTED;
        if (dual || boot_log_equal(hd->Signature, &qcom_macos_userdata_guid, sizeof(EFI_GUID)) ||
            boot_log_equal(hd->Signature, &qcom_macos_full[QCOM_MACOS_LOG].unique, sizeof(EFI_GUID))) {
            if (userdata->handle) return EFI_UNSUPPORTED;
            *userdata = part;
        }
    }
    /* A partially enumerated four-partition disk must never fall back to
     * legacy userdata. Every visible HD() must agree with its slot. */
    if (full) {
        if (!userdata->handle || userdata->hd->PartitionNumber != QCOM_MACOS_LOG + 1 ||
            !boot_log_equal(userdata->hd->Signature, &qcom_macos_full[QCOM_MACOS_LOG].unique, sizeof(EFI_GUID)))
            return EFI_UNSUPPORTED;
        UINT64 edges[QCOM_MACOS_PARTITIONS + 1];
        if (parent) {
            EFI_BLOCK_IO_PROTOCOL *io = NULL;
            if (bs->HandleProtocol(parent, (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&io) ||
                !io || !io->Media || !io->Media->MediaPresent || io->Media->LogicalPartition ||
                io->Media->RemovableMedia || io->Media->BlockSize != block_size ||
                (block_size == 4096 && io->Media->LastBlock > UINT32_MAX) ||
                !boot_log_full_edges(block_size, io->Media->LastBlock, edges)) return EFI_UNSUPPORTED;
        } else {
            /* Older firmware can publish only HD() handles. The log's GPT
             * extent then bounds this read-only, non-APFS compatibility path. */
            const UINT64 limit = userdata->hd->PartitionStart + userdata->hd->PartitionSize;
            if (!boot_log_partition_edges(scale, limit, edges)) return EFI_UNSUPPORTED;
        }
        for (UINTN i = 0; i < used; i++) {
            const HARDDRIVE_DEVICE_PATH *hd = seen[i];
            if (!boot_log_slot_matches(hd, hd->PartitionNumber - 1, edges)) return EFI_UNSUPPORTED;
        }
    }
    return userdata->handle ? EFI_SUCCESS : EFI_NOT_FOUND;
}

struct boot_log_media {
    int automatic;               /* Resolve the transport from this ESP. */
    int nvme;                    /* Explicit selection or resolved transport. */
    int apfs;                    /* Explicit UFS APFS boots also require both GPTs. */
    int nvme_path;               /* Found on the loaded image's ESP. */
    int virtio;                  /* ArmVirt can expose the UFS image in 512-byte sectors. */
    int valid_esp;               /* Valid path, independent of receipt availability. */
    UINT32 nsid, block_size;
    UINT64 last_lba;             /* Physical namespace LBA, not a 4 KiB index. */
    const char *stage;
    int verified;
    int recovery_pending;
};

/* The 260818 firmware prefixes its PCIe hierarchy with a VenHw node.
 * Match J3 by PNP0A08 UID and the actual PCI device/function hops, never
 * by the partition GUID. EDK II on virt publishes a plain PciRoot instead. */
static int boot_log_j3(const EFI_DEVICE_PATH_PROTOCOL *node, const EFI_DEVICE_PATH_PROTOCOL *ns) {
    if (node->Type != 1 || node->SubType != 4) return 1;
    if (dp_node_len(node) != sizeof(*node) + sizeof(EFI_GUID)) return 0;
    node = dp_next_node(node);
    if (node == ns || node->Type != 2 || node->SubType != 1 || dp_node_len(node) != 12) return 0;
    UINT32 hid, uid;
    __builtin_memcpy(&hid, node + 1, sizeof(hid));
    __builtin_memcpy(&uid, (const UINT8 *)node + 8, sizeof(uid));
    if (hid != 0x0a0841d0 || uid != 2) return 0;
    static const UINT8 devices[] = {0, 0, 3, 0};
    unsigned hops = 0;
    while ((node = dp_next_node(node)) != ns) {
        if (node->Type != 1 || node->SubType != 1 || dp_node_len(node) != 6 ||
            hops == sizeof(devices)) return 0;
        const UINT8 *pci = (const UINT8 *)(node + 1);
        if (pci[0] || pci[1] != devices[hops++]) return 0;
    }
    return hops == 2 || hops == 4;
}

/* Qualcomm gEfiUfsLU0Guid .. gEfiUfsLU7Guid. An explicit nonzero LU
 * cannot be overridden by an appended UFS(0,0) node. A controller with
 * an opaque GUID needs that terminal node to identify its LUN. */
static int boot_log_ufs_vendor(const EFI_DEVICE_PATH_PROTOCOL *vendor, int standard_ufs) {
    static const EFI_GUID lu[] = {
        {0x860845c1, 0xbe09, 0x4355, {0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a}},
        {0x8d90d477, 0x39a3, 0x4a38, {0xab, 0x9e, 0x58, 0x6f, 0xf6, 0x9e, 0xd0, 0x51}},
        {0xedf85868, 0x87ec, 0x4f77, {0x9c, 0xda, 0x5f, 0x10, 0xdf, 0x2f, 0xe6, 0x01}},
        {0x1ae69024, 0x8aeb, 0x4df8, {0xbc, 0x98, 0x00, 0x32, 0xdb, 0xdf, 0x50, 0x24}},
        {0xd33f1985, 0xf107, 0x4a85, {0xbe, 0x38, 0x68, 0xdc, 0x7a, 0xd3, 0x2c, 0xea}},
        {0x4ba1d05f, 0x088e, 0x483f, {0xa9, 0x7e, 0xb1, 0x9b, 0x9c, 0xcf, 0x59, 0xb0}},
        {0x4acf98f6, 0x26fa, 0x44d2, {0x81, 0x32, 0x28, 0x2f, 0x2d, 0x19, 0xa4, 0xc5}},
        {0x8598155f, 0x34de, 0x415c, {0x8b, 0x55, 0x84, 0x3e, 0x33, 0x22, 0xd3, 0x6f}}
    };
    for (UINTN i = 0; i < sizeof(lu) / sizeof(lu[0]); ++i) {
        if (boot_log_equal(vendor + 1, &lu[i], sizeof(EFI_GUID)))
            return i == 0 && dp_node_len(vendor) == sizeof(*vendor) + sizeof(EFI_GUID);
    }
    return standard_ufs;
}

/* ArmVirt exposes virtio-blk directly at a PCI or Virtio MMIO node. */
static int boot_log_namespace(const struct boot_log_partition *esp, struct boot_log_media *media) {
    static const EFI_GUID virtio_mmio = {
        0x837dca9e, 0xe874, 0x4d82, {0xb2, 0x9a, 0x23, 0xfe, 0x0e, 0x23, 0xd1, 0xe2}
    };
    const EFI_DEVICE_PATH_PROTOCOL *node = esp->path;
    const EFI_DEVICE_PATH_PROTOCOL *hd = &esp->hd->Header;
    media->stage = "namespace";
    media->nvme_path = 0;
    media->virtio = 0;
    media->nsid = 0;
    int vendor = 0, pci = 0, root = 0;
    while (node != hd && node->Type != 3) {
        UINT16 length = dp_node_len(node);
        if (node->Type == 1 && node->SubType == 4) {
            if (vendor || root || pci || length < sizeof(*node) + sizeof(EFI_GUID)) return 0;
            vendor = 1;
        } else if (node->Type == 2 && node->SubType == 1) {
            if (root || pci || length != 12) return 0;
            UINT32 hid, uid;
            __builtin_memcpy(&hid, node + 1, sizeof(hid));
            __builtin_memcpy(&uid, (const UINT8 *)node + 8, sizeof(uid));
            if ((hid != 0x0a0341d0 && hid != 0x0a0841d0) || (!vendor && uid)) return 0;
            root = 1;
        } else if (node->Type == 1 && node->SubType == 1) {
            const UINT8 *address = (const UINT8 *)(node + 1);
            if (length != 6 || address[0] > 7 || address[1] > 31) return 0;
            pci = 1;
        } else return 0;
        node = dp_next_node(node);
    }
    if (!vendor && !pci) return 0;
    if (node != hd) {
        /* UEFI 2.11 §10.3.4. A transport must be the only messaging
         * node and immediately precede the partition. */
        media->nvme_path = node->SubType == 0x17;
        if (dp_next_node(node) != hd) return 0;
        if (media->nvme_path) {
            if (!pci || dp_node_len(node) != 16 || !boot_log_j3(esp->path, node)) return 0;
            __builtin_memcpy(&media->nsid, node + 1, sizeof(media->nsid));
            if (!media->nsid || media->nsid == UINT32_MAX) return 0;
        } else if (node->SubType != 0x19 || dp_node_len(node) != 6 ||
                   ((const UINT8 *)(node + 1))[1] != 0 ||
                   (vendor && ((const UINT8 *)(node + 1))[0] != 0)) return 0;
    }
    if (vendor && !media->nvme_path) {
        if (root || pci) return 0;
        if (boot_log_equal(esp->path + 1, &virtio_mmio, sizeof(EFI_GUID))) {
            if (node != hd || dp_node_len(esp->path) != sizeof(*node) + sizeof(EFI_GUID) + sizeof(UINT64))
                return 0;
            media->virtio = 1;
        } else if (!boot_log_ufs_vendor(esp->path, node != hd)) return 0;
    } else if (node == hd && pci) {
        media->virtio = 1;
    }
    if (media->automatic) media->nvme = media->nvme_path;
    if (media->nvme != media->nvme_path) {
        media->stage = "selector";
        return 0;
    }
    return 1;
}

/* UEFI 2.11 §5.3. Q8B uses little-endian GPT revision 1.0 and 128 entries.
 * Both copies must match the same complete, canonical v3 layout. */
#pragma pack(push, 1)
struct boot_gpt_header {
    EFI_TABLE_HEADER header;
    UINT64 current, alternate, first, last;
    EFI_GUID disk;
    UINT64 table;
    UINT32 count, entry_bytes, entries_crc;
};
struct boot_gpt_entry {
    EFI_GUID type, unique;
    UINT64 first, last, attributes;
    CHAR16 name[36];
};
#pragma pack(pop)
_Static_assert(sizeof(struct boot_gpt_header) == 92, "GPT header");
_Static_assert(sizeof(struct boot_gpt_entry) == 128, "GPT entry");
enum { BOOT_GPT_BYTES = BOOT_LOG_GPT_ENTRIES * sizeof(struct boot_gpt_entry) };

static const EFI_GUID qcom_macos_nvme_disk_guid = {
    0x0e84a0e9, 0x934e, 0x4fd8, {0xbc, 0x73, 0x96, 0xb7, 0xc0, 0x83, 0x38, 0xac}
};
static const EFI_GUID qcom_macos_ufs_disk_guid = {
    0x8a4e5138, 0x4200, 0x4d41, {0x83, 0x4f, 0x53, 0x32, 0x37, 0x32, 0x30, 0x32}
};

static int boot_log_check_layout(EFI_BOOT_SERVICES *bs, struct boot_gpt_header *gpt,
                                 const UINT8 *entries, UINT64 current, UINT64 alternate,
                                 UINT64 table, const UINT64 *edges, int nvme) {
    if (!boot_log_equal(gpt, "EFI PART", 8) || gpt->header.Revision != 0x10000 ||
        gpt->header.HeaderSize != sizeof(*gpt) || gpt->header.Reserved ||
        gpt->current != current || gpt->alternate != alternate || gpt->table != table ||
        gpt->first != edges[QCOM_MACOS_EFI] || gpt->last != edges[QCOM_MACOS_PARTITIONS] - 1 ||
        !boot_log_equal(&gpt->disk, nvme ? &qcom_macos_nvme_disk_guid : &qcom_macos_ufs_disk_guid, sizeof(EFI_GUID)) ||
        gpt->count != BOOT_LOG_GPT_ENTRIES || gpt->entry_bytes != sizeof(struct boot_gpt_entry))
        return 0;

    /* Recovery also hashes the original wire bytes, including the stored CRC. */
    struct boot_gpt_header header = *gpt;
    header.header.CRC32 = 0;
    UINT32 crc;
    if (bs->CalculateCrc32(&header, sizeof(header), &crc) != EFI_SUCCESS || crc != gpt->header.CRC32 ||
        bs->CalculateCrc32(entries, BOOT_GPT_BYTES, &crc) != EFI_SUCCESS || crc != gpt->entries_crc)
        return 0;

    for (UINTN i = 0; i < QCOM_MACOS_PARTITIONS; i++) {
        const struct qcom_macos_partition *part = &qcom_macos_full[i];
        struct boot_gpt_entry expected = {
            .type = part->type, .unique = part->unique, .first = edges[i], .last = edges[i + 1] - 1
        };
        for (UINTN n = 0; part->name[n]; n++) expected.name[n] = part->name[n];
        if (!boot_log_equal(entries + i * sizeof(expected), &expected, sizeof(expected))) return 0;
    }
    for (UINTN i = QCOM_MACOS_PARTITIONS * sizeof(struct boot_gpt_entry); i < BOOT_GPT_BYTES; i++)
        if (entries[i]) return 0;
    return 1;
}

/* The USB recovery service uses this entry point exclusively for NVMe. */
static inline int boot_log_check_gpt(EFI_BOOT_SERVICES *bs, struct boot_gpt_header *gpt,
                                     const UINT8 *entries, UINT64 current, UINT64 alternate,
                                     UINT64 table, const UINT64 *edges) {
    return boot_log_check_layout(bs, gpt, entries, current, alternate, table, edges, 1);
}

/* Pin the original MediaId for every transfer. A media change also
 * invalidates the GPT when the final read is the first to report it. */
#define BOOT_LOG_NO_MEDIA      (EFI_ERROR_BIT | 12ULL)
#define BOOT_LOG_MEDIA_CHANGED (EFI_ERROR_BIT | 13ULL)

static EFI_STATUS boot_log_media_status(const EFI_BLOCK_IO_MEDIA *now, const EFI_BLOCK_IO_MEDIA *original) {
    if (!now || !now->MediaPresent) return BOOT_LOG_NO_MEDIA;
    if (now->MediaId != original->MediaId || now->LogicalPartition != original->LogicalPartition ||
        now->BlockSize != original->BlockSize || now->LastBlock != original->LastBlock ||
        now->IoAlign != original->IoAlign || now->RemovableMedia != original->RemovableMedia)
        return BOOT_LOG_MEDIA_CHANGED;
    return EFI_SUCCESS;
}

static EFI_STATUS boot_log_disk_read(EFI_BLOCK_IO_PROTOCOL *disk, const EFI_BLOCK_IO_MEDIA *original,
                                     UINT64 lba, UINTN bytes, void *buffer) {
    EFI_STATUS status = disk->ReadBlocks(disk, original->MediaId, lba, bytes, buffer);
    EFI_STATUS media = boot_log_media_status(disk->Media, original);
    return media == EFI_SUCCESS ? status : media;
}

/* Match at node boundaries, even for an invalid HD()/End suffix. An NSID
 * on one controller names one namespace. A conflicting EUI-64 for that
 * same address must fail the full path comparison, not hide a duplicate. */
static int boot_log_same_parent(const EFI_DEVICE_PATH_PROTOCOL *path,
                                const struct boot_log_partition *esp) {
    for (const EFI_DEVICE_PATH_PROTOCOL *node = esp->path; node != &esp->hd->Header;
         node = dp_next_node(node)) {
        UINT16 bytes = dp_node_len(node);
        if (dp_node_len(path) != bytes) return 0;
        if (node->Type == 3 && node->SubType == 0x17) bytes = sizeof(*node) + sizeof(UINT32);
        if (!boot_log_equal(path, node, bytes)) return 0;
        path = dp_next_node(path);
    }
    return 1;
}

/* Read the GPT and the log through one physical Block I/O handle. Some EFI
 * implementations publish only the ESP. Reject conflicting visible HD()
 * handles even though the full table is available on the namespace. */
static EFI_STATUS boot_log_read_disk(EFI_BOOT_SERVICES *bs, const struct boot_log_partition *esp,
                                     EFI_BLOCK_IO_PROTOCOL *esp_io, const EFI_BLOCK_IO_MEDIA *esp_media,
                                     EFI_HANDLE *handles, UINTN count, struct boot_log_media *media,
                                     void *block, UINT64 *first_lba) {
    const HARDDRIVE_DEVICE_PATH *visible[QCOM_MACOS_PARTITIONS] = {esp->hd};
    EFI_BLOCK_IO_PROTOCOL *disk = NULL;
    int found_esp = 0;
    const UINT32 sector = media->block_size;
    media->stage = "parent";
    if (esp->hd->PartitionNumber != 1 || !bs->CalculateCrc32) return EFI_UNSUPPORTED;
    for (UINTN i = 0; i < count; i++) {
        if (handles[i] == esp->handle) {
            if (found_esp) return EFI_UNSUPPORTED;
            found_esp = 1;
            continue;
        }
        const EFI_DEVICE_PATH_PROTOCOL *path = boot_log_device_path(bs, handles[i]);
        if (!path || !boot_log_same_parent(path, esp)) continue;
        struct boot_log_partition part;
        if (!boot_log_parse_device(handles[i], path, &part) || part.parent_bytes != esp->parent_bytes ||
            !boot_log_equal(part.path, esp->path, esp->parent_bytes))
            return EFI_UNSUPPORTED;
        if (!part.hd) {
            if (disk || bs->HandleProtocol(part.handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                            (void **)&disk) != EFI_SUCCESS || !disk) return EFI_UNSUPPORTED;
            continue;
        }
        const HARDDRIVE_DEVICE_PATH *hd = part.hd;
        EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, &part);
        if (!io || io->Media->BlockSize != sector || !boot_log_valid_extent(hd, sector) ||
            hd->PartitionNumber > QCOM_MACOS_PARTITIONS || visible[hd->PartitionNumber - 1])
            return EFI_UNSUPPORTED;
        visible[hd->PartitionNumber - 1] = hd;
    }
    if (!disk || !found_esp) return EFI_NOT_FOUND;
    if (!disk->ReadBlocks || !disk->Media || disk->Media->LogicalPartition ||
        !disk->Media->MediaPresent || disk->Media->RemovableMedia ||
        disk->Media->BlockSize != sector) return EFI_UNSUPPORTED;

    media->stage = "geometry";
    const EFI_BLOCK_IO_MEDIA original = *disk->Media;
    const UINT64 last = original.LastBlock;
    media->last_lba = last;
    if (!media->nvme && !media->virtio && (sector != 4096 || last > UINT32_MAX))
        return EFI_UNSUPPORTED;
    UINT64 edges[QCOM_MACOS_PARTITIONS + 1];
    if (!boot_log_full_edges(sector, last, edges)) return EFI_UNSUPPORTED;
    const UINT64 scale = 4096 / sector;
    for (UINTN i = 0; i < QCOM_MACOS_PARTITIONS; i++) {
        const HARDDRIVE_DEVICE_PATH *hd = visible[i];
        if (hd && !boot_log_slot_matches(hd, i, edges)) return EFI_UNSUPPORTED;
    }

    const UINTN bytes = sector + BOOT_GPT_BYTES;
    const UINT64 backup = last - BOOT_GPT_BYTES / sector;
    void *pool = NULL, *buffer = NULL;
    EFI_STATUS status = qcom_macos_io_buffer(bs, bytes, original.IoAlign, &pool, &buffer);
    if (status != EFI_SUCCESS) return status;
    UINT8 *data = buffer;
    media->stage = "primary";
    status = boot_log_disk_read(disk, &original, 1, bytes, data);
    if (status == EFI_SUCCESS &&
        !boot_log_check_layout(bs, buffer, data + sector, 1, last, 2, edges, media->nvme))
        status = EFI_UNSUPPORTED;
    if (status == EFI_SUCCESS) {
        media->stage = "backup";
        status = boot_log_disk_read(disk, &original, backup, bytes, data);
        struct boot_gpt_header *header = (struct boot_gpt_header *)(data + BOOT_GPT_BYTES);
        if (status == EFI_SUCCESS &&
            !boot_log_check_layout(bs, header, data, last, 1, backup, edges, media->nvme))
            status = EFI_UNSUPPORTED;
    }
    if (status == EFI_SUCCESS) {
        /* An existing ESP survives a Data reset. Mounting the new container
         * before FINISH can change the checkpoint that READY sealed. Leave
         * even a torn job to Recovery, and tolerate unrelated guard bytes
         * from older installations which never initialized this page. */
        media->stage = "recovery";
        status = boot_log_disk_read(disk, &original, QCOM_MACOS_RECOVERY_TXN_BLOCK * scale,
                                    sizeof(struct qcom_macos_recovery_transaction), data);
        if (status == EFI_SUCCESS && boot_log_equal(data, QCOM_MACOS_RECOVERY_MAGIC, sizeof(QCOM_MACOS_RECOVERY_MAGIC) - 1)) {
            media->recovery_pending = 1;
            status = EFI_NOT_READY;
        }
    }
    if (status == EFI_SUCCESS) {
        media->stage = "log";
        status = boot_log_disk_read(disk, &original, edges[QCOM_MACOS_LOG], 4096, data);
        EFI_STATUS esp_status = boot_log_media_status(esp_io->Media, esp_media);
        if (esp_status != EFI_SUCCESS) status = esp_status;
        media->verified = status != BOOT_LOG_NO_MEDIA && status != BOOT_LOG_MEDIA_CHANGED;
        if (status == EFI_SUCCESS) {
            __builtin_memcpy(block, data, 4096);
            *first_lba = edges[QCOM_MACOS_LOG] / scale;
        }
    }
    bs->FreePool(pool);
    return status;
}

/* Both outputs are committed together after the 4 KiB log read. Old UFS
 * images can also place the window at the tail of legacy userdata. */
static inline EFI_STATUS read_boot_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE esp, void *block,
                                       UINT64 *first_lba, struct boot_log_media *media) {
    enum { log_block_bytes = 4096 };
    if (!media) return EFI_INVALID_PARAMETER;
    *media = (struct boot_log_media){
        .automatic = media->automatic, .nvme = media->nvme, .apfs = media->apfs, .stage = "esp"
    };
    if (!bs || !esp || !block || !first_lba || !bs->HandleProtocol ||
        !bs->LocateHandleBuffer || !bs->AllocatePool || !bs->FreePool) return EFI_INVALID_PARAMETER;

    struct boot_log_partition source, userdata = {0};
    if (!boot_log_path(bs, esp, &source) || !boot_log_namespace(&source, media)) return EFI_UNSUPPORTED;
    /* Legacy one-shot and single-ESP images need no Q8B partition GUID
     * or log handle. All native APFS boots need a verified v3 parent. */
    media->valid_esp = 1;
    const int require_disk = media->automatic || media->nvme || media->apfs;
    media->stage = "esp";
    if (!boot_log_equal(source.hd->Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, sizeof(EFI_GUID))) return EFI_UNSUPPORTED;
    EFI_BLOCK_IO_PROTOCOL *esp_io = boot_log_io(bs, &source);
    if (!esp_io) return EFI_UNSUPPORTED;
    const EFI_BLOCK_IO_MEDIA esp_media = *esp_io->Media;
    UINT32 block_size = esp_media.BlockSize;
    media->block_size = block_size;
    if (!boot_log_valid_extent(source.hd, block_size)) return EFI_UNSUPPORTED;
    if (require_disk && esp_media.RemovableMedia) return EFI_UNSUPPORTED;

    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                               NULL, &count, &handles);
    if (EFI_ERROR(status)) return status;
    if (!handles) return EFI_NOT_FOUND;
    if (status == EFI_SUCCESS) {
        if (require_disk)
            status = boot_log_read_disk(bs, &source, esp_io, &esp_media, handles, count,
                                        media, block, first_lba);
        else
            status = boot_log_find_userdata(bs, &source, block_size, handles, count, &userdata);
    }
    bs->FreePool(handles);
    if (status != EFI_SUCCESS) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (require_disk) return EFI_SUCCESS;

    EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, &userdata);
    if (!io || !io->ReadBlocks || io->Media->BlockSize != block_size) return EFI_UNSUPPORTED;
    const UINT64 sectors_per_4k = log_block_bytes / block_size;
    const UINT64 window = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k * sectors_per_4k;
    if (userdata.hd->PartitionSize < window) return EFI_UNSUPPORTED;
    UINT64 relative = userdata.hd->PartitionSize - window;
    UINT64 absolute = userdata.hd->PartitionStart + relative;
    if (absolute % sectors_per_4k) return EFI_UNSUPPORTED;

    UINT32 media_id = io->Media->MediaId;
    void *pool = NULL, *aligned = NULL;
    status = qcom_macos_io_buffer(bs, log_block_bytes, io->Media->IoAlign, &pool, &aligned);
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
