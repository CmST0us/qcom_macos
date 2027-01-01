/* UEFI Recovery owns local disk selection. The standalone TCP installer
 * accepts only its original J3 plan and defaults to discovery. */
#include "nvme_install.h"
#include "nvme_tcp.h"
#ifdef Q8B_RECOVERY
#include "../recovery/storage.h"
#include "../recovery/runtime.h"
#include "../recovery/ufs_target.h"
#ifdef Q8B_RAM_FASTBOOT
#include "../fastboot/ram_install.h"
#elif !defined(Q8B_RECOVERY_RESET)
#include "../loader/slot_manager.h"
#endif
#endif

#define TRY(call) do { EFI_STATUS status_ = (call); if (status_) return status_; } while (0)
#define REQUIRE(condition) do { if (!(condition)) return EFI_INVALID_PARAMETER; } while (0)

enum { IO_LIMIT = 256 * 1024, MAX_BUFFERED = 64 + 2 };  /* ESP, backup GPT, main GPT */
static EFI_SYSTEM_TABLE *system_table;
static EFI_BOOT_SERVICES *bs;
static EFI_BLOCK_IO_PROTOCOL *disk;
static EFI_BLOCK_IO_MEDIA media;
#ifdef Q8B_RECOVERY
static EFI_HANDLE target_handle;
static UINT32 target_nsid;
static int target_ufs;
#ifdef Q8B_RECOVERY_RESET
static struct boot_log_partition reset_esp;
#endif
static struct recovery_identity current_identity;
static CHAR16 target_model[41];
#endif
static UINT8 *incoming, *readback;
static UINT64 data_pages, data_lba, written;
static UINT8 fingerprint[32], approved[32], data_header[NVME_PLAN_BLOCK];
static struct {
    struct nvme_plan_header header;
    struct nvme_part parts[NVME_PART_MAX];
} plan;

struct staged_record {
    UINT8 *data;
    UINTN pages;
};
static struct staged_record staged[MAX_BUFFERED];

extern void nvme_digest(const void *src, UINTN bytes, UINT8 out[32]);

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
    UINT8 actual[32];
    nvme_digest(data, length, actual);
    return boot_log_equal(actual, expected, sizeof(actual));
}

static int same_disk(void) {
    const EFI_BLOCK_IO_MEDIA *current = disk->Media;
    return current && current->MediaPresent && !current->LogicalPartition && !current->ReadOnly &&
           current->MediaId == media.MediaId && current->BlockSize == media.BlockSize &&
           current->LastBlock == media.LastBlock && current->IoAlign == media.IoAlign;
}

static EFI_STATUS blocks(UINT64 lba, UINT32 length, UINT8 *buffer, int writing) {
    REQUIRE(length && length <= NVME_CHUNK && length % media.BlockSize == 0 &&
            lba <= media.LastBlock && length / media.BlockSize <= media.LastBlock + 1 - lba);
#ifdef Q8B_RECOVERY_RESET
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

/* Legacy wired plans and prebuilt Data images do not own the Recovery
 * transaction page. Publishing one over a pending job would strand it. */
static EFI_STATUS pending_recovery(int *pending) {
    const UINT64 lba = Q8B_RECOVERY_TXN_BLOCK * (NVME_PLAN_BLOCK / media.BlockSize);
    TRY(blocks(lba, NVME_PLAN_BLOCK, readback, 0));
    *pending = boot_log_equal(readback, Q8B_RECOVERY_MAGIC, sizeof(Q8B_RECOVERY_MAGIC) - 1);
    return EFI_SUCCESS;
}

static EFI_STATUS read_part(const struct nvme_part *part) {
    return blocks(part->lba, part->size, readback, 0);
}

static EFI_STATUS verify_part(const struct nvme_part *part) {
    TRY(read_part(part));
    return matches(readback, part->size, part->sha) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static EFI_STATUS write_part(const struct nvme_part *part, UINT8 *data) {
    REQUIRE(nvme_plan_write_op(part->op) && matches(data, part->size, part->sha));
    TRY(blocks(part->lba, part->size, data, 1));
    TRY(disk->FlushBlocks(disk));
    TRY(read_part(part));
    if (!boot_log_equal(readback, data, part->size)) return EFI_DEVICE_ERROR;
    written += part->size;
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
#ifdef Q8B_RECOVERY_RESET
        if (candidate.hd || candidate.parent_bytes != reset_esp.parent_bytes ||
            !boot_log_same_parent(candidate.path, &reset_esp)) continue;
#endif
#ifdef Q8B_RECOVERY
        const int matches_target = target_ufs ? recovery_ufs_lun0(&candidate)
                                              : nvme_j3_namespace(&candidate, &nsid);
#else
        const int matches_target = nvme_j3_namespace(&candidate, &nsid);
#endif
        if (!matches_target) continue;
        target = candidate;
        ++found;
    }
    bs->FreePool(handles);
    if (found != 1) return EFI_NOT_FOUND;
#ifdef Q8B_RECOVERY
    target_handle = target.handle;
    target_nsid = nsid;
#endif
    TRY(bs->HandleProtocol(target.handle, (EFI_GUID *)&gEfiBlockIoProtocolGuid, (void **)&disk));
    REQUIRE(disk && disk->Media && disk->ReadBlocks && disk->WriteBlocks && disk->FlushBlocks);
    media = *disk->Media;
    UINT32 sector = media.BlockSize;
    REQUIRE(same_disk() && (sector == 512 || sector == 4096) && media.LastBlock < UINT64_MAX / sector);
#ifdef Q8B_RECOVERY
    if (target_ufs && (sector != NVME_PLAN_BLOCK || media.RemovableMedia || media.LastBlock > UINT32_MAX))
        return EFI_UNSUPPORTED;
#endif
    REQUIRE(media.IoAlign <= 4096 && !(media.IoAlign & (media.IoAlign - 1)));
    UINT64 sectors = media.LastBlock + 1;
    UINT64 full_mib = sectors / ((1 << 20) / sector);
    UINT64 first = q8b_full[Q8B_DATA].first_4k;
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
#ifdef Q8B_RECOVERY
    memset(&current_identity, 0, sizeof(current_identity));
    memset(target_model, 0, sizeof(target_model));
    EFI_STATUS status;
    if (target_ufs) {
        TRY(recovery_ufs_identify(bs, &target, current_identity.controller, target_model));
        memcpy(identity.serial, current_identity.controller, sizeof(identity.serial));
        status = EFI_SUCCESS;
    } else {
        status = nvme_probe_info(bs, &target, identity.serial, &temperature, target_model);
        if (!status) nvme_digest(identity.serial, sizeof(identity.serial), current_identity.controller);
    }
#else
    EFI_STATUS status = nvme_probe_controller(bs, &target, identity.serial, &temperature);
#endif
    if (status) {
        /* A namespace without EUI-64 needs a successful Identify Controller. */
        UINT64 eui;
        __builtin_memcpy(&eui, (const UINT8 *)target.path + target.parent_bytes - 8, sizeof(eui));
        if (status != EFI_NOT_FOUND || !eui || eui == UINT64_MAX) return status;
        memset(identity.serial, 0, sizeof(identity.serial));
        print(u"J3 using namespace EUI-64\r\n");
    }
    nvme_digest(target.path, target.parent_bytes, identity.path);
    UINT32 backup = BOOT_GPT_BYTES + sector;
    TRY(blocks(0, backup + sector, readback, 0));
    nvme_digest(readback, backup + sector, identity.primary);
    TRY(blocks(sectors - backup / sector, backup, readback, 0));
    nvme_digest(readback, backup, identity.backup);
#ifdef Q8B_RECOVERY
    memcpy(current_identity.primary, identity.primary, 32);
    memcpy(current_identity.backup, identity.backup, 32);
#endif
    nvme_digest(&identity, sizeof(identity), fingerprint);
    memset(&identity, 0, sizeof(identity));
#ifdef Q8B_RECOVERY
    if (target_ufs) {
        print(u"UFS LUN 0");
        print(u" 4 KiB blocks ");
        number(sectors);
        print(u"\r\n");
        return EFI_SUCCESS;
    }
#endif
    print(u"Q8B J3 NSID ");
    number(nsid);
    if (temperature) {
        print(u" SMART K ");
        number(temperature);
    }
    print(u"\r\n--disk ");
    number(sector);
    print(u":");
    number(sectors);
    print(u":");
    hex_digest(fingerprint);
    print(u"\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS message(UINT32 kind, UINT32 index) {
    UINT32 words[] = {kind, index};
    return nvme_tcp_send(words, sizeof(words));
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
    REQUIRE(plan.header.mode == mode && plan.header.count <= NVME_PART_MAX &&
            bytes == sizeof(plan.header) + plan.header.count * sizeof(struct nvme_part) &&
            boot_log_equal(plan.header.fingerprint, fingerprint, sizeof(fingerprint)) &&
            nvme_plan_valid(&plan.header, plan.parts, media.BlockSize, media.LastBlock + 1) &&
            plan.header.count - plan.header.commit <= MAX_BUFFERED);
    print(u"Q8B approved records ");
    number(plan.header.count);
    print(u"\r\n");
    return EFI_SUCCESS;
}

static EFI_STATUS receive_record(UINT32 index) {
    const struct nvme_part *part = plan.parts + index;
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
    if (index >= plan.header.commit) {
        struct staged_record *stage = &staged[index - plan.header.commit];
        EFI_PHYSICAL_ADDRESS address;
        stage->pages = (part->size + 4095) / 4096;
        TRY(bs->AllocatePages(AllocateAnyPages, EfiLoaderData, stage->pages, &address));
        data = stage->data = (UINT8 *)(uintptr_t)address;
    }
    if (part->op == NVME_PLAN_ZERO) {
        memset(data, 0, part->size);
    } else {
        TRY(message('D', index));
        TRY(nvme_tcp_receive(data, part->size));
    }
    if (index < plan.header.commit) {
        if (part->lba == data_lba && part->op == NVME_PLAN_WRITE)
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
    UINT32 base = plan.header.mode == NVME_PLAN_UPDATE ? 0 : plan.header.count - 2;
    TRY(verify_part(plan.parts + base));
    return verify_part(plan.parts + base + 1);
}

static EFI_STATUS transfer(UINT32 mode) {
    TRY(receive_plan(mode));
    if (mode == NVME_PLAN_UPDATE) TRY(data_check(1));
    for (UINT32 i = 0; i < plan.header.count; ++i) {
        if (i % 128 == 0 || i == plan.header.commit) {
            print(u"Q8B record ");
            number(i);
            print(u"\r\n");
        }
        TRY(receive_record(i));
    }
    TRY(data_check(mode == NVME_PLAN_INSTALL));
    if (mode == NVME_PLAN_UPDATE) TRY(verify_gpt());
    TRY(message('R', plan.header.count));
    UINT8 confirmed[32];
    TRY(nvme_tcp_receive(confirmed, sizeof(confirmed)));
    REQUIRE(boot_log_equal(confirmed, approved, sizeof(confirmed)));

    /* Once confirmed, no further network reads. Even if the link disappears,
     * finish and read back EFI, then publish the backup and primary GPT. */
    for (UINT32 i = plan.header.commit; i < plan.header.count; ++i) {
        UINT8 *data = staged[i - plan.header.commit].data;
        const struct nvme_part *part = plan.parts + i;
        if (data) {
            TRY(write_part(part, data));
        } else {
            TRY(verify_part(part));
        }
    }
    TRY(disk->FlushBlocks(disk));
    TRY(verify_gpt());
    TRY(data_check(0));
    print(u"Q8B written and verified bytes ");
    number(written);
    print(u"\r\n");
    TRY(message('F', plan.header.count));
    return nvme_tcp_send(&written, sizeof(written));
}

static EFI_STATUS wired(UINT32 mode, const CHAR16 *source, const CHAR16 *peer, const CHAR16 *digest) {
    EFI_IPv4_ADDRESS local, remote;
    REQUIRE(nvme_address(source, &local) && nvme_address(peer, &remote) &&
            !boot_log_equal(&local, &remote, sizeof(local)) && nvme_parse_hash(digest, approved));
    int pending;
    TRY(pending_recovery(&pending));
    if (pending) {
        print(u"Recovery pending. Reopen the original installer or Reset Data tool.\r\n");
        return EFI_NOT_READY;
    }
    TRY(bs->SetWatchdogTimer(0, 0, 0, NULL));
    print(mode == NVME_PLAN_INSTALL ? u"Q8B install " : u"Q8B update ");
    hex_digest(approved);
    print(u"\r\n");
    EFI_STATUS result = nvme_tcp_open(system_table, local, remote);
    if (!result) result = transfer(mode);
    nvme_tcp_close();
    return result;
}

#ifndef Q8B_RECOVERY
/* UEFI Shell 2.x EFI_SHELL_PARAMETERS_PROTOCOL, first two fields. */
static EFI_GUID shell_guid = {
    0x752f3136, 0x4e16, 0x4fdc, {0xa2, 0x2a, 0xe5, 0xf4, 0x68, 0x12, 0xf4, 0xca}
};
struct shell_parameters {
    CHAR16 **argv;
    UINTN argc;
};

static int word(const CHAR16 *text, const CHAR16 *literal) {
    while (*literal && *text == *literal) {
        ++text;
        ++literal;
    }
    return *literal == 0 && *text == 0;
}

static EFI_STATUS run(EFI_HANDLE image) {
    TRY(identify());
    struct shell_parameters *shell = NULL;
    TRY(bs->HandleProtocol(image, &shell_guid, (void **)&shell));
    if (shell->argc == 1) return EFI_SUCCESS;
    REQUIRE(shell->argc == 5);
    CHAR16 **args = shell->argv;
    UINT32 mode;
    if (word(args[1], u"install")) mode = NVME_PLAN_INSTALL;
    else if (word(args[1], u"update")) mode = NVME_PLAN_UPDATE;
    else return EFI_INVALID_PARAMETER;
    return wired(mode, args[2], args[3], args[4]);
}
#else
static EFI_STATUS flush_disk(void) {
    return same_disk() ? disk->FlushBlocks(disk) : BOOT_LOG_MEDIA_CHANGED;
}

static EFI_STATUS revalidate(const struct q8b_recovery_disk *selected) {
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

static EFI_STATUS probe_target(int ufs, struct q8b_recovery_disk *selected) {
    target_ufs = ufs;
    TRY(identify());
    selected->ufs = ufs;
    selected->nsid = target_nsid;
    selected->sector = media.BlockSize;
    selected->sectors = media.LastBlock + 1;
    selected->data_blocks = data_pages;
    memcpy(selected->fingerprint, fingerprint, 32);
    memcpy(selected->model, target_model, sizeof(target_model));
    return EFI_SUCCESS;
}

#ifdef Q8B_RECOVERY_RESET
static EFI_STATUS reset_target(EFI_HANDLE image, struct q8b_recovery_disk *selected,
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
    if (status == EFI_NOT_FOUND && !selected->ufs) {
        *marker = NULL;
        return close;
    }
    return status ? status : close;
}
#endif

#ifndef Q8B_RAM_FASTBOOT
static EFI_STATUS run(EFI_HANDLE image, UINT32 *selected_mode, int *selected_source) {
    TRY(bs->SetWatchdogTimer(0, 0, 0, NULL));
    print(u"Q8B Recovery started\r\n");
#ifndef Q8B_RECOVERY_RESET
    print(q8b_slot_manager_machine_ready(system_table) ? u"Q8B A/B board identity present\r\n" :
                                                       u"Q8B A/B board identity unavailable\r\n");
#endif
    for (;;) {
        struct q8b_recovery_disk selected = {0};
        struct q8b_recovery_choice choice;
#ifndef Q8B_RECOVERY_RESET
        struct q8b_recovery_disk ufs = {0};
        EFI_STATUS ufs_status = probe_target(1, &ufs);
        EFI_STATUS status = probe_target(0, &selected);
        if (!ufs_status) {
            int which = status ? 2 : q8b_recovery_select_disk(system_table, &selected, &ufs);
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
#ifdef Q8B_RECOVERY_RESET
        if (marker) {
            status = recovery_cable(system_table, image, &marker, &selected, &io);
            if (marker) marker->Close(marker);
            recovery_runtime_close();
            return status;
        }
#endif
        if (!status) selected.installed = recovery_installed(bs, &selected, &io);
#ifdef Q8B_RECOVERY_RESET
        int local = status ? Q8B_RESET_BLOCKED : recovery_reset_probe(bs, image, &selected, &io);
#else
        int local = recovery_has_files(system_table, image, status ? NULL : &selected, &io);
#endif
        if (!q8b_recovery_menu(system_table, status ? NULL : &selected, local, &choice))
            return EFI_DEVICE_ERROR;
        if (choice.mode == Q8B_RECOVERY_EXIT) return EFI_SUCCESS;
        if (choice.mode == Q8B_RECOVERY_PROBE) continue;
        *selected_mode = choice.mode;
        *selected_source = local;
        if (status) return status;
        TRY(revalidate(&selected));
#ifdef Q8B_RECOVERY_RESET
        EFI_STATUS result = recovery_reset_data(system_table, image, choice.mode, local, &selected, &io);
        recovery_runtime_close();
        return result;
#else
        if (choice.mode == Q8B_RECOVERY_TCP_INSTALL || choice.mode == Q8B_RECOVERY_TCP_UPDATE) {
            if (selected.ufs) return EFI_UNSUPPORTED;
            UINT32 mode = choice.mode == Q8B_RECOVERY_TCP_INSTALL ? NVME_PLAN_INSTALL : NVME_PLAN_UPDATE;
            return wired(mode, choice.local_ip, choice.peer_ip, choice.digest);
        }
        int pending;
        TRY(pending_recovery(&pending));
        if (pending != selected.recovery_pending) return BOOT_LOG_MEDIA_CHANGED;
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
#ifdef Q8B_RAM_FASTBOOT
    const struct recovery_io io = {
        .buffer = incoming, .readback = readback, .transfer = blocks,
        .flush = flush_disk, .revalidate = revalidate, .identity = &current_identity,
    };
    EFI_STATUS result = ram_fastboot(system, &io, probe_target);
#elif defined(Q8B_RECOVERY)
    UINT32 mode = Q8B_RECOVERY_EXIT;
    int local = 0;
    EFI_STATUS result = run(image, &mode, &local);
#else
    EFI_STATUS result = run(image);
#endif
    for (UINTN i = 0; i < MAX_BUFFERED; ++i) {
        if (staged[i].data) bs->FreePages((UINTN)staged[i].data, staged[i].pages);
    }
    bs->FreePages(address, pages);
#if defined(Q8B_RECOVERY) && !defined(Q8B_RAM_FASTBOOT)
    q8b_recovery_result(system, mode, local, result);
#endif
    print(u"Q8B result ");
    number(result);
    print(u"\r\n");
    return result;
}
