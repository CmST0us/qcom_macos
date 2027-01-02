/* Offline installer and boot-area repair. The source is always the file
 * system that loaded Recovery. Paths and target ranges are computed locally. */
#include "transaction.h"
#include "runtime.h"
#include "slot_media.h"

#define TRY(call) do { EFI_STATUS code_ = (call); if (code_) return code_; } while (0)
#define REQUIRE(condition) do { if (!(condition)) return EFI_INVALID_PARAMETER; } while (0)

enum { SYSTEM_PARTS = (QCOM_MACOS_ROOT_BLOCKS - 1) / NVME_PLAN_CHUNK_BLOCKS + 1,
       BOOT_PARTS = 64, PARTS_PER_FILE = 128, FULL_MEDIA = 1, BOARD_MEDIA = 2 };

/* On-disk metadata, little endian, matching scripts/lib/recovery_media.py.
 * Digest tables describe bytes only. There are no externally supplied disk
 * addresses except relative 4 KiB ranges inside the blank Data partition. */
struct media_header {
    UINT8 magic[8];
    UINT32 layout, flags;
    UINT64 system_bytes, boot_bytes, data_blocks;
    UINT32 count, data_bytes;
    UINT8 system_index[32], boot_index[32], data_index[32], checksum[32];
};
struct data_extent {
    UINT64 start;
    UINT32 bytes, reserved;
    UINT8 sha[32];
};
_Static_assert(sizeof(struct media_header) == 176, "Recovery media header");
_Static_assert(sizeof(struct data_extent) == 48, "Recovery extent");
_Static_assert(NVME_CHUNK * PARTS_PER_FILE == 1U << 30, "1 GiB files");

static struct recovery_gpt gpt;
static struct qcom_macos_recovery_transaction transaction;
static UINT8 saved_nxsb[NVME_PLAN_BLOCK];
static struct media_header manifest;
static UINT8 system_index[SYSTEM_PARTS][32], boot_index[BOOT_PARTS][32];
static struct data_extent extents[NVME_PART_MAX];
#ifndef QCOM_MACOS_RECOVERY_RESET
static UINT64 changed;
#endif
static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *console;

static void show_number(UINT64 value) {
    CHAR16 digits[21];
    UINTN pos = 20;
    digits[pos] = 0;
    do {
        digits[--pos] = '0' + value % 10;
        value /= 10;
    } while (value);
    console->OutputString(console, digits + pos);
}

static EFI_STATUS source_open(EFI_BOOT_SERVICES *bs, EFI_HANDLE image,
                              EFI_HANDLE target, EFI_FILE_PROTOCOL **folder) {
    EFI_LOADED_IMAGE_PROTOCOL *loader = NULL;
    TRY(bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loader));
    REQUIRE(loader && loader->DeviceHandle);
    if (target) {
        struct boot_log_partition source, dest;
        REQUIRE(boot_log_device(bs, loader->DeviceHandle, &source) && boot_log_device(bs, target, &dest));
        if (source.parent_bytes == dest.parent_bytes && boot_log_equal(source.path, dest.path, dest.parent_bytes))
            return EFI_UNSUPPORTED;
    }
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    TRY(bs->HandleProtocol(loader->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&fs));
    REQUIRE(fs && fs->OpenVolume);
    TRY(fs->OpenVolume(fs, &root));
    EFI_STATUS status = root->Open(root, folder, u"Q8B", EFI_FILE_MODE_READ, 0);
    root->Close(root);
    return status;
}

static EFI_STATUS source_file(EFI_FILE_PROTOCOL *folder, CHAR16 *name, UINT64 bytes, EFI_FILE_PROTOCOL **out) {
    EFI_FILE_PROTOCOL *file = NULL;
    TRY(folder->Open(folder, &file, name, EFI_FILE_MODE_READ, 0));
    union { EFI_FILE_INFO info; UINT8 space[256]; } details;
    UINTN size = sizeof(details);
    EFI_STATUS status = file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &size, &details);
    if (status || size < offsetof(EFI_FILE_INFO, FileName) || size > sizeof(details) ||
        (details.info.Attribute & EFI_FILE_DIRECTORY) || details.info.FileSize != bytes) {
        file->Close(file);
        return status ? status : EFI_INVALID_PARAMETER;
    }
    *out = file;
    return EFI_SUCCESS;
}

static EFI_STATUS exact(EFI_FILE_PROTOCOL *file, void *buffer, UINTN bytes) {
    UINTN size = bytes;
    TRY(file->Read(file, &size, buffer));
    return size == bytes ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static EFI_STATUS read_table(EFI_FILE_PROTOCOL *dir, CHAR16 *name, void *buffer, UINTN size,
                             const UINT8 *digest) {
    EFI_FILE_PROTOCOL *file = NULL;
    TRY(source_file(dir, name, size, &file));
    EFI_STATUS status = exact(file, buffer, size);
    file->Close(file);
    if (!status && digest && !recovery_digest_is(buffer, size, digest)) return EFI_DEVICE_ERROR;
    return status;
}

#ifndef QCOM_MACOS_RECOVERY_RESET
static int slot_media(const struct media_header *m) {
    return boot_log_equal(m->magic, "Q8BMED02", 8);
}

static int universal_media(const struct media_header *m) {
    return boot_log_equal(m->magic, "Q8BMED03", 8);
}

static EFI_STATUS header(EFI_FILE_PROTOCOL *dir, struct media_header *m) {
    TRY(read_table(dir, u"MEDIA.BIN", m, sizeof(*m), NULL));
    REQUIRE(m->layout == 3);
    if (slot_media(m)) {
        /* MED02 seals the original prefix plus the hash of SLOTS.IDX.
         * A missing, replaced or truncated index must fail before selection. */
        struct media_header sealed = *m;
        REQUIRE(recovery_slot_index_digest(dir, m->boot_index, sealed.checksum));
        REQUIRE(recovery_digest_is(&sealed, sizeof(sealed), m->checksum));
    } else {
        REQUIRE((boot_log_equal(m->magic, "Q8BMED01", 8) || universal_media(m)) &&
                recovery_digest_is(m, offsetof(struct media_header, checksum), m->checksum));
    }
    REQUIRE(m->system_bytes == (UINT64)QCOM_MACOS_ROOT_BLOCKS * NVME_PLAN_BLOCK &&
            m->boot_bytes == (UINT64)qcom_macos_full[QCOM_MACOS_EFI].blocks_4k * NVME_PLAN_BLOCK &&
            m->boot_bytes == BOOT_PARTS * NVME_CHUNK);
#ifndef QCOM_MACOS_NVME_EMULATION
    /* Release identity: SHA-256 of the 8 MiB digest table for the pinned
     * SHNGROOT. Check-only media intentionally omit the large payload. */
    static const UINT8 expected[32] = QCOM_MACOS_RECOVERY_SYSTEM_INDEX;
    REQUIRE(boot_log_equal(m->system_index, expected, 32));
#endif
    if (m->flags == FULL_MEDIA) {
        REQUIRE(!universal_media(m));
        REQUIRE(m->data_blocks && m->data_blocks <= UINT32_MAX && m->count >= 2 &&
                m->count <= NVME_PART_MAX && m->data_bytes >= 2 * NVME_PLAN_BLOCK);
    } else {
        REQUIRE((!m->flags || m->flags == BOARD_MEDIA) && !m->data_blocks && !m->count && !m->data_bytes);
    }
    return EFI_SUCCESS;
}
#endif

static UINT64 transaction_lba(const struct qcom_macos_recovery_disk *disk) {
    return QCOM_MACOS_RECOVERY_TXN_BLOCK * (NVME_PLAN_BLOCK / disk->sector);
}

static EFI_STATUS resume_job(const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io,
                             int remember) {
    TRY(io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0));
    const struct qcom_macos_recovery_transaction *job = (const void *)io->readback;
    REQUIRE(recovery_ready(job, disk, io->identity, &gpt, manifest.system_index, manifest.boot_index));
#ifdef QCOM_MACOS_RECOVERY_RESET
    /* Reset cannot publish GPTs. Unlike a full install, it has no valid
     * intermediate state with a replaced primary or backup. */
    REQUIRE(boot_log_equal(job->primary, io->identity->primary, 32) &&
            boot_log_equal(job->backup, io->identity->backup, 32));
#endif
    if (remember) __builtin_memcpy(&transaction, job, sizeof(transaction));
    else REQUIRE(boot_log_equal(&transaction, job, sizeof(transaction)));
    TRY(io->transfer(gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK, io->readback, 0));
    REQUIRE(nvme_nxsb_valid(io->readback, disk->data_blocks) &&
            recovery_digest_is(io->readback, NVME_PLAN_BLOCK, transaction.nxsb));
    if (remember) __builtin_memcpy(saved_nxsb, io->readback, NVME_PLAN_BLOCK);
    return EFI_SUCCESS;
}

#ifndef QCOM_MACOS_RECOVERY_RESET
int recovery_has_files(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, struct qcom_macos_recovery_disk *disk,
                       const struct recovery_io *io) {
    EFI_BOOT_SERVICES *bs = system->BootServices;
    EFI_FILE_PROTOCOL *dir = NULL;
    if (!disk || source_open(bs, image, io->target, &dir)) return 0;
    EFI_STATUS status = header(dir, &manifest);
    disk->slot_media = !status && slot_media(&manifest);
    if (!status && disk->ufs && !universal_media(&manifest)) {
        dir->Close(dir);
        return QCOM_MACOS_MEDIA_INCOMPATIBLE;
    }
    if (disk->slot_media && recovery_boot_preflight(system, io, dir, manifest.boot_index, 1)) {
        dir->Close(dir);
        return QCOM_MACOS_MEDIA_INCOMPATIBLE;
    }
    if (!status && !disk->ufs) recovery_probe_slots(system, disk, io, dir, manifest.boot_index);
    dir->Close(dir);
    if (status) return QCOM_MACOS_MEDIA_INVALID;
    if (manifest.flags == BOARD_MEDIA && recovery_known_controller(io->identity)) {
        if (recovery_gpt_build(bs, disk, &gpt)) return 0;
        return resume_job(disk, io, 1) ? 3 : 4;
    }
    return manifest.flags == FULL_MEDIA && manifest.data_blocks == disk->data_blocks ? 1 : 2;
}
#endif

static EFI_STATUS check_gpt(const struct recovery_io *io) {
    TRY(io->transfer(0, gpt.primary_bytes, io->readback, 0));
    if (!boot_log_equal(gpt.primary, io->readback, gpt.primary_bytes)) return EFI_DEVICE_ERROR;
    TRY(io->transfer(gpt.backup_lba, gpt.backup_bytes, io->readback, 0));
    return boot_log_equal(gpt.backup, io->readback, gpt.backup_bytes) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static EFI_STATUS check_data(const struct recovery_io *io, UINT64 blocks, int save) {
    TRY(io->transfer(gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK, io->readback, 0));
    REQUIRE(nvme_nxsb_valid(io->readback, blocks));
    if (save) __builtin_memcpy(saved_nxsb, io->readback, NVME_PLAN_BLOCK);
    else if (!boot_log_equal(saved_nxsb, io->readback, NVME_PLAN_BLOCK)) return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

int recovery_installed(EFI_BOOT_SERVICES *bs, const struct qcom_macos_recovery_disk *disk,
                       const struct recovery_io *io) {
    return !recovery_gpt_build(bs, disk, &gpt) && !check_gpt(io) && !check_data(io, disk->data_blocks, 1);
}

static EFI_STATUS write_verified(const struct recovery_io *io, UINT64 lba, UINT32 bytes) {
    TRY(recovery_write_verified(io, lba, bytes, io->buffer));
#ifndef QCOM_MACOS_RECOVERY_RESET
    changed += bytes;
#endif
    return EFI_SUCCESS;
}

static EFI_STATUS write_checked(const struct recovery_io *io, UINT64 lba, UINT32 bytes) {
    TRY(io->transfer(lba, bytes, io->readback, 0));
    if (boot_log_equal(io->buffer, io->readback, bytes)) return EFI_SUCCESS;
    return write_verified(io, lba, bytes);
}

enum operation { CHECK_LENGTHS, VERIFY_SOURCE, VERIFY_SHARED, COMPARE_TARGET, APPLY };

/* A/B updates change the two payloads and two QBS1 pages. All other
 * bytes, including the two manager copies and the USB rescue files, must
 * match the checked source. The manager validated every FAT extent before
 * supplying these offsets; the caller reopens and rechecks the live state. */
static EFI_STATUS compare_shared(const struct recovery_io *io, const struct qcom_macos_slot_extents *slots,
                                 UINT64 lba, UINT64 offset, UINT32 size) {
    TRY(io->transfer(lba, size, io->readback, 0));
    for (UINT32 pos = 0; pos < size; pos += NVME_PLAN_BLOCK) {
        UINT64 at = offset + pos;
        if (at == slots->state[0] || at == slots->state[1] ||
            (at >= slots->payload[0] && at - slots->payload[0] < QCOM_MACOS_SLOT_BYTES) ||
            (at >= slots->payload[1] && at - slots->payload[1] < QCOM_MACOS_SLOT_BYTES)) continue;
        if (!boot_log_equal(io->buffer + pos, io->readback + pos, NVME_PLAN_BLOCK))
            return EFI_DEVICE_ERROR;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS skip_part(EFI_FILE_PROTOCOL *file, UINT32 size) {
    UINT64 position;
    TRY(file->GetPosition(file, &position));
    return file->SetPosition(file, position + size);
}

static EFI_STATUS image_part(const struct recovery_io *io, EFI_FILE_PROTOCOL *file,
                             UINT64 lba, UINT32 size, const UINT8 *digest, enum operation op) {
#if defined(QCOM_MACOS_NVME_EMULATION) && defined(QCOM_MACOS_RECOVERY_ZERO_FIXTURE)
    /* Only the sparse QEMU fixture has known holes on both devices. */
    static const UINT8 zero_chunk[32] = {
        0x2d,0xae,0xb1,0xf3,0x60,0x95,0xb4,0x4b,0x31,0x84,0x10,0xb3,0xf4,0xe8,0xb5,0xd9,
        0x89,0xdc,0xc7,0xbb,0x02,0x3d,0x14,0x26,0xc4,0x92,0xda,0xb0,0xa3,0x05,0x3e,0x74
    };
    if (op != VERIFY_SHARED && size == NVME_CHUNK && boot_log_equal(zero_chunk, digest, sizeof(zero_chunk))) {
        return file ? skip_part(file, size) : EFI_SUCCESS;
    }
#endif
    if (op == COMPARE_TARGET) {
        TRY(io->transfer(lba, size, io->readback, 0));
        return recovery_digest_is(io->readback, size, digest) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
    }
    if (op == APPLY) {
        // Use the pinned digest as the resume point, including after a power
        // loss. A matching extent needs neither a USB read nor an SSD write.
        TRY(io->transfer(lba, size, io->readback, 0));
        if (recovery_digest_is(io->readback, size, digest)) return skip_part(file, size);
    }
    TRY(exact(file, io->buffer, size));
    if (!recovery_digest_is(io->buffer, size, digest)) return EFI_DEVICE_ERROR;
    return op == APPLY ? write_verified(io, lba, size) : EFI_SUCCESS;
}

static EFI_STATUS image_range(const struct recovery_io *io, EFI_FILE_PROTOCOL *dir, const struct qcom_macos_recovery_disk *disk,
                              unsigned slot, enum operation op) {
    const UINT32 sector = disk->sector;
    const int boot = slot == QCOM_MACOS_EFI;
    if (op == VERIFY_SHARED) REQUIRE(boot && disk->active_release);
    UINT64 remaining = boot ? manifest.boot_bytes : manifest.system_bytes;
    UINT64 lba = gpt.edges[slot];
    const UINT8 (*index)[32] = boot ? boot_index : system_index;
    for (unsigned i = 0; remaining; i++) {
        const UINT32 limit = NVME_CHUNK * PARTS_PER_FILE;
        UINT32 bytes = remaining > limit ? limit : (UINT32)remaining;
        if (!boot && op != CHECK_LENGTHS) {
            console->OutputString(console, u"\rSystem file ");
            show_number(i + 1);
            console->OutputString(console, u" / ");
            show_number((manifest.system_bytes + limit - 1) / limit);
        }
        EFI_FILE_PROTOCOL *file = NULL;
        if (op != COMPARE_TARGET) {
            CHAR16 name[] = u"SYSTEM00.BIN";
            name[6] = u"0123456789ABCDEF"[i >> 4];
            name[7] = u"0123456789ABCDEF"[i & 15];
            TRY(source_file(dir, boot ? u"BOOT.IMG" : name, bytes, &file));
            if (op == CHECK_LENGTHS) {
                TRY(file->Close(file));
                remaining -= bytes;
                continue;
            }
        }
        EFI_STATUS result = EFI_SUCCESS;
        while (bytes) {
            UINT32 size = bytes > NVME_CHUNK ? NVME_CHUNK : bytes;
            result = image_part(io, file, lba, size, *index++, op);
            if (!result && op == VERIFY_SHARED)
                result = compare_shared(io, &disk->slots, lba, manifest.boot_bytes - remaining, size);
            if (result) break;
            bytes -= size;
            remaining -= size;
            lba += size / sector;
        }
        if (file) file->Close(file);
        if (result) return result;
    }
    console->OutputString(console, u"\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS validate_extents(EFI_FILE_PROTOCOL *dir) {
    TRY(read_table(dir, u"DATA.IDX", extents, manifest.count * sizeof(*extents), manifest.data_index));
    UINT64 next = 0, bytes = 0;
    for (UINTN i = 0; i < manifest.count; ++i) {
        const struct data_extent *item = extents + i;
        REQUIRE(!item->reserved && item->bytes && item->bytes <= NVME_CHUNK && !(item->bytes % NVME_PLAN_BLOCK));
        const UINT64 length = item->bytes / NVME_PLAN_BLOCK;
        REQUIRE(item->start >= next && item->start < manifest.data_blocks &&
                length <= manifest.data_blocks - item->start);
        next = item->start + length;
        bytes += item->bytes;
    }
    REQUIRE(bytes == manifest.data_bytes && !extents[0].start && extents[0].bytes == NVME_PLAN_BLOCK);
    return EFI_SUCCESS;
}

static EFI_STATUS data_pass(const struct recovery_io *io, EFI_FILE_PROTOCOL *file,
                            UINT32 sector, enum operation op) {
    UINT8 *buffer = io->buffer;
    for (UINTN i = 0; i < manifest.count; ++i) {
        const struct data_extent *item = extents + i;
        TRY(exact(file, buffer, item->bytes));
        REQUIRE(recovery_digest_is(buffer, item->bytes, item->sha));
        if (!i) {
            REQUIRE(nvme_nxsb_valid(buffer, manifest.data_blocks));
            __builtin_memcpy(saved_nxsb, buffer, NVME_PLAN_BLOCK);
            continue;
        }
        if (op == APPLY) {
            const UINT64 lba = gpt.edges[QCOM_MACOS_DATA] + item->start * (NVME_PLAN_BLOCK / sector);
            TRY(write_checked(io, lba, item->bytes));
        }
    }
    if (op == APPLY) {
        __builtin_memcpy(buffer, saved_nxsb, NVME_PLAN_BLOCK);
        TRY(write_checked(io, gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK));
    }
    return EFI_SUCCESS;
}

static EFI_STATUS blank_data(const struct recovery_io *io, EFI_FILE_PROTOCOL *dir,
                             UINT32 sector, enum operation op) {
    EFI_FILE_PROTOCOL *file = NULL;
    TRY(source_file(dir, u"DATA.BIN", manifest.data_bytes, &file));
    EFI_STATUS status = data_pass(io, file, sector, op);
    file->Close(file);
    return status;
}

/* Publish the job before invalidating the old filesystem signature. A
 * stale NXSB would cause APFS to claim the media before newfs_apfs runs.
 * Only the first 4 KiB of Data belongs to this firmware operation. */
static EFI_STATUS prepare_data(const struct recovery_io *io, const struct qcom_macos_recovery_disk *disk,
                               UINT64 attempt) {
    recovery_prepare(&transaction, disk, io->identity, attempt, manifest.system_index, manifest.boot_index);
    __builtin_memcpy(io->buffer, &transaction, sizeof(transaction));
    TRY(write_checked(io, transaction_lba(disk), sizeof(transaction)));
    __builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK);
    TRY(write_checked(io, gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK));
    TRY(io->revalidate(disk));
#ifdef QCOM_MACOS_RECOVERY_RESET
    console->OutputString(console, u"\r\nRecovery: creating APFS on the boot disk.\r\n");
    if (disk->ufs) return recovery_runtime_boot_ufs(attempt);
#else
    console->OutputString(console, u"\r\nRecovery: creating APFS on this board. Keep the USB disk attached.\r\n"
                                   u"After restart, choose Finish to publish the boot files.\r\n");
    if (disk->ufs) return recovery_runtime_boot_ufs(attempt);
#endif
    return recovery_runtime_boot(disk->nsid, attempt);
}

#ifdef QCOM_MACOS_RECOVERY_RESET
/* The installed-disk utility never publishes a boot image or GPT. Both
 * the executable and its inputs are already in RAM before the first write.
 * Use the embedded bundle identity in place of the external boot index so a
 * READY record cannot cross between a reset and an offline installation. */
extern const UINT8 qcom_macos_lab_start[], qcom_macos_lab_end[];

/* QBS1 binds the APFS container UUID. A reset cannot change the ESP, so a
 * bound installation needs the external installer to provision fresh slots. */
static EFI_STATUS check_reset_esp(EFI_BOOT_SERVICES *bs, EFI_HANDLE handle) {
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    TRY(bs->HandleProtocol(handle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&fs));
    REQUIRE(fs && fs->OpenVolume);
    EFI_FILE_PROTOCOL *root = NULL;
    TRY(fs->OpenVolume(fs, &root));
    static CHAR16 *const paths[] = {
        u"\\EFI\\Q8B\\STATE0.BIN", u"\\EFI\\Q8B\\STATE1.BIN",
        u"\\EFI\\Q8B\\SLOT0.BIN", u"\\EFI\\Q8B\\SLOT1.BIN"
    };
    EFI_STATUS status = EFI_SUCCESS;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        EFI_FILE_PROTOCOL *file = NULL;
        EFI_STATUS found = root->Open(root, &file, paths[i], EFI_FILE_MODE_READ, 0);
        if (found == EFI_NOT_FOUND) continue;
        if (!found) file->Close(file);
        status = found ? found : EFI_UNSUPPORTED;
        break;
    }
    EFI_STATUS close = root->Close(root);
    return status ? status : close;
}

static EFI_STATUS reset_source(EFI_BOOT_SERVICES *bs, EFI_HANDLE image,
                               const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    TRY(bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded));
    struct boot_log_partition esp, whole;
    REQUIRE(loaded && recovery_known_controller(io->identity) &&
            boot_log_path(bs, loaded->DeviceHandle, &esp) && boot_log_device(bs, io->target, &whole) &&
            !whole.hd && whole.parent_bytes == esp.parent_bytes && boot_log_same_parent(whole.path, &esp));
    TRY(check_reset_esp(bs, loaded->DeviceHandle));
    TRY(recovery_gpt_build(bs, disk, &gpt));
    TRY(check_gpt(io));
    REQUIRE(boot_log_valid_extent(esp.hd, disk->sector) &&
            esp.hd->PartitionNumber == 1 && esp.hd->PartitionStart == gpt.edges[QCOM_MACOS_EFI] &&
            esp.hd->PartitionSize == gpt.edges[QCOM_MACOS_SYSTEM] - gpt.edges[QCOM_MACOS_EFI] &&
            boot_log_equal(esp.hd->Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, sizeof(EFI_GUID)));
    UINTN bytes = (UINTN)qcom_macos_lab_end - (UINTN)qcom_macos_lab_start;
    REQUIRE(bytes > sizeof(system_index));
    __builtin_memcpy(system_index, qcom_macos_lab_start, sizeof(system_index));
    nvme_digest(system_index, sizeof(system_index), manifest.system_index);
#ifndef QCOM_MACOS_NVME_EMULATION
    static const UINT8 expected[32] = QCOM_MACOS_RECOVERY_SYSTEM_INDEX;
    REQUIRE(boot_log_equal(manifest.system_index, expected, 32));
#endif
    manifest.system_bytes = (UINT64)QCOM_MACOS_ROOT_BLOCKS * NVME_PLAN_BLOCK;
    nvme_digest(qcom_macos_lab_start, bytes, manifest.boot_index);
    return EFI_SUCCESS;
}

int recovery_reset_probe(EFI_BOOT_SERVICES *bs, EFI_HANDLE image, const struct qcom_macos_recovery_disk *disk,
                         const struct recovery_io *io) {
    if (reset_source(bs, image, disk, io) ||
        io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0))
        return QCOM_MACOS_RESET_BLOCKED;
    const struct qcom_macos_recovery_transaction *job = (const void *)io->readback;
    if (job->phase == QCOM_MACOS_RECOVERY_READY)
        return resume_job(disk, io, 1) ? QCOM_MACOS_RESET_BLOCKED : QCOM_MACOS_RESET_READY;
    if (job->phase == QCOM_MACOS_RECOVERY_PREPARED && job->attempt) {
        /* A newly confirmed RESET starts over with this tool. Match the old
         * record to the same System, controller, namespace and both GPTs.
         * READY above still belongs exclusively to the bundle that sealed it. */
        static const UINT8 empty[32] = {0};
        if (boot_log_equal(job->boot_index, empty, sizeof(empty))) return QCOM_MACOS_RESET_BLOCKED;
        recovery_prepare(&transaction, disk, io->identity, job->attempt, manifest.system_index, job->boot_index);
        if (boot_log_equal(&transaction, job, sizeof(transaction))) return QCOM_MACOS_RESET_RETRY;
    }
    __builtin_memset(&transaction, 0, sizeof(transaction));
    if (!disk->installed || !boot_log_equal(&transaction, job, sizeof(transaction)))
        return QCOM_MACOS_RESET_BLOCKED;
    return QCOM_MACOS_RESET_ALLOWED;
}

EFI_STATUS recovery_reset_data(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, UINT32 mode, int source,
                               const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io) {
    console = system->ConOut;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    REQUIRE(source == QCOM_MACOS_RESET_ALLOWED || source == QCOM_MACOS_RESET_READY || source == QCOM_MACOS_RESET_RETRY);
    const int finish = mode == QCOM_MACOS_RECOVERY_FINISH;
    const int check = mode == QCOM_MACOS_RECOVERY_CHECK;
    if (finish) REQUIRE(source == QCOM_MACOS_RESET_READY);
    else if (check) REQUIRE(source != QCOM_MACOS_RESET_RETRY);
    else REQUIRE(mode == QCOM_MACOS_RECOVERY_RESET_DATA && source != QCOM_MACOS_RESET_READY);
    if (!finish && !check) {
        const UINTN size = (UINTN)qcom_macos_lab_end - (UINTN)qcom_macos_lab_start - sizeof(system_index);
        TRY(recovery_embedded_load(system, image, qcom_macos_lab_start + sizeof(system_index), size));
    }
    if (check) {
        console->OutputString(console, u"Recovery: checking installed System\r\n");
        TRY(image_range(io, NULL, disk, QCOM_MACOS_SYSTEM, COMPARE_TARGET));
    } else {
        // Reset and Finish only need the installed SHNGROOT header chunk.
        // The RAM formatter separately verifies the Data template it uses.
        console->OutputString(console, u"Recovery: checking System header\r\n");
        TRY(image_part(io, NULL, gpt.edges[QCOM_MACOS_SYSTEM], NVME_CHUNK, system_index[0], COMPARE_TARGET));
    }
    TRY(io->revalidate(disk));
    TRY(check_gpt(io));
    TRY(io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0));
    REQUIRE(boot_log_equal(io->readback, &transaction, sizeof(transaction)));
    if (source != QCOM_MACOS_RESET_RETRY) TRY(check_data(io, disk->data_blocks, 0));
    if (check) return EFI_SUCCESS;
    if (finish) {
        TRY(resume_job(disk, io, 0));
        __builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK);
        TRY(write_checked(io, transaction_lba(disk), NVME_PLAN_BLOCK));
        TRY(check_gpt(io));
        return check_data(io, disk->data_blocks, 0);
    }
    UINT64 attempt = 0;
    REQUIRE(bs->GetNextMonotonicCount);
    TRY(bs->GetNextMonotonicCount(&attempt));
    if (!attempt) TRY(bs->GetNextMonotonicCount(&attempt));
    REQUIRE(attempt);
    return prepare_data(io, disk, attempt);
}

/* Fastboot renames the complete binary digest table to CABLE.RDY after
 * syncing System. Invert byte zero in place before retiring READY. Even if
 * deletion fails, the remaining file can then authorize cleanup only. */
static EFI_STATUS cable_index(EFI_FILE_PROTOCOL *file, UINT8 *buffer, int *consumed) {
    _Static_assert(sizeof(system_index) < NVME_CHUNK, "Cable index fits transfer buffer");
    TRY(file->SetPosition(file, 0));
    UINTN bytes = sizeof(system_index) + 1;
    TRY(file->Read(file, &bytes, buffer));
    REQUIRE(bytes == sizeof(system_index));
    *consumed = buffer[0] != system_index[0][0];
    if (*consumed) buffer[0] ^= 0xff;
    REQUIRE(boot_log_equal(buffer, system_index, sizeof(system_index)));
    return EFI_SUCCESS;
}

EFI_STATUS recovery_cable(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, EFI_FILE_PROTOCOL **marker,
                          const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io) {
    EFI_FILE_PROTOCOL *file = *marker;
    REQUIRE(file && file->Read && file->Write && file->SetPosition && file->Flush && file->Delete);
    REQUIRE(system->RuntimeServices && system->RuntimeServices->ResetSystem);
    TRY(reset_source(system->BootServices, image, disk, io));
    const UINT64 scale = NVME_PLAN_BLOCK / disk->sector;
    REQUIRE(transaction_lba(disk) == gpt.edges[QCOM_MACOS_DATA] - scale);
    int consumed;
    TRY(cable_index(file, io->buffer, &consumed));
    TRY(io->revalidate(disk));
    TRY(io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK, io->readback, 0));
    __builtin_memset(&transaction, 0, sizeof(transaction));
    if (boot_log_equal(io->readback, &transaction, sizeof(transaction))) {
        if (!consumed) {
            /* The cable bootstrap cleared the guard. The old Data header has no authority.
             * Reuse reset's confirmed retry path with an all-zero snapshot. */
            EFI_STATUS close = file->Close(file);
            *marker = NULL;
            if (close) return close;
            return recovery_reset_data(system, image, QCOM_MACOS_RECOVERY_RESET_DATA, QCOM_MACOS_RESET_RETRY, disk, io);
        }
        /* Power loss after FINISH cleared the guard but before deletion. */
        TRY(check_gpt(io));
        TRY(check_data(io, disk->data_blocks, 1));
    } else {
        /* A PREPARED or foreign transaction must never restart newfs. */
        TRY(resume_job(disk, io, 1));
        if (!consumed) {
            UINT8 byte = system_index[0][0] ^ 0xff;
            UINTN size = 1;
            TRY(file->SetPosition(file, 0));
            TRY(file->Write(file, &size, &byte));
            REQUIRE(size == 1);
            TRY(file->Flush(file));
            TRY(io->flush());
            TRY(cable_index(file, io->buffer, &consumed));
            REQUIRE(consumed);
        }
        TRY(recovery_reset_data(system, image, QCOM_MACOS_RECOVERY_FINISH, QCOM_MACOS_RESET_READY, disk, io));
    }
    EFI_STATUS deleted = file->Delete(file);
    *marker = NULL;
    if (deleted) return deleted;
    TRY(io->flush());
    system->RuntimeServices->ResetSystem(EfiResetCold, EFI_SUCCESS, 0, NULL);
    return EFI_DEVICE_ERROR;
}
#endif

#ifndef QCOM_MACOS_RECOVERY_RESET
static EFI_STATUS execute(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, UINT32 mode,
                          const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io, EFI_FILE_PROTOCOL *dir) {
    const int install = mode == QCOM_MACOS_RECOVERY_INSTALL;
    const int lab = mode == QCOM_MACOS_RECOVERY_LAB;
    const int finish = mode == QCOM_MACOS_RECOVERY_FINISH;
    const int slots = mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || mode == QCOM_MACOS_RECOVERY_REVERT_SLOT;
    const int onboard = manifest.flags == BOARD_MEDIA;
    const int check_ready = disk->recovery_pending && mode == QCOM_MACOS_RECOVERY_CHECK;
    const UINT32 sector = disk->sector;
    UINT64 attempt = 0;
    REQUIRE(install || lab || finish || slots || mode == QCOM_MACOS_RECOVERY_REPAIR || mode == QCOM_MACOS_RECOVERY_CHECK);
    if (disk->ufs) REQUIRE(universal_media(&manifest) && !lab && !slots && (!install || onboard));
    if (disk->recovery_pending) REQUIRE(onboard && (install || finish || check_ready));
    if (slots) REQUIRE(disk->active_release);
    if (lab || finish) REQUIRE(onboard);
    struct media_header current;
    TRY(header(dir, &current));
    REQUIRE(boot_log_equal(&manifest, &current, sizeof(current)));
    TRY(read_table(dir, u"SYSTEM.IDX", system_index, sizeof(system_index), manifest.system_index));
    TRY(read_table(dir, u"BOOT.IDX", boot_index, sizeof(boot_index), manifest.boot_index));
    if (install || finish || mode == QCOM_MACOS_RECOVERY_REPAIR)
        TRY(recovery_boot_preflight(system, io, dir, manifest.boot_index, slot_media(&manifest)));
    if (finish || check_ready) {
        TRY(resume_job(disk, io, 0));
    } else if (!install) {
        TRY(check_gpt(io));
        TRY(check_data(io, disk->data_blocks, 1));
    } else if (!onboard) {
        REQUIRE(manifest.flags == FULL_MEDIA && manifest.data_blocks == disk->data_blocks);
        TRY(validate_extents(dir));
        TRY(blank_data(io, dir, sector, VERIFY_SOURCE));
    }
    if (onboard && (install || lab)) {
        REQUIRE(recovery_known_controller(io->identity));
        TRY(recovery_runtime_load(system, image, manifest.data_index));
        if (install) {
            REQUIRE(system->BootServices->GetNextMonotonicCount);
            TRY(system->BootServices->GetNextMonotonicCount(&attempt));
            if (!attempt) TRY(system->BootServices->GetNextMonotonicCount(&attempt));
            REQUIRE(attempt);
        }
    }
    console->OutputString(console, u"Recovery: checking boot files and System\r\n");
    const int shared = disk->active_release && (mode == QCOM_MACOS_RECOVERY_CHECK || mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT);
    TRY(image_range(io, dir, disk, QCOM_MACOS_EFI, shared ? VERIFY_SHARED : VERIFY_SOURCE));
    if (finish) {
        /* READY follows a full per-chunk comparison or verified write on
         * this disk. Recheck the two ends after the reboot. The explicit
         * Check action still compares all System chunks. */
        const UINT64 first = gpt.edges[QCOM_MACOS_SYSTEM];
        const UINT64 tail = (UINT64)(SYSTEM_PARTS - 1) * NVME_CHUNK;
        TRY(image_part(io, NULL, first, NVME_CHUNK, system_index[0], COMPARE_TARGET));
        TRY(image_part(io, NULL, first + tail / sector, (UINT32)(manifest.system_bytes - tail),
                       system_index[SYSTEM_PARTS - 1], COMPARE_TARGET));
    } else {
        // Authenticate each missing source chunk in APPLY after checking file lengths.
        enum operation system_check = install ? VERIFY_SOURCE : COMPARE_TARGET;
        if (install && onboard) system_check = CHECK_LENGTHS;
        TRY(image_range(io, dir, disk, QCOM_MACOS_SYSTEM, system_check));
    }
    TRY(io->revalidate(disk));
    /* Before publication there may be no GPT or ESP to compare. Validate
     * the same READY record and APFS checkpoint that FINISH would use. */
    if (check_ready) return resume_job(disk, io, 0);
    if (lab) {
        TRY(check_gpt(io));
        TRY(check_data(io, disk->data_blocks, 0));
        console->OutputString(console, u"Recovery: RAM-only APFS trial. Internal disk is read-only.\r\n");
        return recovery_runtime_boot(disk->nsid, 0);
    }
    if (slots || (mode == QCOM_MACOS_RECOVERY_CHECK && disk->active_release)) {
        TRY(check_gpt(io));
        TRY(check_data(io, disk->data_blocks, 0));
        TRY(recovery_use_slots(system, disk, io, dir, manifest.boot_index, mode));
        TRY(check_gpt(io));
        return check_data(io, disk->data_blocks, 0);
    }
    if (mode == QCOM_MACOS_RECOVERY_CHECK) {
        TRY(image_range(io, dir, disk, QCOM_MACOS_EFI, COMPARE_TARGET));
        TRY(check_gpt(io));
        return check_data(io, disk->data_blocks, 0);
    }
    if (install) {
        if (onboard) {
            /* An old ESP must not start a partially prepared system. */
            __builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK);
            TRY(write_checked(io, gpt.edges[QCOM_MACOS_EFI], NVME_PLAN_BLOCK));
        }
        console->OutputString(console, u"Recovery: installing System\r\n");
        TRY(image_range(io, dir, disk, QCOM_MACOS_SYSTEM, APPLY));
        TRY(io->revalidate(disk));
        __builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK);
        TRY(write_checked(io, 16 * (NVME_PLAN_BLOCK / sector), NVME_PLAN_BLOCK));
        TRY(write_checked(io, gpt.edges[QCOM_MACOS_LOG], NVME_PLAN_BLOCK));
        if (onboard) return prepare_data(io, disk, attempt);
        TRY(write_checked(io, gpt.edges[QCOM_MACOS_DATA], NVME_PLAN_BLOCK));
        console->OutputString(console, u"Recovery: preparing Data\r\n");
        TRY(blank_data(io, dir, sector, APPLY));
    }
    TRY(check_data(io, disk->data_blocks, 0));
    TRY(io->revalidate(disk));
    if (finish) TRY(resume_job(disk, io, 0));
    console->OutputString(console, u"Recovery: publishing EFI\r\n");
    TRY(image_range(io, dir, disk, QCOM_MACOS_EFI, APPLY));
    if (install || finish) {
        TRY(io->revalidate(disk));
        if (finish) TRY(resume_job(disk, io, 0));
        __builtin_memcpy(io->buffer, gpt.backup, gpt.backup_bytes);
        TRY(write_checked(io, gpt.backup_lba, gpt.backup_bytes));
        __builtin_memcpy(io->buffer, gpt.primary, gpt.primary_bytes);
        TRY(write_checked(io, 0, gpt.primary_bytes));
    }
    TRY(check_gpt(io));
    if (finish) {
        TRY(check_data(io, disk->data_blocks, 0));
        __builtin_memset(io->buffer, 0, NVME_PLAN_BLOCK);
        TRY(write_checked(io, transaction_lba(disk), NVME_PLAN_BLOCK));
    }
    return check_data(io, disk->data_blocks, 0);
}

EFI_STATUS recovery_local(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, UINT32 mode,
                          const struct qcom_macos_recovery_disk *disk, const struct recovery_io *io) {
    EFI_BOOT_SERVICES *bs = system->BootServices;
    EFI_FILE_PROTOCOL *dir = NULL;
    console = system->ConOut;
    changed = 0;
    TRY(recovery_gpt_build(bs, disk, &gpt));
    TRY(source_open(bs, image, io->target, &dir));
    EFI_STATUS status = execute(system, image, mode, disk, io, dir);
    recovery_runtime_close();
    dir->Close(dir);
    if (mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT || mode == QCOM_MACOS_RECOVERY_REVERT_SLOT) {
        if (status) console->OutputString(console, u"Recovery: boot slot operation stopped. Recheck the disk.\r\n");
        else if (mode == QCOM_MACOS_RECOVERY_UPDATE_SLOT)
            console->OutputString(console, u"Recovery: inactive slot verified. Restart for a trial boot.\r\n");
        else console->OutputString(console, u"Recovery: previous version selected. Restart to boot it.\r\n");
        return status;
    }
    console->OutputString(console, u"Recovery: verified writes (bytes) ");
    show_number(changed);
    console->OutputString(console, status ? u"\r\nRecovery: stopped\r\n" : u"\r\nRecovery: complete\r\n");
    return status;
}
#endif
