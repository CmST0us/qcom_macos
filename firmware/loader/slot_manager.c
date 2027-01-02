// SPDX-License-Identifier: MIT
#include "slot_manager.h"
#include "slot_extents.h"
#include "slot_payload.h"
#include "../installer/nvme_install.h"

void nvme_digest(const void *src, UINTN bytes, UINT8 out[32]);
void *memcpy(void *dst, const void *src, size_t bytes);
#include "../../board/package/QcomMacosBootHealth.h"

enum { BLOCK = QCOM_MACOS_SLOT_PAGE_BYTES, TRANSFER = 256 * 1024 };
_Static_assert(QCOM_MACOS_SLOT_BYTES % TRANSFER == 0, "whole slot transfers");
_Static_assert(QcomMacosSlotReceiptOffset == 512 && sizeof(struct qcom_macos_health_block) <= QcomMacosSlotReceiptOffset &&
               QcomMacosSlotReceiptOffset + sizeof(struct qcom_macos_slot_receipt) <= BLOCK, "log records");

struct qcom_macos_slot_manager {
    EFI_SYSTEM_TABLE *system;
    EFI_HANDLE esp, parent;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_BLOCK_IO_PROTOCOL *partition, *disk;
    EFI_BLOCK_IO_MEDIA esp_media, media;
    UINT32 nsid;
    void *pool;
    UINT8 *buffer;

    struct qcom_macos_slot_binding binding;
    struct qcom_macos_slot_extents extents;
    struct qcom_macos_slot_extent_work work;
    struct qcom_macos_health_block health;
    struct qcom_macos_slot_receipt ready;
    union {
        struct qcom_macos_slot_page initial[2];
        struct qcom_macos_slots observed;
    };
    struct qcom_macos_slots slots;
};

static int filled(const UINT8 *data, UINTN bytes, UINT8 value) {
    for (UINTN i = 0; i < bytes; ++i)
        if (data[i] != value) return 0;
    return 1;
}

/* SMBIOS 3.x entry point and Type 1 System Information. Bound each formatted
 * record and its double-NUL string set by TableMaximumSize. A duplicate
 * system record or entry point makes the machine identity ambiguous. */
static int machine_identity(EFI_SYSTEM_TABLE *system, UINT8 device[32]) {
    const UINT8 *entry = NULL, *uuid = NULL;
    if (system->NumberOfTableEntries && !system->ConfigurationTable) return 0;
    for (UINTN i = 0; i < system->NumberOfTableEntries; ++i) {
        const EFI_CONFIGURATION_TABLE *table = &system->ConfigurationTable[i];
        if (!guid_eq(&table->VendorGuid, &gEfiSmbios3TableGuid)) continue;
        if (entry || !table->VendorTable) return 0;
        entry = table->VendorTable;
    }
    if (entry) {
        if (!boot_log_equal(entry, "_SM3_", 5) || entry[6] != 24 || entry[7] != 3 || entry[11])
            return 0;
        UINT8 sum = 0;
        for (unsigned i = 0; i < 24; ++i) sum += entry[i];
        UINT32 size;
        UINT64 address;
        __builtin_memcpy(&size, entry + 12, sizeof size);
        __builtin_memcpy(&address, entry + 16, sizeof address);
        if (sum || !address || size > 16 * 1024 * 1024 || address > UINTPTR_MAX - size) return 0;
        const UINT8 *records = (const UINT8 *)(uintptr_t)address;
        UINTN pos = 0;
        for (;;) {
            if (size - pos < 6) return 0;
            UINT8 type = records[pos], length = records[pos + 1];
            if (length < 4 || length > size - pos - 2) return 0;
            if (type == 1) {
                if (uuid || length < 25) return 0;
                uuid = records + pos + 8;
            }
            pos += length;
            while (pos + 1 < size && (records[pos] || records[pos + 1])) ++pos;
            if (pos + 1 >= size) return 0;
            pos += 2;
            if (type == 127) break;
        }
    }
    if (!uuid || filled(uuid, 16, 0) || filled(uuid, 16, 0xff)) {
#ifdef QCOM_MACOS_NVME_EMULATION
        /* ArmVirt without a configured -uuid. */
        uuid = (const UINT8 *)"Q8B-ArmVirt-test";
#else
        return 0;
#endif
    }
    nvme_digest(uuid, 16, device);
    return 1;
}

int qcom_macos_slot_manager_machine_ready(EFI_SYSTEM_TABLE *system) {
    UINT8 digest[32];
    return system && machine_identity(system, digest);
}

static int j3_esp(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle, struct boot_log_partition *part,
                  struct boot_log_media *media) {
    if (!boot_log_path(bs, handle, part) || !boot_log_namespace(part, media) || !media->nvme ||
        part->hd->PartitionNumber != 1 ||
        !boot_log_equal(part->hd->Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, sizeof(EFI_GUID))) return 0;
#ifndef QCOM_MACOS_NVME_EMULATION
    /* boot_log_namespace checks the root UID and the direct/bridge hops.
     * Only ArmVirt may omit the board's vendor wrapper. */
    if (part->path->Type != 1 || part->path->SubType != 4 ||
        !boot_log_equal(part->path + 1, &qcom_macos_nvme_wrapper, sizeof qcom_macos_nvme_wrapper)) return 0;
#endif
    EFI_BLOCK_IO_PROTOCOL *io = boot_log_io(bs, part);
    if (!io || io->Media->RemovableMedia) return 0;
    media->block_size = io->Media->BlockSize;
    UINT32 scale = BLOCK / media->block_size;
    return boot_log_valid_extent(part->hd, media->block_size) &&
           part->hd->PartitionStart == qcom_macos_full[QCOM_MACOS_EFI].first_4k * scale &&
           part->hd->PartitionSize == QCOM_MACOS_SLOT_ESP_BYTES / media->block_size;
}

EFI_STATUS qcom_macos_slot_manager_source(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, EFI_HANDLE *esp) {
    if (!esp) return EFI_INVALID_PARAMETER;
    *esp = NULL;
    if (!system || !system->BootServices || !system->BootServices->HandleProtocol || !image)
        return EFI_INVALID_PARAMETER;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    struct boot_log_partition part;
    struct boot_log_media media = {.automatic = 1};
    if (bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded) ||
        !loaded || !j3_esp(bs, loaded->DeviceHandle, &part, &media)) return EFI_UNSUPPORTED;
    *esp = loaded->DeviceHandle;
    return EFI_SUCCESS;
}

static int same_media(const struct qcom_macos_slot_manager *m) {
    return boot_log_media_status(m->disk->Media, &m->media) == EFI_SUCCESS &&
           boot_log_media_status(m->partition->Media, &m->esp_media) == EFI_SUCCESS &&
           m->disk->Media->ReadOnly == m->media.ReadOnly &&
           m->partition->Media->ReadOnly == m->esp_media.ReadOnly;
}

static int writable(const struct qcom_macos_slot_manager *m) {
    return same_media(m) && !m->media.ReadOnly && !m->esp_media.ReadOnly &&
           m->disk->WriteBlocks && m->disk->FlushBlocks;
}

/* Resolve the exact namespace from this partition. Pin both protocol instances
 * and media generations, even if a replacement has identical GPTs and NSID. */
static int pin_disk(struct qcom_macos_slot_manager *m, const struct boot_log_partition *esp,
                    EFI_HANDLE *handles, UINTN count, const struct boot_log_media *media,
                    struct boot_log_partition *parent) {
    EFI_BOOT_SERVICES *bs = m->system->BootServices;
    for (UINTN i = 0; i < count; ++i) {
        struct boot_log_partition part;
        if (!boot_log_device(bs, handles[i], &part) || part.hd ||
            part.parent_bytes != esp->parent_bytes ||
            !boot_log_equal(part.path, esp->path, esp->parent_bytes)) continue;
        if (parent->handle) return 0;
        *parent = part;
    }
    UINT32 nsid;
    EFI_BLOCK_IO_PROTOCOL *disk = NULL, *partition = boot_log_io(bs, esp);
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    if (!parent->handle || !nvme_j3_namespace(parent, &nsid) || nsid != media->nsid ||
        !partition || partition->Media->BlockSize != media->block_size ||
        bs->HandleProtocol(parent->handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&disk) ||
        !disk || !disk->Media || !disk->ReadBlocks ||
        disk->Media->LogicalPartition || disk->Media->RemovableMedia ||
        disk->Media->BlockSize != media->block_size || disk->Media->LastBlock >= UINT64_MAX / media->block_size ||
        (disk->Media->LastBlock + 1) / ((1 << 20) / media->block_size) > (1ULL << 24) ||
        bs->HandleProtocol(m->esp, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&fs) ||
        !fs || !fs->OpenVolume) return 0;
    if (!m->disk) {
        m->parent = parent->handle;
        m->nsid = nsid;
        m->fs = fs;
        m->partition = partition;
        m->esp_media = *partition->Media;
        m->disk = disk;
        m->media = *disk->Media;
    }
    return disk == m->disk && partition == m->partition && parent->handle == m->parent &&
           fs == m->fs && nsid == m->nsid && same_media(m);
}

/* All raw I/O goes through the same whole-disk handle with no files open on
 * the ESP. Only the preallocated state and payload extents are writable. */
static int read_disk(struct qcom_macos_slot_manager *m, UINT64 offset, UINTN bytes) {
    return same_media(m) && bytes <= TRANSFER &&
           boot_log_disk_read(m->disk, &m->media, offset / m->media.BlockSize,
                              bytes, m->buffer) == EFI_SUCCESS && same_media(m);
}

static UINT64 esp_offset(UINT64 offset) {
    return (UINT64)qcom_macos_full[QCOM_MACOS_EFI].first_4k * BLOCK + offset;
}

static int read_sectors(void *ctx, uint32_t sector, uint32_t count, void *buffer) {
    struct qcom_macos_slot_manager *m = ctx;
    UINTN bytes = (UINTN)count * 512;
    if (!read_disk(m, esp_offset((UINT64)sector * 512), bytes)) return 0;
    __builtin_memcpy(buffer, m->buffer, bytes);
    return 1;
}

static int write_esp(struct qcom_macos_slot_manager *m, UINT64 offset, const void *data, UINTN bytes) {
    if (!writable(m) || !bytes || bytes > TRANSFER || bytes % BLOCK || offset % BLOCK ||
        offset > QCOM_MACOS_SLOT_ESP_BYTES - bytes) return 0;
    __builtin_memcpy(m->buffer, data, bytes);
    return m->disk->WriteBlocks(m->disk, m->media.MediaId, esp_offset(offset) / m->media.BlockSize,
                                bytes, m->buffer) == EFI_SUCCESS && same_media(m);
}

static int flush_disk(struct qcom_macos_slot_manager *m) {
    return writable(m) && m->disk->FlushBlocks(m->disk) == EFI_SUCCESS && same_media(m);
}

/* The shared GPT reader verifies the two headers and entry arrays. Also
 * require the installed NVMe protective MBR and the reserved bytes outside
 * both header CRCs to match the release layout before trusting its ESP. */
static int gpt_padding(struct qcom_macos_slot_manager *m) {
    const UINT32 sector = m->media.BlockSize;
    const UINTN header = sizeof(struct boot_gpt_header);
    UINT8 mbr[512] = {
        [448] = 2, [450] = 0xee, [451] = 0xff, [452] = 0xff, [453] = 0xff,
        [454] = 1, [510] = 0x55, [511] = 0xaa
    };
    UINT32 size = m->media.LastBlock > UINT32_MAX ? UINT32_MAX : (UINT32)m->media.LastBlock;
    __builtin_memcpy(mbr + 458, &size, sizeof size);
    return read_disk(m, 0, 2 * sector) && boot_log_equal(m->buffer, mbr, sizeof mbr) &&
           filled(m->buffer + sizeof mbr, sector - sizeof mbr, 0) &&
           filled(m->buffer + sector + header, sector - header, 0) &&
           read_disk(m, m->media.LastBlock * sector, sector) &&
           filled(m->buffer + header, sector - header, 0);
}

/* The release image identified by qcom_macos_slot_build has this exact 4 KiB
 * SHNGROOT v2 manifest, including its six window hashes and checksum. */
static int system_matches(struct qcom_macos_slot_manager *m) {
    static const UINT8 manifest[32] = {
        0xd9,0x3a,0x00,0xb5,0x89,0xd6,0x4b,0x7e,0x07,0x57,0xaa,0x40,0x28,0x8a,0xaa,0x92,
        0x7a,0x53,0x64,0x38,0x2e,0xc5,0xa0,0xdd,0x08,0xfa,0xa3,0x62,0x9d,0x9a,0x7d,0x8b
    };
    UINT8 digest[32];
    if (!read_disk(m, (UINT64)qcom_macos_full[QCOM_MACOS_SYSTEM].first_4k * BLOCK, BLOCK)) return 0;
#ifdef QCOM_MACOS_NVME_EMULATION
    if (filled(m->buffer, BLOCK, 'S')) return 1;
#endif
    nvme_digest(m->buffer, BLOCK, digest);
    return boot_log_equal(digest, manifest, sizeof digest);
}

static int disk_identity(struct qcom_macos_slot_manager *m, const struct boot_log_partition *parent,
                         struct qcom_macos_slot_binding *binding) {
    /* Do not fingerprint the mutable APFS checkpoint or persist the serial.
     * The namespace path includes the controller hops, NSID and EUI-64. */
    struct {
        UINT64 sectors;
        UINT32 sector, nsid;
        UINT8 path[32], serial[20], container[16], reserved[4];
    } identity = {.sectors = m->media.LastBlock + 1, .sector = m->media.BlockSize, .nsid = m->nsid};
    _Static_assert(sizeof identity == 88, "disk fingerprint layout");
    const UINT64 first = qcom_macos_full[QCOM_MACOS_DATA].first_4k;
    if (!system_matches(m) || binding->log_first_4k <= first ||
        !read_disk(m, first * BLOCK, BLOCK) ||
        !nvme_nxsb_valid(m->buffer, binding->log_first_4k - first)) return 0;
    __builtin_memcpy(identity.container, m->buffer + 72, sizeof identity.container);
    nvme_digest(parent->path, parent->parent_bytes, identity.path);
    UINT16 temperature;
    EFI_STATUS status = nvme_probe_controller(m->system->BootServices, parent, identity.serial, &temperature);
    if (!status) nvme_digest(&identity, sizeof identity, binding->disk);
    nvme_probe_clear(identity.serial, sizeof identity.serial);
    return status == EFI_SUCCESS;
}

/* Rebuild the proof on each QBS1 barrier. boot_log_read_disk checks both
 * GPTs, all visible partitions, and the physical log LBA in one enumeration. */
static int probe(struct qcom_macos_slot_manager *m, struct qcom_macos_slot_binding *binding,
                 struct qcom_macos_slot_extents *extents) {
    EFI_BOOT_SERVICES *bs = m->system->BootServices;
    struct boot_log_partition esp, parent = {0};
    struct boot_log_media media = {.automatic = 1};
    if (!j3_esp(bs, m->esp, &esp, &media) || !machine_identity(m->system, binding->device)) return 0;
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS status = bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid,
                                               NULL, &count, &handles);
    if (!status && (!handles || !pin_disk(m, &esp, handles, count, &media, &parent)))
        status = EFI_UNSUPPORTED;
    if (!status && !m->pool) {
        void *pool = NULL, *aligned = NULL;
        status = qcom_macos_io_buffer(bs, TRANSFER, m->media.IoAlign, &pool, &aligned);
        if (!status) {
            m->pool = pool;
            m->buffer = aligned;
        }
    }
    if (!status)
        status = boot_log_read_disk(bs, &esp, m->partition, &m->esp_media, handles, count,
                                    &media, m->buffer, &binding->log_first_4k);
    if (handles) bs->FreePool(handles);
    if (status || !media.verified || media.last_lba != m->media.LastBlock || !same_media(m)) return 0;

    /* Keep both raw attempt IDs, including fragments with a damaged CRC.
     * boot_slots alone decides whether the two records authorize promotion. */
    __builtin_memcpy(&m->health, m->buffer, sizeof m->health);
    __builtin_memcpy(&m->ready, m->buffer + QcomMacosSlotReceiptOffset, sizeof m->ready);
    __builtin_memcpy(binding->build, qcom_macos_slot_build, sizeof binding->build);
    return gpt_padding(m) && disk_identity(m, &parent, binding) &&
           qcom_macos_slot_extents_probe(read_sectors, m, esp.hd->PartitionSize * media.block_size,
                                  &m->work, extents) && same_media(m);
}

static int bound(void *ctx, const struct qcom_macos_slot_binding *binding) {
    struct qcom_macos_slot_manager *m = ctx;
    struct qcom_macos_slot_binding live = {.installation = m->binding.installation};
    struct qcom_macos_slot_extents extents;
    return boot_log_equal(binding, &m->binding, sizeof *binding) && probe(m, &live, &extents) &&
           boot_log_equal(&live, binding, sizeof live) &&
           boot_log_equal(&extents, &m->extents, sizeof extents);
}

static int read_page(void *ctx, unsigned page, struct qcom_macos_slot_page *out) {
    struct qcom_macos_slot_manager *m = ctx;
    if (page > 1 || !read_disk(m, esp_offset(m->extents.state[page]), BLOCK)) return 0;
    __builtin_memcpy(out, m->buffer, BLOCK);
    return 1;
}

static int write_page(void *ctx, unsigned page, const struct qcom_macos_slot_page *data) {
    struct qcom_macos_slot_manager *m = ctx;
    return page <= 1 && bound(m, &data->state.binding) &&
           write_esp(m, m->extents.state[page], data, BLOCK);
}

static int flush_page(void *ctx, unsigned page) {
    return page <= 1 && flush_disk(ctx);
}

static int verify_slot(void *ctx, unsigned slot, const struct qcom_macos_slot_payload *expected) {
    struct qcom_macos_slot_manager *m = ctx;
    return same_media(m) &&
           qcom_macos_slot_verify(m->system->BootServices, m->fs, slot, expected) == EFI_SUCCESS &&
           same_media(m);
}

static int next_id(struct qcom_macos_slot_manager *m, UINT64 *id) {
    EFI_BOOT_SERVICES *bs = m->system->BootServices;
    if (!bs->GetNextMonotonicCount) return 0;
    /* A counter may start at zero. Keep stable boot IDs and new installation
     * IDs distinct from both observed tickets and the last installation. */
    for (unsigned i = 0; i < 5; ++i) {
        if (bs->GetNextMonotonicCount(id) != EFI_SUCCESS) return 0;
        if (*id && *id != m->health.attempt && *id != m->ready.boot.attempt &&
            *id != m->ready.binding.installation) return 1;
    }
    return 0;
}

enum comparison { UNREADABLE, DIFFERENT, IDENTICAL };

static enum comparison compare_payload(struct qcom_macos_slot_manager *m, unsigned slot, const UINT8 *data) {
    for (UINTN offset = 0; offset < QCOM_MACOS_SLOT_BYTES; offset += TRANSFER) {
        if (!read_disk(m, esp_offset(m->extents.payload[slot] + offset), TRANSFER)) return UNREADABLE;
        if (data ? !boot_log_equal(m->buffer, data + offset, TRANSFER) :
                   !filled(m->buffer, TRANSFER, 0)) return DIFFERENT;
    }
    return IDENTICAL;
}

static int pages_unchanged(struct qcom_macos_slot_manager *m) {
    for (unsigned i = 0; i < 2; ++i) {
        if (!read_disk(m, esp_offset(m->extents.state[i]), BLOCK) ||
            !boot_log_equal(m->buffer, &m->initial[i], BLOCK)) return 0;
    }
    return 1;
}

/* Only a completely blank pair can acquire a new ID. On 512-byte media
 * all seed fields fit in sector zero, while the CRC lives in sector seven.
 * A torn first write can be completed only with that exact original ID,
 * the canonical seed body, a blank peer and all of B still unused. */
static int complete_seed(struct qcom_macos_slot_manager *m, const struct qcom_macos_slot_io *io,
                         int blank_first, int valid) {
    struct qcom_macos_slot_page *pages = m->initial;
    if (!blank_first && !valid) {
        if (m->media.BlockSize != 512 || pages[0].crc) return 0;
        m->binding.installation = pages[0].state.binding.installation;
    }
    if (!writable(m)) return valid;
    enum comparison unused = compare_payload(m, QCOM_MACOS_SLOT_B, NULL);
    if (unused == UNREADABLE) return 0;
    /* A valid single copy with an occupied B is an existing degraded
     * installation. Keep it intact even if the other page was zeroed. */
    if (unused == DIFFERENT) return valid;
    struct qcom_macos_slot_payload stable;
    struct qcom_macos_slot_page *seed = &m->slots.scratch;
    if (qcom_macos_slot_read(m->system->BootServices, m->fs, QCOM_MACOS_SLOT_A, &stable) != EFI_SUCCESS ||
        (blank_first && !next_id(m, &m->binding.installation)) ||
        !qcom_macos_slots_seed(seed, &m->binding, QCOM_MACOS_SLOT_A, &stable)) return 0;
    if (!blank_first && !boot_log_equal(&pages[0], seed, offsetof(struct qcom_macos_slot_page, crc)))
        return 0;

    /* Recheck both snapshots immediately before each write. Preserve any
     * surviving first sector until a complete peer has reached the disk. */
    unsigned first = blank_first ? 0 : 1;
    for (unsigned step = 0; step < 2; ++step) {
        unsigned page = first ^ step;
        if (boot_log_equal(&pages[page], seed, BLOCK)) continue;
        if (!bound(m, &m->binding) || !pages_unchanged(m) ||
            !write_esp(m, m->extents.state[page], seed, BLOCK) || !flush_disk(m)) return 0;
        pages[page] = *seed;
        if (!pages_unchanged(m)) return 0;
    }
    return qcom_macos_slots_open(&m->slots, io, &m->binding) && !m->slots.degraded;
}

static EFI_STATUS open_pages(struct qcom_macos_slot_manager *m, int allow_seed) {
    const struct qcom_macos_slot_io io = {
        .ctx = m, .read = read_page, .write = write_page, .flush = flush_page,
        .bound = bound, .verify = verify_slot
    };
    int blank[2], valid = 0;
    for (unsigned i = 0; i < 2; ++i) {
        struct qcom_macos_slot_page *page = &m->initial[i];
        if (!read_page(m, i, page)) return EFI_DEVICE_ERROR;
        blank[i] = filled((const UINT8 *)page, BLOCK, 0);
        if (page->crc == qcom_macos_health_crc(page, offsetof(struct qcom_macos_slot_page, crc))) {
            m->binding.installation = page->state.binding.installation;
            ++valid;
        }
    }
    if (valid) {
        if (!qcom_macos_slots_open(&m->slots, &io, &m->binding)) return EFI_DEVICE_ERROR;
        /* Only a generation-one A seed with a blank peer can still be in
         * initial publication. Leave every later decision to boot_slots. */
        if (!allow_seed || !blank[1] || m->slots.state.generation != 1 ||
            m->slots.state.stable != QCOM_MACOS_SLOT_A) return EFI_SUCCESS;
    } else if (!allow_seed) {
        return blank[0] && blank[1] ? EFI_NOT_FOUND : EFI_DEVICE_ERROR;
    }
    if (!blank[1] || !complete_seed(m, &io, blank[0], valid)) return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

static EFI_STATUS open_manager(EFI_SYSTEM_TABLE *system, EFI_HANDLE esp,
                               struct qcom_macos_slot_manager **out, int allow_seed) {
    if (!out) return EFI_INVALID_PARAMETER;
    *out = NULL;
    if (!system || !esp || !system->BootServices) return EFI_INVALID_PARAMETER;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!bs->AllocatePool || !bs->FreePool || !bs->HandleProtocol ||
        !bs->LocateHandleBuffer || !bs->CalculateCrc32) return EFI_UNSUPPORTED;
    struct qcom_macos_slot_manager *m = NULL;
    EFI_STATUS status = bs->AllocatePool(EfiLoaderData, sizeof *m, (void **)&m);
    if (status) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (!m) return EFI_OUT_OF_RESOURCES;
    __builtin_memset(m, 0, sizeof *m);
    m->system = system;
    m->esp = esp;
    if (!probe(m, &m->binding, &m->extents)) status = EFI_UNSUPPORTED;
    else status = open_pages(m, allow_seed);
    if (status) qcom_macos_slot_manager_close(m);
    else *out = m;
    return status;
}

EFI_STATUS qcom_macos_slot_manager_open(EFI_SYSTEM_TABLE *system, EFI_HANDLE esp,
                                 struct qcom_macos_slot_manager **out) {
    return open_manager(system, esp, out, 1);
}

EFI_STATUS qcom_macos_slot_manager_open_existing(EFI_SYSTEM_TABLE *system, EFI_HANDLE esp,
                                          struct qcom_macos_slot_manager **out) {
    return open_manager(system, esp, out, 0);
}

static int current_state(struct qcom_macos_slot_manager *m) {
    const struct qcom_macos_slots *opened = &m->slots;
    struct qcom_macos_slots *observed = &m->observed;
    return qcom_macos_slots_open(observed, &opened->io, &m->binding) &&
           observed->current == opened->current && observed->degraded == opened->degraded &&
           boot_log_equal(&observed->state, &opened->state, sizeof opened->state);
}

const struct qcom_macos_slot_extents *qcom_macos_slot_manager_extents(const struct qcom_macos_slot_manager *m) {
    return &m->extents;
}

static EFI_STATUS check_payloads(struct qcom_macos_slot_manager *m, int include_retained) {
    if (!m) return EFI_INVALID_PARAMETER;
    if (!m->slots.opened) return EFI_NOT_READY;
    const struct qcom_macos_slot_state *state = &m->slots.state;
    const unsigned other = 1 - state->stable;
    if (!current_state(m) || !verify_slot(m, state->stable, &state->payload[state->stable]) ||
        ((include_retained || state->candidate == other) && state->payload[other].release &&
         !verify_slot(m, other, &state->payload[other])) ||
        !current_state(m)) return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_manager_check(struct qcom_macos_slot_manager *m) {
    return check_payloads(m, 1);
}

struct qcom_macos_slots *qcom_macos_slot_manager_slots(struct qcom_macos_slot_manager *m) {
    return m ? &m->slots : NULL;
}

void qcom_macos_slot_manager_close(struct qcom_macos_slot_manager *m) {
    if (!m) return;
    EFI_BOOT_SERVICES *bs = m->system->BootServices;
    if (m->pool) bs->FreePool(m->pool);
    bs->FreePool(m);
}

EFI_STATUS qcom_macos_slot_manager_write(void *ctx, unsigned slot, const void *data, UINTN bytes,
                                  const struct qcom_macos_slot_payload *payload) {
    struct qcom_macos_slot_manager *m = ctx;
    if (!m || slot > QCOM_MACOS_SLOT_B || !data || bytes != QCOM_MACOS_SLOT_BYTES || !payload)
        return EFI_INVALID_PARAMETER;
    const struct qcom_macos_slot_state *state = &m->slots.state;
    if (!m->slots.opened || state->candidate != QCOM_MACOS_SLOT_NONE || state->stable != 1 - slot ||
        state->generation > UINT64_MAX - (QCOM_MACOS_SLOT_TRIALS + 2)) return EFI_NOT_READY;
    struct qcom_macos_slot_payload actual;
    const struct qcom_macos_slot_payload *stable = &state->payload[state->stable];
    if (qcom_macos_slot_inspect(data, bytes, &actual) != EFI_SUCCESS ||
        !boot_log_equal(&actual, payload, sizeof actual) || actual.release == stable->release ||
        boot_log_equal(actual.sha256, stable->sha256, sizeof actual.sha256)) return EFI_INVALID_PARAMETER;

    /* A failed previous update may already have partially replaced the
     * inactive payload. Validate the retained stable slot before retrying. */
    if (!writable(m) || check_payloads(m, 0)) return EFI_DEVICE_ERROR;
    m->slots.opened = 0;
    for (UINTN offset = 0; offset < bytes; offset += TRANSFER) {
        if (!write_esp(m, m->extents.payload[slot] + offset,
                       (const UINT8 *)data + offset, TRANSFER)) return EFI_DEVICE_ERROR;
    }
    if (!flush_disk(m) || compare_payload(m, slot, data) != IDENTICAL || !bound(m, &m->binding))
        return EFI_DEVICE_ERROR;
    m->slots.opened = 1;
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_manager_boot(struct qcom_macos_slot_manager *m, EFI_HANDLE image, int force_stable) {
    if (!m || !image) return EFI_INVALID_PARAMETER;
    EFI_HANDLE esp = NULL;
    if (qcom_macos_slot_manager_source(m->system, image, &esp) || esp != m->esp) return EFI_UNSUPPORTED;
    const struct qcom_macos_slot_ack ack = {.health = &m->health, .ready = &m->ready};
    struct qcom_macos_slot_choice choice;
    if (!qcom_macos_slots_select(&m->slots, &ack, force_stable, &choice)) return EFI_DEVICE_ERROR;
    m->slots.opened = 0;
    UINT64 attempt = choice.attempt;
    if (!attempt && !next_id(m, &attempt)) return EFI_DEVICE_ERROR;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out = m->system->ConOut;
    if (out && out->OutputString) {
        out->OutputString(out, choice.slot == QCOM_MACOS_SLOT_A ? u"QcomMacosSlotStart: boot A" : u"QcomMacosSlotStart: boot B");
        out->OutputString(out, choice.attempt ? u" trial\r\n" : u" stable\r\n");
    }
    EFI_STATUS status = qcom_macos_slot_boot(m->system, image, m->fs, &m->binding, &choice, m->nsid, attempt);
    return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
}
