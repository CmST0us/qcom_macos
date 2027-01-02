/* The shell and external Recovery select one whole device. Both use the
 * same native-sector I/O, identity snapshot and TCP4 publication path. */
#include "nvme_install.h"
#include "nvme_tcp.h"
#include "../recovery/transaction.h"
#include "../recovery/ufs_target.h"
#ifdef QCOM_MACOS_RECOVERY
#include "../recovery/runtime.h"
#ifdef QCOM_MACOS_RAM_FASTBOOT
#include "../fastboot/ram_install.h"
#elif !defined(QCOM_MACOS_RECOVERY_RESET)
#include "../loader/slot_manager.h"
#endif
#endif

/* Only the standalone QEMU command can explicitly opt into a surrogate LU.
 * Recovery's automatic inventory must never list one disk as two targets. */
#if defined(QCOM_MACOS_NVME_EMULATION) && !defined(QCOM_MACOS_RECOVERY)
#define QCOM_MACOS_EMULATED_UFS
#endif

#define TRY(call) do { EFI_STATUS status_ = (call); if (status_) return status_; } while (0)
#define REQUIRE(condition) do { if (!(condition)) return EFI_INVALID_PARAMETER; } while (0)

enum { IO_LIMIT = 256 * 1024, MAX_BUFFERED = 64 + 2 };  /* ESP, backup GPT, main GPT */
static EFI_SYSTEM_TABLE *system_table;
static EFI_BOOT_SERVICES *bs;
static EFI_BLOCK_IO_PROTOCOL *disk;
static EFI_BLOCK_IO_MEDIA media;
static EFI_HANDLE target_handle;
static UINT32 target_nsid;
static int target_ufs;
#ifdef QCOM_MACOS_RECOVERY_RESET
static struct boot_log_partition reset_esp;
#endif
static struct recovery_identity current_identity;
static CHAR16 target_model[41];
static UINT8 *incoming, *readback;
static UINT64 data_pages, data_lba, written;
static UINT8 fingerprint[32], approved[32], data_header[NVME_PLAN_BLOCK];
static union {
    struct {
        struct nvme_plan_header header;
        struct nvme_part parts[NVME_PART_MAX];
    };
    struct {
        struct nvme_plan_header_v2 header;
        struct nvme_part parts[NVME_PART_MAX];
    } v2;
} plan;

/* View of a validated manifest. Keep the exact wire bytes for both ABIs. */
static struct wired_job {
    const struct nvme_part *parts;
    UINT32 mode, count, commit;
    int v2;
} job;
static struct recovery_gpt expected_gpt;

struct staged_record {
    UINT8 *data;
    UINTN pages;
    int zero;
};
static struct staged_record staged[MAX_BUFFERED];

void *memcpy(void *dst, const void *src, size_t bytes) {
    bs->CopyMem(dst, src, bytes);
    return dst;
}

void *memset(void *dst, int value, size_t bytes) {
    bs->SetMem(dst, bytes, (UINT8)value);
    return dst;
}

static void print(CHAR16 *text) {
    system_table->ConOut->OutputString(system_table->ConOut, text);
}

static void number(UINT64 value) {
    CHAR16 text[21];
    CHAR16 *end = &text[20];
    *end = 0;
    do {
        *--end = '0' + value % 10;
        value /= 10;
    } while (value);
    print(end);
}

static void hex_digest(const UINT8 digest[32]) {
    CHAR16 text[65];
    for (unsigned i = 0; i < 32; ++i) {
        text[2 * i] = u"0123456789abcdef"[digest[i] >> 4];
        text[2 * i + 1] = u"0123456789abcdef"[digest[i] & 15];
    }
    text[64] = 0;
    print(text);
}

static int matches(const void *data, UINTN length, const UINT8 expected[32]) {
    return recovery_digest_is(data, length, expected);
}

static int same_disk(void) {
    const EFI_BLOCK_IO_MEDIA *current = disk->Media;
    return current && current->MediaPresent && !current->LogicalPartition && !current->ReadOnly &&
           current->RemovableMedia == media.RemovableMedia &&
           current->MediaId == media.MediaId && current->BlockSize == media.BlockSize &&
           current->LastBlock == media.LastBlock && current->IoAlign == media.IoAlign;
}

static EFI_STATUS blocks(UINT64 lba, UINT32 length, UINT8 *buffer, int writing) {
    REQUIRE(length && length <= NVME_CHUNK && length % media.BlockSize == 0 &&
            lba <= media.LastBlock && length / media.BlockSize <= media.LastBlock + 1 - lba);
#ifdef QCOM_MACOS_RECOVERY_RESET
    if (writing) {
        const UINT64 scale = NVME_PLAN_BLOCK / media.BlockSize;
        REQUIRE(length == NVME_PLAN_BLOCK && (lba == data_lba || lba == data_lba - scale));
    }
#endif
    while (length) {
        UINT32 bytes = length < IO_LIMIT ? length : IO_LIMIT;
        if (!same_disk()) return BOOT_LOG_MEDIA_CHANGED;
        if (writing) {
            TRY(disk->WriteBlocks(disk, media.MediaId, lba, bytes, buffer));
        } else {
            TRY(disk->ReadBlocks(disk, media.MediaId, lba, bytes, buffer));
        }
        length -= bytes;
        buffer += bytes;
        lba += bytes / media.BlockSize;
    }
    return same_disk() ? EFI_SUCCESS : BOOT_LOG_MEDIA_CHANGED;
}

/* Only an explicitly approved V2 install can retire an interrupted job. */
static EFI_STATUS pending_recovery(int *pending) {
    const UINT64 lba = QCOM_MACOS_RECOVERY_TXN_BLOCK * (NVME_PLAN_BLOCK / media.BlockSize);
    TRY(blocks(lba, NVME_PLAN_BLOCK, readback, 0));
    *pending = boot_log_equal(readback, QCOM_MACOS_RECOVERY_MAGIC, sizeof(QCOM_MACOS_RECOVERY_MAGIC) - 1);
    return EFI_SUCCESS;
}

static EFI_STATUS identify(void) {
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    TRY(bs->LocateHandleBuffer(ByProtocol, (EFI_GUID *)&gEfiBlockIoProtocolGuid, NULL, &count, &handles));
    struct boot_log_partition target = {0};
    UINT32 nsid = 0;
    unsigned found = 0;
    for (UINTN i = 0; i < count; ++i) {
        struct boot_log_partition candidate;
        if (!boot_log_device(bs, handles[i], &candidate)) continue;
#ifdef QCOM_MACOS_RECOVERY_RESET
        if (candidate.hd || candidate.parent_bytes != reset_esp.parent_bytes ||
            !boot_log_same_parent(candidate.path, &reset_esp)) continue;
#endif
#ifdef QCOM_MACOS_EMULATED_UFS
        const int matches_target = target_ufs ? nvme_probe_prefix(&candidate) != 0
                                              : nvme_j3_namespace(&candidate, &nsid);
#else
        const int matches_target = target_ufs ? recovery_ufs_lun0(&candidate)
                                              : nvme_j3_namespace(&candidate, &nsid);
#endif
        if (!matches_target) continue;
        target = candidate;
        ++found;
    }
    bs->FreePool(handles);
    if (found != 1) return EFI_NOT_FOUND;
    target_handle = target.handle;
    target_nsid = nsid;
    TRY(bs->HandleProtocol(target.handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&disk));
    REQUIRE(disk && disk->Media && disk->ReadBlocks && disk->WriteBlocks && disk->FlushBlocks);
    media = *disk->Media;
    UINT32 sector = media.BlockSize;
    REQUIRE(same_disk() && (sector == 512 || sector == 4096) && media.LastBlock < UINT64_MAX / sector);
    if (target_ufs && (sector != NVME_PLAN_BLOCK || media.RemovableMedia || media.LastBlock > UINT32_MAX))
        return EFI_UNSUPPORTED;
    REQUIRE(media.IoAlign <= 4096 && !(media.IoAlign & (media.IoAlign - 1)));
    UINT64 sectors = media.LastBlock + 1;
    UINT64 full_mib = sectors / ((1 << 20) / sector);
    UINT64 first = qcom_macos_full[QCOM_MACOS_DATA].first_4k;
    REQUIRE(full_mib > first / 256 + 33 && full_mib <= (1ULL << 24));
    data_pages = (full_mib - 33) * 256 - first;
    data_lba = first * (4096 / sector);
    REQUIRE(data_pages <= UINT32_MAX);

    /* Bind the approved job to both the drive and the partition state at
     * discovery. Never print the serial, device path, GPT, or APFS contents. */
    struct {
        UINT64 sectors;
        UINT32 sector, nsid;
        UINT8 path[32], primary[32], backup[32], serial[20];
    } identity;
    memset(&identity, 0, sizeof(identity));
    identity.sectors = sectors;
    identity.sector = sector;
    identity.nsid = nsid;
    UINT16 temperature = 0;
    memset(&current_identity, 0, sizeof(current_identity));
    memset(target_model, 0, sizeof(target_model));
    nvme_digest(target.path, target.parent_bytes, identity.path);
    EFI_STATUS status;
    if (target_ufs) {
#ifdef QCOM_MACOS_EMULATED_UFS
        /* NSID stays zero. The path and the two actual GPT reads below
         * bind this 4 KiB namespace to a different identity than J3. */
        memcpy(current_identity.controller, identity.path, sizeof(identity.path));
        memcpy(target_model, u"QEMU UFS LUN 0", sizeof(u"QEMU UFS LUN 0"));
#else
        TRY(recovery_ufs_identify(bs, &target, current_identity.controller, target_model));
#endif
        memcpy(identity.serial, current_identity.controller, sizeof(identity.serial));
        status = EFI_SUCCESS;
    } else {
        status = nvme_probe_info(bs, &target, identity.serial, &temperature, target_model);
        if (!status) nvme_digest(identity.serial, sizeof(identity.serial), current_identity.controller);
    }
    if (status) {
        /* A namespace without EUI-64 needs a successful Identify Controller. */
        UINT64 eui;
        __builtin_memcpy(&eui, (const UINT8 *)target.path + target.parent_bytes - 8, sizeof(eui));
        if (status != EFI_NOT_FOUND || !eui || eui == UINT64_MAX) return status;
        memset(identity.serial, 0, sizeof(identity.serial));
        print(u"J3 using namespace EUI-64\r\n");
    }
    UINT32 backup = BOOT_GPT_BYTES + sector;
    TRY(blocks(0, backup + sector, readback, 0));
    nvme_digest(readback, backup + sector, identity.primary);
    TRY(blocks(sectors - backup / sector, backup, readback, 0));
    nvme_digest(readback, backup, identity.backup);
    memcpy(current_identity.primary, identity.primary, 32);
    memcpy(current_identity.backup, identity.backup, 32);
    nvme_digest(&identity, sizeof(identity), fingerprint);
    memset(&identity, 0, sizeof(identity));
    if (target_ufs) {
        print(u"UFS LUN 0 4 KiB blocks ");
        number(sectors);
    } else {
        print(u"Q8B J3 NSID ");
        number(nsid);
        if (temperature) {
            print(u" SMART K ");
            number(temperature);
        }
    }
    print(u"\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS flush_disk(void) {
    return same_disk() ? disk->FlushBlocks(disk) : BOOT_LOG_MEDIA_CHANGED;
}

static EFI_STATUS revalidate(const struct qcom_macos_recovery_disk *selected) {
    EFI_HANDLE old = target_handle;
    UINT32 generation = media.MediaId;
    if (selected->ufs != target_ufs) return BOOT_LOG_MEDIA_CHANGED;
    TRY(identify());
    if (old != target_handle || generation != media.MediaId || selected->nsid != target_nsid ||
        selected->sector != media.BlockSize || selected->sectors != media.LastBlock + 1 ||
        selected->data_blocks != data_pages || !boot_log_equal(selected->fingerprint, fingerprint, 32))
        return BOOT_LOG_MEDIA_CHANGED;
    return EFI_SUCCESS;
}

static EFI_STATUS probe_target(int ufs, struct qcom_macos_recovery_disk *selected) {
    target_ufs = ufs;
    TRY(identify());
    selected->ufs = ufs;
    selected->nsid = target_nsid;
    selected->sector = media.BlockSize;
    selected->sectors = media.LastBlock + 1;
    selected->data_blocks = data_pages;
    memcpy(selected->fingerprint, fingerprint, 32);
    memcpy(selected->model, target_model, sizeof(target_model));
    print(ufs ? u"--storage ufs --disk " : u"--storage nvme --disk ");
    number(selected->sector);
    print(u":");
    number(selected->sectors);
    print(u":");
    hex_digest(selected->fingerprint);
    print(u"\r\n");
    return EFI_SUCCESS;
}

/* Recovery menu 6 accepts update/repair only. A reset needs the exact Shell mode. */
enum { WIRED_UPDATE_OR_REPAIR = 0 };

static EFI_STATUS read_part(const struct nvme_part *part) {
    return blocks(part->lba, part->size, readback, 0);
}

static EFI_STATUS verify_part(const struct nvme_part *part) {
    TRY(read_part(part));
    return matches(readback, part->size, part->sha) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* Use the locally generated GPT, independently of the wire record order.
 * All ends are exclusive. Subtraction only follows the upper-bound check. */
static int write_allowed(const struct nvme_part *part) {
    const UINT64 *edges = expected_gpt.edges;
    const UINT32 sector = media.BlockSize;
    const UINT32 scale = NVME_PLAN_BLOCK / sector;
    const UINT64 lba = part->lba;
    if (!nvme_plan_write_op(part->op) || !part->size || part->size > NVME_CHUNK ||
        part->size % sector || lba > media.LastBlock) return 0;
    const UINT32 length = part->size / sector;
    if (length > media.LastBlock + 1 - lba) return 0;
    if (lba >= edges[QCOM_MACOS_EFI] && lba < edges[QCOM_MACOS_SYSTEM] && length <= edges[QCOM_MACOS_SYSTEM] - lba)
        return 1;
    if (job.mode != NVME_PLAN_INSTALL) return 0;
    if (nvme_plan_exact(part, expected_gpt.backup_lba, expected_gpt.backup_bytes, NVME_PLAN_WRITE) ||
        nvme_plan_exact(part, 0, expected_gpt.primary_bytes, NVME_PLAN_WRITE)) return 1;
    const UINT64 root_end = edges[QCOM_MACOS_SYSTEM] + (UINT64)QCOM_MACOS_ROOT_BLOCKS * scale;
    if (lba >= edges[QCOM_MACOS_SYSTEM] && lba < root_end && length <= root_end - lba) return 1;
    if (job.v2)
        return nvme_plan_exact(part, edges[QCOM_MACOS_DATA] - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO);
    return !target_ufs &&
           (nvme_plan_exact(part, NVME_LEGACY_EARLY_LOG * scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO) ||
            nvme_plan_exact(part, edges[QCOM_MACOS_LOG], NVME_PLAN_BLOCK, NVME_PLAN_ZERO) ||
            (lba >= edges[QCOM_MACOS_DATA] && lba < edges[QCOM_MACOS_LOG] && length <= edges[QCOM_MACOS_LOG] - lba));
}

static EFI_STATUS write_part(const struct nvme_part *part, UINT8 *data) {
    const struct recovery_io io = {.transfer = blocks, .flush = flush_disk, .readback = readback};
    REQUIRE(write_allowed(part) && matches(data, part->size, part->sha));
    TRY(recovery_write_verified(&io, part->lba, part->size, data));
    written += part->size;
    return EFI_SUCCESS;
}

/* Inspect both the target and the proposed ESP without requiring a mounted
 * filesystem. A matching (skipped) chunk still comes from the selected disk. */
struct esp_view {
    int proposed;
    EFI_STATUS status;
};

static int read_esp(void *context, UINT32 sector, UINT32 count, void *buffer) {
    struct esp_view *view = context;
    const UINT64 offset = (UINT64)sector * 512;
    const UINT64 bytes = (UINT64)count * 512;
    const UINT64 capacity = (UINT64)qcom_macos_full[QCOM_MACOS_EFI].blocks_4k * NVME_PLAN_BLOCK;
    if (!bytes || offset >= capacity || bytes > capacity - offset ||
        offset % media.BlockSize || bytes % media.BlockSize || bytes > NVME_CHUNK - offset % NVME_CHUNK) {
        view->status = EFI_INVALID_PARAMETER;
        return 0;
    }
    if (view->proposed) {
        const struct staged_record *record = &staged[offset / NVME_CHUNK];
        if (record->zero) {
            memset(buffer, 0, bytes);
            return 1;
        }
        if (record->data) {
            memcpy(buffer, record->data + offset % NVME_CHUNK, bytes);
            return 1;
        }
    }
    const UINT64 start = (UINT64)qcom_macos_full[QCOM_MACOS_EFI].first_4k * NVME_PLAN_BLOCK;
    view->status = blocks((start + offset) / media.BlockSize, (UINT32)bytes, readback, 0);
    if (view->status) return 0;
    memcpy(buffer, readback, bytes);
    return 1;
}

static EFI_STATUS probe_boot_slots(int proposed, int *found) {
    static struct qcom_macos_slot_extent_work work;
    struct qcom_macos_slot_extents extents;
    struct esp_view view = {.proposed = proposed};
    const UINT64 bytes = (UINT64)qcom_macos_full[QCOM_MACOS_EFI].blocks_4k * NVME_PLAN_BLOCK;
    *found = qcom_macos_slot_extents_probe(read_esp, &view, bytes, &work, &extents);
    return view.status;
}

static EFI_STATUS require_single_slot(int proposed) {
    int found;
    TRY(probe_boot_slots(proposed, &found));
    if (!found) return EFI_SUCCESS;
    print(u"A/B boot area detected. Use boot slot management in Recovery.\r\n");
    return EFI_UNSUPPORTED;
}

static EFI_STATUS message(UINT32 kind, UINT32 index) {
    UINT32 words[] = {kind, index};
    return nvme_tcp_send(words, sizeof(words));
}

/* Reject a plan for a different GPT (including GUID, protective MBR or
 * rounded backup LBA) before requesting the first System payload. */
static EFI_STATUS check_plan_layout(void) {
    const int install = job.mode == NVME_PLAN_INSTALL;
    const struct nvme_part *main = job.parts + (install ? job.count - 1 : 0);
    const struct nvme_part *backup = job.parts + (install ? job.count - 2 : 1);
    const UINT32 op = install ? NVME_PLAN_WRITE : NVME_PLAN_CHECK;
    const UINT32 scale = NVME_PLAN_BLOCK / media.BlockSize;
    REQUIRE(nvme_plan_exact(main, 0, expected_gpt.primary_bytes, op) &&
            nvme_plan_exact(backup, expected_gpt.backup_lba, expected_gpt.backup_bytes, op) &&
            matches(expected_gpt.primary, expected_gpt.primary_bytes, main->sha) &&
            matches(expected_gpt.backup, expected_gpt.backup_bytes, backup->sha));
    REQUIRE(expected_gpt.edges[QCOM_MACOS_DATA] == data_lba &&
            data_lba == (QCOM_MACOS_RECOVERY_TXN_BLOCK + 1) * scale &&
            expected_gpt.edges[QCOM_MACOS_SYSTEM] + (UINT64)QCOM_MACOS_ROOT_BLOCKS * scale <= data_lba - scale);
    if (install && job.v2) {
        const struct nvme_part *transaction = job.parts + job.commit - 1;
        memset(incoming, 0, NVME_PLAN_BLOCK);
        REQUIRE(nvme_plan_exact(transaction, data_lba - scale, NVME_PLAN_BLOCK, NVME_PLAN_ZERO) &&
                matches(incoming, NVME_PLAN_BLOCK, transaction->sha));
    }
    if (job.v2 && (install || job.mode == NVME_PLAN_RESET)) {
        if (!recovery_known_controller(&current_identity)) return EFI_UNSUPPORTED;
    }
    for (UINT32 i = 0; i < job.count; ++i) {
        const struct nvme_part *part = job.parts + i;
        if (part->op != NVME_PLAN_CHECK) REQUIRE(write_allowed(part));
    }
    return EFI_SUCCESS;
}

static EFI_STATUS receive_plan(UINT32 mode) {
    TRY(message('H', 1));
    TRY(nvme_tcp_send(fingerprint, sizeof(fingerprint)));
    TRY(nvme_tcp_send(approved, sizeof(approved)));
    UINT32 bytes;
    TRY(nvme_tcp_receive(&bytes, sizeof(bytes)));
    REQUIRE(bytes >= sizeof(plan.header) && bytes <= sizeof(plan));
    TRY(nvme_tcp_receive(&plan, bytes));
    REQUIRE(matches(&plan, bytes, approved));
    if (boot_log_equal(plan.header.magic, "Q8BNVI01", 8)) {
        REQUIRE(!target_ufs && nvme_plan_length(bytes, sizeof(plan.header), plan.header.count) &&
                boot_log_equal(plan.header.fingerprint, fingerprint, sizeof(fingerprint)) &&
                nvme_plan_valid(&plan.header, plan.parts, media.BlockSize, media.LastBlock + 1));
        job = (struct wired_job){plan.parts, plan.header.mode, plan.header.count, plan.header.commit, 0};
    } else {
        const struct nvme_plan_header_v2 *header = &plan.v2.header;
        const UINT32 medium = target_ufs ? NVME_PLAN_UFS : NVME_PLAN_NVME;
        REQUIRE(bytes >= sizeof(*header) && nvme_plan_length(bytes, sizeof(*header), header->count) &&
                boot_log_equal(header->fingerprint, fingerprint, sizeof(fingerprint)) &&
                nvme_plan_v2_valid(header, plan.v2.parts, medium, media.BlockSize, media.LastBlock + 1));
        job = (struct wired_job){plan.v2.parts, header->mode, header->count, header->commit, 1};
    }
    if (mode == WIRED_UPDATE_OR_REPAIR)
        REQUIRE(job.mode == NVME_PLAN_UPDATE || job.mode == NVME_PLAN_REPAIR);
    else REQUIRE(job.mode == mode);
    REQUIRE(job.count - job.commit <= MAX_BUFFERED);
    TRY(check_plan_layout());
    print(u"Q8B approved records ");
    number(job.count);
    print(u"\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS receive_record(UINT32 index) {
    const struct nvme_part *part = job.parts + index;
    TRY(read_part(part));
    if (matches(readback, part->size, part->sha)) {
        if (part->op == NVME_PLAN_ZERO) {
            memset(incoming, 0, part->size);
            REQUIRE(boot_log_equal(readback, incoming, part->size));
        }
        return message('S', index);
    }
    if (part->op == NVME_PLAN_CHECK) return EFI_DEVICE_ERROR;

    UINT8 *data = incoming;
    if (index >= job.commit) {
        struct staged_record *stage = &staged[index - job.commit];
        stage->zero = part->op == NVME_PLAN_ZERO;
        if (!stage->zero) {
            EFI_PHYSICAL_ADDRESS address;
            stage->pages = (part->size + 4095) / 4096;
            TRY(bs->AllocatePages(AllocateAnyPages, EfiLoaderData, stage->pages, &address));
            data = stage->data = (UINT8 *)(uintptr_t)address;
        }
    }
    if (part->op == NVME_PLAN_ZERO) {
        memset(data, 0, part->size);
    } else {
        TRY(message('D', index));
        TRY(nvme_tcp_receive(data, part->size));
    }
    if (index < job.commit) {
        if (!job.v2 && part->lba == data_lba && part->op == NVME_PLAN_WRITE)
            REQUIRE(nvme_nxsb_valid(data, data_pages));
        TRY(write_part(part, data));
    } else {
        REQUIRE(matches(data, part->size, part->sha));
    }
    return message('V', index);
}

static EFI_STATUS data_check(int save) {
    TRY(blocks(data_lba, sizeof(data_header), readback, 0));
    REQUIRE(nvme_nxsb_valid(readback, data_pages));
    if (save) {
        memcpy(data_header, readback, sizeof(data_header));
    } else {
        REQUIRE(boot_log_equal(data_header, readback, sizeof(data_header)));
    }
    return EFI_SUCCESS;
}

static EFI_STATUS verify_gpt(void) {
    UINT32 base = job.mode == NVME_PLAN_INSTALL ? job.count - 2 : 0;
    TRY(verify_part(job.parts + base));
    return verify_part(job.parts + base + 1);
}

static EFI_STATUS require_idle(UINT32 mode) {
    int pending;
    TRY(pending_recovery(&pending));
    if (pending) {
        print(u"Recovery pending. Resume the original job or confirm a new V2 install.\r\n");
        return EFI_NOT_READY;
    }
    /* CABLE.RDY starts a new format only on a completely empty transaction page. */
    static const UINT8 empty[NVME_PLAN_BLOCK] = {0};
    if (mode == NVME_PLAN_RESET && !boot_log_equal(readback, empty, sizeof(empty))) {
        print(u"Reset requires an empty Recovery transaction page.\r\n");
        return EFI_NOT_READY;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS transfer(UINT32 mode, const struct qcom_macos_recovery_disk *selected, int legacy) {
    TRY(receive_plan(mode));
    REQUIRE(!legacy || !job.v2);
    mode = job.mode;
    const int onboard = job.v2 && mode == NVME_PLAN_INSTALL;
    TRY(revalidate(selected));
    TRY(require_single_slot(0));
    if (!onboard) TRY(require_idle(mode));
    if (mode != NVME_PLAN_INSTALL) TRY(data_check(1));
    for (UINT32 i = 0; i < job.count; ++i) {
        if (i % 128 == 0 || i == job.commit) {
            print(u"Q8B record ");
            number(i);
            print(u"\r\n");
        }
        TRY(receive_record(i));
    }
    if (!onboard) TRY(data_check(mode == NVME_PLAN_INSTALL));
    if (mode != NVME_PLAN_INSTALL) TRY(verify_gpt());
    TRY(require_single_slot(1));
    TRY(message('R', job.count));
    UINT8 confirmed[32];
    TRY(nvme_tcp_receive(confirmed, sizeof(confirmed)));
    REQUIRE(boot_log_equal(confirmed, approved, sizeof(confirmed)));
    TRY(revalidate(selected));
    TRY(require_single_slot(0));
    if (onboard) {
        TRY(verify_part(job.parts + job.commit - 1));
    } else {
        TRY(require_idle(mode));
        TRY(data_check(0));
    }

    /* Once confirmed, no further network reads. Even if the link disappears,
     * finish and read back EFI, then publish the backup and primary GPT. */
    for (UINT32 i = job.commit; i < job.count; ++i) {
        const struct staged_record *stage = &staged[i - job.commit];
        UINT8 *data = stage->data;
        const struct nvme_part *part = job.parts + i;
        if (stage->zero) {
            data = incoming;
            memset(data, 0, part->size);
        }
        if (data) {
            TRY(write_part(part, data));
        } else {
            TRY(verify_part(part));
        }
    }
    TRY(disk->FlushBlocks(disk));
    TRY(verify_gpt());
    if (onboard) TRY(verify_part(job.parts + job.commit - 1));
    else TRY(data_check(0));
    if (mode == NVME_PLAN_RESET) TRY(require_idle(mode));
    print(u"Q8B written and verified bytes ");
    number(written);
    print(u"\r\n");
    TRY(message('F', job.count));
    TRY(nvme_tcp_send(&written, sizeof(written)));
    if (onboard) print(u"Boot the selected disk to create Data and finish automatically.\r\n");
    if (mode == NVME_PLAN_RESET) print(u"Boot the selected disk to erase and recreate Data.\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS wired(const struct qcom_macos_recovery_disk *selected, UINT32 mode, int legacy,
                        const CHAR16 *source, const CHAR16 *peer, const CHAR16 *digest) {
    EFI_IPv4_ADDRESS local, remote;
    REQUIRE(nvme_address(source, &local) && nvme_address(peer, &remote) &&
            !boot_log_equal(&local, &remote, sizeof(local)) && nvme_parse_hash(digest, approved));
    if (qcom_macos_recovery_slot_target(selected)) return EFI_UNSUPPORTED;
    if (legacy || mode != NVME_PLAN_INSTALL) TRY(require_idle(mode));
    TRY(recovery_gpt_build(bs, selected, &expected_gpt));
    TRY(bs->SetWatchdogTimer(0, 0, 0, NULL));
    if (mode == NVME_PLAN_INSTALL) print(u"Q8B install ");
    else if (mode == NVME_PLAN_UPDATE) print(u"Q8B update ");
    else if (mode == NVME_PLAN_REPAIR) print(u"Q8B repair ");
    else if (mode == NVME_PLAN_RESET) print(u"Q8B reset (erases Data on next boot) ");
    else print(u"Q8B update/repair ");
    hex_digest(approved);
    print(u"\r\n");
    EFI_STATUS result = nvme_tcp_open(system_table, local, remote);
    if (!result) result = transfer(mode, selected, legacy);
    nvme_tcp_close();
    if (result) print(u"Re-probe the selected disk and approve a fresh plan to retry.\r\n");
    return result;
}

#ifndef QCOM_MACOS_RECOVERY
/* UEFI Shell 2.x EFI_SHELL_PARAMETERS_PROTOCOL, first two fields. */
static EFI_GUID shell_guid = {
    0x752f3136, 0x4e16, 0x4fdc, {0xa2, 0x2a, 0xe5, 0xf4, 0x68, 0x12, 0xf4, 0xca}
};
struct shell_parameters {
    CHAR16 **argv;
    UINTN argc;
};

static EFI_STATUS run(EFI_HANDLE image) {
    struct shell_parameters *shell = NULL;
    TRY(bs->HandleProtocol(image, &shell_guid, (void **)&shell));
    struct nvme_shell_request request;
    if (!shell || !nvme_shell_parse(shell->argc, shell->argv, &request)) {
        print(u"QcomMacos-Installer.efi ufs|nvme [install|update|repair|reset BOARD_IP HOST_IP DIGEST]\r\n"
              u"Q8BNvmeInstall.efi [install|update BOARD_IP HOST_IP DIGEST] (J3 V1)\r\n");
        return EFI_INVALID_PARAMETER;
    }
    struct qcom_macos_recovery_disk selected = {0};
    TRY(probe_target(request.ufs, &selected));
    if (!request.mode) return EFI_SUCCESS;
    TRY(require_single_slot(0));
    return wired(&selected, request.mode, request.legacy, request.board, request.host, request.digest);
}
#else
#ifdef QCOM_MACOS_RECOVERY_RESET
static EFI_STATUS reset_target(EFI_HANDLE image, struct qcom_macos_recovery_disk *selected,
                               EFI_FILE_PROTOCOL **marker) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    TRY(bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded));
    REQUIRE(loaded && loaded->DeviceHandle && boot_log_path(bs, loaded->DeviceHandle, &reset_esp));
    struct boot_log_partition parent = reset_esp;
    parent.hd = NULL;
    TRY(probe_target(recovery_ufs_lun0(&parent), selected));

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    TRY(bs->HandleProtocol(loaded->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid, (void **)&fs));
    REQUIRE(fs && fs->OpenVolume);
    EFI_FILE_PROTOCOL *root = NULL;
    TRY(fs->OpenVolume(fs, &root));
    EFI_STATUS status = root->Open(root, marker, u"\\EFI\\Q8B\\CABLE.RDY",
                                   EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    EFI_STATUS close = root->Close(root);
    if (status == EFI_NOT_FOUND) {
        *marker = NULL;
        return close;
    }
    return status ? status : close;
}
#endif

#ifndef QCOM_MACOS_RAM_FASTBOOT
static EFI_STATUS run(EFI_HANDLE image, UINT32 *selected_mode, int *selected_source) {
    TRY(bs->SetWatchdogTimer(0, 0, 0, NULL));
    print(u"Q8B Recovery started\r\n");
#ifndef QCOM_MACOS_RECOVERY_RESET
    print(qcom_macos_slot_manager_machine_ready(system_table) ? u"Q8B A/B board identity present\r\n" :
                                                       u"Q8B A/B board identity unavailable\r\n");
#endif
    for (;;) {
        struct qcom_macos_recovery_disk selected = {0};
        struct qcom_macos_recovery_choice choice;
#ifndef QCOM_MACOS_RECOVERY_RESET
        struct qcom_macos_recovery_disk ufs = {0};
        EFI_STATUS ufs_status = probe_target(1, &ufs);
        EFI_STATUS status = probe_target(0, &selected);
        if (!ufs_status) {
            int which = status ? 2 : qcom_macos_recovery_select_disk(system_table, &selected, &ufs);
            if (which != 1 && which != 2) return EFI_SUCCESS;
            if (which == 2) {
                /* The J3 probe replaced the active Block I/O handle. Reopen
                 * UFS and compare to what the user actually selected. */
                status = probe_target(1, &selected);
                if (!status && !boot_log_equal(selected.fingerprint, ufs.fingerprint, 32))
                    return BOOT_LOG_MEDIA_CHANGED;
            }
        }
        if (!status) status = pending_recovery(&selected.recovery_pending);
        if (!status) status = probe_boot_slots(0, &selected.slot_disk);
#else
        EFI_FILE_PROTOCOL *marker = NULL;
        EFI_STATUS status = reset_target(image, &selected, &marker);
        if (status) {
            if (marker) marker->Close(marker);
            return status;
        }
#endif
        const struct recovery_identity initial = current_identity;
        struct recovery_io io = {target_handle, incoming, readback, blocks, flush_disk, revalidate,
                                 &initial};
#ifdef QCOM_MACOS_RECOVERY_RESET
        if (marker) {
            status = recovery_cable(system_table, image, &marker, &selected, &io);
            if (marker) marker->Close(marker);
            recovery_runtime_close();
            return status;
        }
#endif
        if (!status) selected.installed = recovery_installed(bs, &selected, &io);
#ifdef QCOM_MACOS_RECOVERY_RESET
        int local = status ? QCOM_MACOS_RESET_BLOCKED : recovery_reset_probe(bs, image, &selected, &io);
#else
        int local = recovery_has_files(system_table, image, status ? NULL : &selected, &io);
#endif
        if (!qcom_macos_recovery_menu(system_table, status ? NULL : &selected, local, &choice))
            return EFI_DEVICE_ERROR;
        if (choice.mode == QCOM_MACOS_RECOVERY_EXIT) return EFI_SUCCESS;
        if (choice.mode == QCOM_MACOS_RECOVERY_PROBE) continue;
        *selected_mode = choice.mode;
        *selected_source = local;
        if (status) return status;
        TRY(revalidate(&selected));
#ifdef QCOM_MACOS_RECOVERY_RESET
        EFI_STATUS result = recovery_reset_data(system_table, image, choice.mode, local, &selected, &io);
        recovery_runtime_close();
        return result;
#else
        int pending;
        TRY(pending_recovery(&pending));
        if (pending != selected.recovery_pending) return BOOT_LOG_MEDIA_CHANGED;
        if (choice.mode == QCOM_MACOS_RECOVERY_TCP_INSTALL || choice.mode == QCOM_MACOS_RECOVERY_TCP_UPDATE) {
            UINT32 mode = choice.mode == QCOM_MACOS_RECOVERY_TCP_INSTALL ? NVME_PLAN_INSTALL : WIRED_UPDATE_OR_REPAIR;
            return wired(&selected, mode, 0, choice.local_ip, choice.peer_ip, choice.digest);
        }
        return recovery_local(system_table, image, choice.mode, &selected, &io);
#endif
    }
}
#endif
#endif

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    system_table = system;
    bs = system->BootServices;
    EFI_PHYSICAL_ADDRESS address;
    UINTN pages = 2 * NVME_CHUNK / 4096;
    TRY(bs->AllocatePages(AllocateAnyPages, EfiLoaderData, pages, &address));
    incoming = (UINT8 *)(uintptr_t)address;
    readback = incoming + NVME_CHUNK;
#ifdef QCOM_MACOS_RAM_FASTBOOT
    const struct recovery_io io = {
        .buffer = incoming, .readback = readback, .transfer = blocks,
        .flush = flush_disk, .revalidate = revalidate, .identity = &current_identity,
    };
    EFI_STATUS result = ram_fastboot(system, &io, probe_target);
#elif defined(QCOM_MACOS_RECOVERY)
    UINT32 mode = QCOM_MACOS_RECOVERY_EXIT;
    int local = 0;
    EFI_STATUS result = run(image, &mode, &local);
#else
    EFI_STATUS result = run(image);
#endif
    for (UINTN i = 0; i < MAX_BUFFERED; ++i) {
        if (staged[i].data) bs->FreePages((UINTN)staged[i].data, staged[i].pages);
    }
    bs->FreePages(address, pages);
#if defined(QCOM_MACOS_RECOVERY) && !defined(QCOM_MACOS_RAM_FASTBOOT)
    qcom_macos_recovery_result(system, mode, local, result);
#endif
    print(u"Q8B result ");
    number(result);
    print(u"\r\n");
    return result;
}
