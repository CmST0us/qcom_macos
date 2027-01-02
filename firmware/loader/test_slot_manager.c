// SPDX-License-Identifier: MIT
/* Host-only sparse J3 fixture. Exercise the actual FAT walker, QBS1 state
 * machine, Recovery update coordinator and EFI entry point. The payload
 * parser and DarwinBoot handoff have their own test_slot_payload fixture. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "slot_manager.h"
#include "slot_extents.h"
#include "slot_payload.h"
#include "../recovery/layout.h"
#include "../recovery/slot_update.h"
#include "../../board/package/QcomMacosBootHealth.h"

EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system);

enum {
    BLOCK = 4096, MIB = 1 << 20, DATA = (32 + 2 * 1024) * 512,
    PAGE0 = DATA + 3 * BLOCK, SLOT0 = PAGE0 + 2 * BLOCK, SLOT1 = SLOT0 + QCOM_MACOS_SLOT_BYTES,
    NSID = 7, CAPACITY_MIB = 17350, LOG_4K = (CAPACITY_MIB - 33) * 256
};

#pragma pack(push, 1)
struct route {
    EFI_DEVICE_PATH_PROTOCOL vendor;
    EFI_GUID wrapper;
    EFI_DEVICE_PATH_PROTOCOL root;
    UINT32 hid, uid;
    UINT8 pci[12];
};
struct namespace_path {
    struct route route;
    EFI_DEVICE_PATH_PROTOCOL ns;
    UINT32 nsid;
    UINT64 eui;
};
#pragma pack(pop)

struct device {
    EFI_DEVICE_PATH_PROTOCOL *path;
    EFI_BLOCK_IO_MEDIA media;
    EFI_BLOCK_IO_PROTOCOL io;
};

static struct device disk, esp, controller;
static struct { struct route route; EFI_DEVICE_PATH_PROTOCOL end; } controller_path;
static struct { struct namespace_path path; EFI_DEVICE_PATH_PROTOCOL end; } disk_path;
static struct {
    struct namespace_path path;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
} esp_path;
static EFI_LOADED_IMAGE_PROTOCOL image, child;
static EFI_SYSTEM_TABLE system_table;
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs;
static EFI_FILE_PROTOCOL usb_root, usb_file;
static EFI_BOOT_SERVICES services;

enum fault {
    NONE, DUPLICATE_DISK, NO_CONTROLLER, PENDING_RECOVERY, BAD_LOG, TORN_SEED, LOST_FLUSH,
    FAIL_PAYLOAD, WRONG_TAIL, WRONG_CHILD, CHANGE_MEDIA, DIRTY_B, BAD_SYSTEM,
    NO_FS, VOLUME_ERROR, NO_KERNEL, NO_DTB, NO_INITRD, EMPTY_DTB, INITRD_DIRECTORY,
    SHORT_INFO, INFO_ERROR, FILE_CLOSE_ERROR, NO_PATH_POOL, LOAD_ERROR, NO_CHILD,
    NO_CHILD_PROTOCOL, ROOT_CLOSE_ERROR, START_ERROR
};

static struct {
    enum fault fault;
    struct recovery_gpt gpt;
    UINT8 nxsb[BLOCK], log[BLOCK], metadata[PAGE0], serial[20];
    UINT8 smbios[24], records[33];
    EFI_CONFIGURATION_TABLE config;
    struct qcom_macos_slot_page page[2];
    struct qcom_macos_slot_choice boot;
    struct qcom_macos_slot_binding binding;
    UINT64 counter, ticket;
    UINT8 release[2], incoming;
    UINTN position, written, compared;
    unsigned pools, page_writes, flushes, launches, loads, rescues, unloads, key;
    unsigned reads, root_open, file_open, assets;
    unsigned target;
} f;

static void put16(UINT8 *p, UINT16 value) { memcpy(p, &value, 2); }
static void put32(UINT8 *p, UINT32 value) { memcpy(p, &value, 4); }
static void put64(UINT8 *p, UINT64 value) { memcpy(p, &value, 8); }

static EFI_STATUS crc(const void *data, UINTN bytes, UINT32 *out) {
    *out = qcom_macos_health_crc(data, (unsigned)bytes);
    return EFI_SUCCESS;
}

/* Substitute the pinned hash for our small System fixture. Other inputs
 * remain sensitive to every byte of the UUID, path and disk identity. */
void nvme_digest(const void *data, UINTN bytes, UINT8 out[32]) {
    static const UINT8 manifest[] = {
        0xd9,0x3a,0x00,0xb5,0x89,0xd6,0x4b,0x7e,0x07,0x57,0xaa,0x40,0x28,0x8a,0xaa,0x92,
        0x7a,0x53,0x64,0x38,0x2e,0xc5,0xa0,0xdd,0x08,0xfa,0xa3,0x62,0x9d,0x9a,0x7d,0x8b
    };
    if (bytes == BLOCK && !memcmp(data, "SHNGROOT", 8)) memcpy(out, manifest, 32);
    else {
        memset(out, 0, 32);
        put32(out, qcom_macos_health_crc(data, (unsigned)bytes));
    }
}

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN bytes, void **out) {
    assert(type == EfiLoaderData && bytes);
    if (f.fault == NO_PATH_POOL) return EFI_OUT_OF_RESOURCES;
    *out = malloc(bytes);
    assert(*out);
    ++f.pools;
    return EFI_SUCCESS;
}

static EFI_STATUS release_pool(void *buffer) {
    assert(f.pools && buffer);
    free(buffer);
    --f.pools;
    return EFI_SUCCESS;
}

static EFI_STATUS count(UINT64 *out) {
    *out = ++f.counter;
    return EFI_SUCCESS;
}

static EFI_STATUS identify(EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL *pass, UINT32 nsid,
                           EFI_NVM_EXPRESS_PASS_THRU_COMMAND_PACKET *packet, EFI_EVENT event) {
    assert(pass && !event && !((uintptr_t)packet->TransferBuffer % 4096));
    if (nsid == UINT32_MAX) return EFI_UNSUPPORTED; /* optional SMART */
    assert(!nsid && packet->NvmeCmd->Cdw0.Opcode == 6 && packet->NvmeCmd->Cdw10 == 1);
    assert(packet->TransferLength == 4096);
    memcpy((UINT8 *)packet->TransferBuffer + 4, f.serial, 20);
    packet->NvmeCompletion->DW3 = 0;
    return EFI_SUCCESS;
}

static EFI_NVM_EXPRESS_PASS_THRU_MODE mode = {.IoAlign = BLOCK};
static EFI_NVM_EXPRESS_PASS_THRU_PROTOCOL pass = {.Mode = &mode, .PassThru = identify};

static EFI_STATUS handle(EFI_HANDLE h, EFI_GUID *guid, void **out) {
    if (h == &child && f.fault == NO_CHILD_PROTOCOL) return EFI_NOT_FOUND;
    if (h == &esp && f.fault == NO_FS && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid)) return EFI_NOT_FOUND;
    if (guid_eq(guid, &gEfiLoadedImageProtocolGuid) && (h == &image || h == &child)) *out = h;
    else if (guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid) && h == &esp) *out = &fs;
    else if (guid_eq(guid, &gEfiNvmExpressPassThruProtocolGuid) && h == &controller) *out = &pass;
    else if (h != &disk && h != &esp && h != &controller) return EFI_NOT_FOUND;
    else if (guid_eq(guid, &gEfiDevicePathProtocolGuid)) *out = ((struct device *)h)->path;
    else if (guid_eq(guid, &gEfiBlockIoProtocolGuid)) *out = &((struct device *)h)->io;
    else return EFI_NOT_FOUND;
    return EFI_SUCCESS;
}

static EFI_STATUS locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                          UINTN *size, EFI_HANDLE **out) {
    assert(type == ByProtocol && !key);
    if (guid_eq(guid, &gEfiNvmExpressPassThruProtocolGuid)) {
        if (f.fault == NO_CONTROLLER) return EFI_NOT_FOUND;
        *size = 1;
        allocate(EfiLoaderData, sizeof(EFI_HANDLE), (void **)out);
        (*out)[0] = &controller;
    } else {
        assert(guid_eq(guid, &gEfiBlockIoProtocolGuid));
        *size = f.fault == DUPLICATE_DISK ? 3 : 2;
        EFI_HANDLE devices[] = {&disk, &esp, &disk};
        allocate(EfiLoaderData, sizeof devices, (void **)out);
        memcpy(*out, devices, sizeof devices);
    }
    return EFI_SUCCESS;
}

static EFI_STATUS read_blocks(EFI_BLOCK_IO_PROTOCOL *io, UINT32 id, UINT64 lba,
                              UINTN bytes, void *data) {
    assert(io == &disk.io && id == disk.media.MediaId && !((uintptr_t)data % disk.media.IoAlign));
    ++f.reads;
    UINT32 sector = disk.media.BlockSize;
    UINT64 offset = lba * sector;
    if (offset < f.gpt.primary_bytes && bytes <= f.gpt.primary_bytes - offset) {
        memcpy(data, f.gpt.primary + offset, bytes);
    } else if (lba == f.gpt.backup_lba && bytes == f.gpt.backup_bytes) {
        memcpy(data, f.gpt.backup, bytes);
    } else if (lba == disk.media.LastBlock && bytes == sector) {
        memcpy(data, f.gpt.backup + BOOT_GPT_BYTES, sector);
    } else if (lba == f.gpt.edges[QCOM_MACOS_DATA] - BLOCK / sector && bytes == BLOCK) {
        memset(data, 0, bytes);
        if (f.fault == PENDING_RECOVERY) memcpy(data, "Q8BREC01", 8);
    } else if (lba == f.gpt.edges[QCOM_MACOS_LOG] && bytes == BLOCK) {
        if (f.fault == BAD_LOG) return EFI_DEVICE_ERROR;
        memcpy(data, f.log, bytes);
    } else if (lba == f.gpt.edges[QCOM_MACOS_DATA] && bytes == BLOCK) {
        memcpy(data, f.nxsb, bytes);
    } else if (lba == f.gpt.edges[QCOM_MACOS_SYSTEM] && bytes == BLOCK) {
        memset(data, 0, bytes);
        if (f.fault != BAD_SYSTEM) memcpy(data, "SHNGROOT", 8);
    } else {
        assert(offset >= MIB && offset + bytes <= MIB + QCOM_MACOS_SLOT_ESP_BYTES);
        offset -= MIB;
        if (offset + bytes <= sizeof f.metadata) {
            memcpy(data, f.metadata + offset, bytes);
            if (f.fault == CHANGE_MEDIA) ++esp.media.MediaId;
        } else if (offset == PAGE0 || offset == PAGE0 + BLOCK) {
            assert(bytes == BLOCK);
            memcpy(data, &f.page[(offset - PAGE0) / BLOCK], bytes);
        } else {
            unsigned slot = offset >= SLOT1;
            UINT64 start = slot ? SLOT1 : SLOT0;
            assert(offset >= start && offset + bytes <= start + QCOM_MACOS_SLOT_BYTES);
            memset(data, f.release[slot], bytes);
            if (f.written == QCOM_MACOS_SLOT_BYTES) {
                assert(slot == f.target && offset == start + f.compared && f.flushes);
                f.compared += bytes;
            }
            if ((f.fault == WRONG_TAIL || f.fault == DIRTY_B) &&
                offset + bytes == start + QCOM_MACOS_SLOT_BYTES) ((UINT8 *)data)[bytes - 1] ^= 1;
        }
    }
    return EFI_SUCCESS;
}

static EFI_STATUS write_blocks(EFI_BLOCK_IO_PROTOCOL *io, UINT32 id, UINT64 lba,
                               UINTN bytes, void *data) {
    assert(io == &disk.io && id == disk.media.MediaId && !((uintptr_t)data % disk.media.IoAlign));
    UINT64 offset = lba * disk.media.BlockSize - MIB;
    if (offset == PAGE0 || offset == PAGE0 + BLOCK) {
        assert(bytes == BLOCK);
        if (f.written) assert(f.compared == QCOM_MACOS_SLOT_BYTES);
        ++f.page_writes;
        if (f.fault == TORN_SEED) {
            assert(offset == PAGE0);
            memcpy(f.page, data, 512);
            return EFI_DEVICE_ERROR;
        }
        memcpy(&f.page[(offset - PAGE0) / BLOCK], data, bytes);
    } else {
        assert(f.target <= 1 && offset == (f.target ? SLOT1 : SLOT0) + f.written);
        assert(bytes && bytes <= QCOM_MACOS_SLOT_BYTES - f.written);
        assert(((UINT8 *)data)[0] == f.incoming && ((UINT8 *)data)[bytes - 1] == f.incoming);
        if (f.fault == FAIL_PAYLOAD && f.written) return EFI_DEVICE_ERROR;
        f.written += bytes;
        if (f.written == QCOM_MACOS_SLOT_BYTES) f.release[f.target] = f.incoming;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS flush(EFI_BLOCK_IO_PROTOCOL *io) {
    assert(io == &disk.io);
    ++f.flushes;
    return f.fault == LOST_FLUSH ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS usb_close(EFI_FILE_PROTOCOL *file) {
    assert(f.root_open);
    if (file == &usb_file) {
        assert(f.file_open);
        f.file_open = 0;
        return f.fault == FILE_CLOSE_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    assert(file == &usb_root && !f.file_open);
    f.root_open = 0;
    return f.fault == ROOT_CLOSE_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS usb_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(file == &usb_file && f.file_open && guid_eq(guid, &gEfiFileInfoGuid));
    assert(*size >= sizeof(EFI_FILE_INFO));
    if (f.fault == INFO_ERROR) return EFI_DEVICE_ERROR;
    EFI_FILE_INFO info = {.Size = sizeof info, .FileSize = MIB};
    if (f.assets == 2 && f.fault == EMPTY_DTB) info.FileSize = 0;
    if (f.assets == 3 && f.fault == INITRD_DIRECTORY) info.Attribute = EFI_FILE_DIRECTORY;
    memcpy(buffer, &info, sizeof info);
    *size = f.fault == SHORT_INFO ? offsetof(EFI_FILE_INFO, Attribute) : sizeof info;
    return EFI_SUCCESS;
}

/* This ESP exposes only the three public rescue files, read-only. */
static EFI_STATUS usb_open(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **file, CHAR16 *path,
                           UINT64 mode, UINT64 attrs) {
    static const struct { const CHAR16 *name; enum fault missing; } assets[] = {
        {u"\\EFI\\Q8B\\usb.efi", NO_KERNEL},
        {u"\\EFI\\Q8B\\usb.dtb", NO_DTB},
        {u"\\EFI\\Q8B\\usb.cpio.gz", NO_INITRD}
    };
    assert(root == &usb_root && f.root_open && !f.file_open && mode == EFI_FILE_MODE_READ && !attrs);
    assert(f.assets < sizeof assets / sizeof assets[0]);
    const CHAR16 *expected = assets[f.assets].name;
    for (unsigned i = 0; ; ++i) {
        assert(path[i] == expected[i]);
        if (!expected[i]) break;
    }
    if (f.fault == assets[f.assets].missing) return EFI_NOT_FOUND;
    ++f.assets;
    f.file_open = 1;
    usb_file = (EFI_FILE_PROTOCOL){.GetInfo = usb_info, .Close = usb_close};
    *file = &usb_file;
    return EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume, EFI_FILE_PROTOCOL **root) {
    assert(volume == &fs && !f.root_open && (f.key == 'f' || f.key == 'F'));
    if (f.fault == VOLUME_ERROR) return EFI_DEVICE_ERROR;
    f.root_open = 1;
    f.assets = 0;
    usb_root = (EFI_FILE_PROTOCOL){.Open = usb_open, .Close = usb_close};
    *root = &usb_root;
    return EFI_SUCCESS;
}

static struct qcom_macos_slot_payload payload(UINT8 version) {
    struct qcom_macos_slot_payload p = {.release = version, .sha256 = {version}};
    memcpy(p.build, qcom_macos_slot_build, sizeof p.build);
    return p;
}

EFI_STATUS qcom_macos_slot_inspect(const void *data, UINTN bytes, struct qcom_macos_slot_payload *out) {
    assert(data && bytes == QCOM_MACOS_SLOT_BYTES && ((const UINT8 *)data)[0] == f.incoming);
    *out = payload(f.incoming);
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_read(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume,
                         unsigned slot, struct qcom_macos_slot_payload *out) {
    assert(f.key != 'f' && f.key != 'F');
    assert(bs == &services && volume == &fs && slot < 2);
    *out = payload(f.release[slot]);
    return f.release[slot] ? EFI_SUCCESS : EFI_INVALID_PARAMETER;
}

EFI_STATUS qcom_macos_slot_verify(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume,
                           unsigned slot, const struct qcom_macos_slot_payload *expected) {
    struct qcom_macos_slot_payload actual;
    if (qcom_macos_slot_read(bs, volume, slot, &actual) || memcmp(&actual, expected, sizeof actual))
        return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_boot(EFI_SYSTEM_TABLE *system, EFI_HANDLE loader, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume,
                         const struct qcom_macos_slot_binding *binding, const struct qcom_macos_slot_choice *choice,
                         UINT32 nsid, UINT64 attempt) {
    assert(system == &system_table && loader == &image && volume == &fs && nsid == NSID);
    assert(attempt && (!choice->attempt || attempt == choice->attempt));
    assert(binding->log_first_4k == LOG_4K && choice->slot < 2);
    assert(choice->payload.release == f.release[choice->slot]);
    f.binding = *binding;
    f.boot = *choice;
    f.ticket = attempt;
    ++f.launches;
    return EFI_TIMEOUT;
}

static EFI_STATUS read_key(EFI_SIMPLE_TEXT_INPUT_PROTOCOL *input, EFI_INPUT_KEY *key) {
    assert(input == system_table.ConIn);
    *key = (EFI_INPUT_KEY){.UnicodeChar = f.key ? f.key : '\r'};
    return EFI_SUCCESS;
}

static EFI_STATUS load(BOOLEAN policy, EFI_HANDLE parent, void *path, void *src, UINTN length,
                       EFI_HANDLE *out) {
    static const CHAR16 name[] = u"\\EFI\\Q8B\\usb.efi";
    const UINTN prefix = sizeof esp_path.path + sizeof esp_path.hd;
    const EFI_DEVICE_PATH_PROTOCOL *file = (const void *)((const UINT8 *)path + prefix);
    assert(f.assets == 3 && !f.file_open && f.pools == 1);
    assert(!policy && parent == &image && !src && !length && !memcmp(path, &esp_path, prefix));
    assert(file->Type == MEDIA_DEVICE_PATH && file->SubType == 4);
    assert(dp_node_len(file) == sizeof *file + sizeof name && !memcmp(file + 1, name, sizeof name));
    assert(!memcmp(dp_next_node(file), &esp_path.end, sizeof esp_path.end));
    ++f.loads;
    if (f.fault == NO_CHILD) return EFI_SUCCESS;
    child = (EFI_LOADED_IMAGE_PROTOCOL){.DeviceHandle = f.fault == WRONG_CHILD ? &disk : &esp};
    *out = &child;
    return f.fault == LOAD_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS start(EFI_HANDLE h, UINTN *size, CHAR16 **data) {
    static const CHAR16 options[] =
        u"acpi=off clk_ignore_unused reboot=cold earlycon console=ttyMSM0,115200 panic=10 "
        u"rdinit=/init dtb=\\EFI\\Q8B\\usb.dtb initrd=\\EFI\\Q8B\\usb.cpio.gz q8b-nvme=1";
    assert(h == &child && child.DeviceHandle == &esp && !size && !data);
    assert(!f.pools && !f.root_open && !f.file_open);
    assert(child.LoadOptions && child.LoadOptionsSize == sizeof options);
    assert(!memcmp(child.LoadOptions, options, sizeof options));
    ++f.rescues;
    return f.fault == START_ERROR ? EFI_TIMEOUT : EFI_SUCCESS;
}

static EFI_STATUS unload(EFI_HANDLE h) {
    assert(h == &child);
    ++f.unloads;
    return EFI_SUCCESS;
}

static void container(UINT64 xid, UINT8 uuid) {
    put64(f.nxsb + 8, 1);
    put64(f.nxsb + 16, xid);
    put32(f.nxsb + 24, 0x80000001);
    memcpy(f.nxsb + 32, "NXSB", 4);
    put32(f.nxsb + 36, BLOCK);
    put64(f.nxsb + 40, LOG_4K - qcom_macos_full[QCOM_MACOS_DATA].first_4k);
    f.nxsb[72] = uuid;
    UINT64 lo = 0, hi = 0;
    for (unsigned i = 8; i < BLOCK; i += 4) {
        UINT32 value;
        memcpy(&value, f.nxsb + i, 4);
        lo = (lo + value) % UINT32_MAX;
        hi = (hi + lo) % UINT32_MAX;
    }
    UINT32 a = UINT32_MAX - (lo + hi) % UINT32_MAX;
    put32(f.nxsb, a);
    put32(f.nxsb + 4, UINT32_MAX - (lo + a) % UINT32_MAX);
}

static void fat_entry(unsigned cluster, UINT32 next) {
    for (unsigned copy = 0; copy < 2; ++copy)
        put32(f.metadata + (32 + 1024 * copy) * 512 + 4 * cluster, next);
}

static void dir_entry(UINT8 *entry, const char *name, unsigned cluster, UINT32 bytes) {
    memcpy(entry, name, 11);
    entry[11] = bytes ? 32 : 16;
    put16(entry + 20, cluster >> 16);
    put16(entry + 26, cluster);
    put32(entry + 28, bytes);
}

static void make_fat(void) {
    UINT8 *b = f.metadata;
    put16(b + 11, 512);
    b[13] = 8;
    put16(b + 14, 32);
    b[16] = 2;
    b[21] = 0xf8;
    put32(b + 32, QCOM_MACOS_SLOT_ESP_BYTES / 512);
    put32(b + 36, 1024);
    put32(b + 44, 2);
    put16(b + 48, 1);
    put16(b + 50, 6);
    memcpy(b + 82, "FAT32   ", 8);
    put16(b + 510, 0xaa55);
    memcpy(b + 6 * 512, b, 512);
    fat_entry(0, 0x0ffffff8);
    for (unsigned i = 1; i < 7; ++i) fat_entry(i, 0x0fffffff);
    dir_entry(b + DATA, "EFI        ", 3, 0);
    dir_entry(b + DATA + BLOCK, "Q8B        ", 4, 0);
    UINT8 *q8b = b + DATA + 2 * BLOCK;
    dir_entry(q8b, "STATE0  BIN", 5, BLOCK);
    dir_entry(q8b + 32, "STATE1  BIN", 6, BLOCK);
    unsigned clusters = QCOM_MACOS_SLOT_BYTES / BLOCK;
    dir_entry(q8b + 64, "SLOT0   BIN", 7, QCOM_MACOS_SLOT_BYTES);
    dir_entry(q8b + 96, "SLOT1   BIN", 7 + clusters, QCOM_MACOS_SLOT_BYTES);
    for (unsigned i = 0; i < 2 * clusters; ++i)
        fat_entry(7 + i, (i + 1) % clusters ? 8 + i : 0x0fffffff);
}

static void setup(UINT32 sector) {
    assert(!f.pools && !f.root_open && !f.file_open);
    memset(&f, 0, sizeof f);
    services = (EFI_BOOT_SERVICES){
        .AllocatePool = allocate, .FreePool = release_pool, .CalculateCrc32 = crc,
        .HandleProtocol = handle, .LocateHandleBuffer = locate, .GetNextMonotonicCount = count,
        .LoadImage = load, .StartImage = start, .UnloadImage = unload
    };
    static EFI_SIMPLE_TEXT_INPUT_PROTOCOL input = {.ReadKeyStroke = read_key};
    system_table = (EFI_SYSTEM_TABLE){.BootServices = &services, .ConIn = &input,
        .NumberOfTableEntries = 1, .ConfigurationTable = &f.config};
    f.config = (EFI_CONFIGURATION_TABLE){gEfiSmbios3TableGuid, f.smbios};
    memcpy(f.smbios, "_SM3_", 5);
    f.smbios[6] = 24;
    f.smbios[7] = 3;
    f.smbios[10] = 1;
    put32(f.smbios + 12, sizeof f.records);
    put64(f.smbios + 16, (uintptr_t)f.records);
    for (unsigned i = 0; i < sizeof f.smbios; ++i)
        if (i != 5) f.smbios[5] -= f.smbios[i];
    f.records[0] = 1;
    f.records[1] = 25;
    f.records[8] = 42;
    f.records[27] = 127;
    f.records[28] = 4;

    const struct qcom_macos_recovery_disk geometry = {
        .sector = sector, .sectors = (UINT64)CAPACITY_MIB * (MIB / sector) + 13, .nsid = NSID,
        .data_blocks = LOG_4K - qcom_macos_full[QCOM_MACOS_DATA].first_4k
    };
    assert(!recovery_gpt_build(&services, &geometry, &f.gpt));
    const EFI_DEVICE_PATH_PROTOCOL end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}};
    controller_path.route = (struct route){
        .vendor = {1, 4, {20, 0}}, .wrapper = qcom_macos_nvme_wrapper,
        .root = {2, 1, {12, 0}}, .hid = 0x0a0841d0, .uid = 2,
        .pci = {1, 1, 6, 0, 0, 0, 1, 1, 6, 0, 0, 0}
    };
    controller_path.end = end;
    controller.path = &controller_path.route.root;
    disk_path.path = (struct namespace_path){
        .route = controller_path.route, .ns = {3, 0x17, {16, 0}}, .nsid = NSID, .eui = 12
    };
    disk_path.end = end;
    disk.path = &disk_path.path.route.vendor;
    disk.media = (EFI_BLOCK_IO_MEDIA){.MediaId = 33, .MediaPresent = TRUE, .BlockSize = sector,
        .LastBlock = geometry.sectors - 1, .IoAlign = BLOCK};
    disk.io = (EFI_BLOCK_IO_PROTOCOL){.Media = &disk.media, .ReadBlocks = read_blocks,
        .WriteBlocks = write_blocks, .FlushBlocks = flush};
    esp_path.path = disk_path.path;
    esp_path.hd = (HARDDRIVE_DEVICE_PATH){
        .Header = {MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, {42, 0}}, .PartitionNumber = 1,
        .PartitionStart = MIB / sector, .PartitionSize = QCOM_MACOS_SLOT_ESP_BYTES / sector,
        .MBRType = 2, .SignatureType = SIGNATURE_TYPE_GUID
    };
    memcpy(esp_path.hd.Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, 16);
    esp_path.end = end;
    esp.path = &esp_path.path.route.vendor;
    esp.media = disk.media;
    esp.media.MediaId = 45;
    esp.media.LogicalPartition = TRUE;
    esp.media.LastBlock = esp_path.hd.PartitionSize - 1;
    esp.io = (EFI_BLOCK_IO_PROTOCOL){.Media = &esp.media};
    fs.OpenVolume = open_volume;
    image.DeviceHandle = &esp;
    memcpy(f.serial, "MOCK NVME CONTROLLER", 20);
    f.counter = 40;
    f.release[0] = 5;
    f.incoming = 7;
    f.target = 1;
    container(7, 11);
    make_fat();
}

static struct qcom_macos_slot_manager *open_manager(void) {
    struct qcom_macos_slot_manager *m = NULL;
    assert(qcom_macos_slot_manager_open(&system_table, &esp, &m) == EFI_SUCCESS && m);
    assert(qcom_macos_slot_manager_slots(m)->opened);
    return m;
}

static struct qcom_macos_slot_manager *existing(EFI_STATUS expected) {
    unsigned writes = f.page_writes, flushes = f.flushes;
    UINT64 counter = f.counter;
    struct qcom_macos_slot_manager *m = (void *)&f;
    assert(qcom_macos_slot_manager_open_existing(&system_table, &esp, &m) == expected);
    assert(expected ? !m && !f.pools : m && qcom_macos_slot_manager_slots(m)->opened);
    assert(f.page_writes == writes && f.flushes == flushes && f.counter == counter);
    return m;
}

static void check(struct qcom_macos_slot_manager *m, EFI_STATUS expected) {
    unsigned writes = f.page_writes, flushes = f.flushes;
    UINT64 counter = f.counter;
    struct qcom_macos_slot_state before = qcom_macos_slot_manager_slots(m)->state;
    assert(qcom_macos_slot_manager_check(m) == expected);
    assert(f.page_writes == writes && f.flushes == flushes && f.counter == counter);
    assert(!memcmp(&before, &qcom_macos_slot_manager_slots(m)->state, sizeof before));
}

static void reject(void) {
    unsigned pages = f.page_writes;
    struct qcom_macos_slot_manager *m = (void *)&f;
    assert(EFI_ERROR(qcom_macos_slot_manager_open(&system_table, &esp, &m)) && !m);
    assert(!f.pools && pages == f.page_writes && !f.written);
}

static void boot(unsigned slot, int trial, unsigned key) {
    unsigned prior = f.launches;
    f.key = key;
    assert(efi_main(&image, &system_table) == EFI_TIMEOUT);
    assert(!f.pools && f.launches == prior + 1 && f.boot.slot == slot);
    assert(!!f.boot.attempt == trial && f.ticket);
}

static void refusals(void) {
    setup(512);
    for (enum fault fault = DUPLICATE_DISK; fault <= BAD_LOG; ++fault) {
        f.fault = fault;
        reject();
    }
    f.fault = CHANGE_MEDIA;
    reject();
    f.fault = BAD_SYSTEM;
    reject();
    f.fault = DIRTY_B;
    reject();
    f.fault = NONE;
    f.gpt.primary[450] ^= 1;
    reject();
    f.gpt.primary[450] ^= 1;
    f.gpt.primary[1023] ^= 1;
    reject();
    f.gpt.primary[1023] ^= 1;
    f.gpt.backup[BOOT_GPT_BYTES + 511] ^= 1;
    reject();
    f.gpt.backup[BOOT_GPT_BYTES + 511] ^= 1;
    f.gpt.primary[512 + 16] ^= 1;
    reject();
    f.gpt.primary[512 + 16] ^= 1;
    f.gpt.backup[48] ^= 1;
    reject();
    f.gpt.backup[48] ^= 1;
    f.nxsb[16] ^= 1;
    reject();
    f.nxsb[16] ^= 1;
    f.smbios[5] ^= 1;
    reject();
    f.smbios[5] ^= 1;
    f.records[1] = 32;
    reject();
    f.records[1] = 25;
    disk.media.ReadOnly = TRUE;
    reject();
    disk.media.ReadOnly = FALSE;
    esp_path.path.ns.SubType = 0x19;
    reject();
    esp_path.path.ns.SubType = 0x17;
    fat_entry(6, 7);
    reject();

    setup(512);
    disk.path = &disk_path.path.route.root;
    esp.path = &esp_path.path.route.root;
    disk_path.path.route.uid = esp_path.path.route.uid = controller_path.route.uid = 0;
    system_table.NumberOfTableEntries = 0;
#ifdef QCOM_MACOS_NVME_EMULATION
    boot(0, 0, 0);
#else
    reject();
    system_table.NumberOfTableEntries = 1;
    reject();
#endif
}

static void binding_and_rescue(void) {
    setup(4096);
    boot(0, 0, 0);
    assert(f.page_writes == 2 && f.flushes == 2 && !memcmp(f.page, f.page + 1, BLOCK));
    assert(f.binding.installation == 41 && f.page[0].state.generation == 1);
    container(8, 11);  /* A new checkpoint on the same volume is expected. */
    boot(0, 0, 0);
    assert(f.page_writes == 2 && f.binding.installation == 41);
    container(8, 12);
    reject();
    container(9, 11);
    f.serial[19] ^= 1;
    reject();
    f.serial[19] ^= 1;
    f.records[8] ^= 1;
    reject();
    f.records[8] ^= 1;
    disk_path.path.eui = esp_path.path.eui = 77;
    reject();
    disk_path.path.eui = esp_path.path.eui = 12;
    f.page[1].state.binding.installation++;
    f.page[1].crc = qcom_macos_health_crc(f.page + 1, BLOCK - 4);
    reject();
    f.page[0].crc ^= 1;
    f.page[1].crc ^= 1;
    reject();
    unsigned reads = f.reads;
    f.key = 'F';
    assert(!efi_main(&image, &system_table) && f.loads == 1 && f.rescues == 1 && !f.pools);
    f.fault = WRONG_CHILD;
    assert(efi_main(&image, &system_table) == EFI_UNSUPPORTED && f.unloads == 1);
    assert(f.rescues == 1 && f.reads == reads && f.page_writes == 2 && !f.pools);
}

static void usb_rescue_faults(void) {
    static const struct {
        enum fault fault;
        EFI_STATUS status;
        unsigned loads, starts, unloads;
    } cases[] = {
        {PENDING_RECOVERY, EFI_SUCCESS, 1, 1, 0},
        {NO_FS, EFI_NOT_FOUND, 0, 0, 0},
        {VOLUME_ERROR, EFI_DEVICE_ERROR, 0, 0, 0},
        {NO_KERNEL, EFI_NOT_FOUND, 0, 0, 0},
        {NO_DTB, EFI_NOT_FOUND, 0, 0, 0},
        {NO_INITRD, EFI_NOT_FOUND, 0, 0, 0},
        {EMPTY_DTB, EFI_INVALID_PARAMETER, 0, 0, 0},
        {INITRD_DIRECTORY, EFI_INVALID_PARAMETER, 0, 0, 0},
        {SHORT_INFO, EFI_INVALID_PARAMETER, 0, 0, 0},
        {INFO_ERROR, EFI_DEVICE_ERROR, 0, 0, 0},
        {FILE_CLOSE_ERROR, EFI_DEVICE_ERROR, 0, 0, 0},
        {NO_PATH_POOL, EFI_OUT_OF_RESOURCES, 0, 0, 0},
        {LOAD_ERROR, EFI_DEVICE_ERROR, 1, 0, 1},
        {NO_CHILD, EFI_DEVICE_ERROR, 1, 0, 0},
        {NO_CHILD_PROTOCOL, EFI_NOT_FOUND, 1, 0, 1},
        {ROOT_CLOSE_ERROR, EFI_DEVICE_ERROR, 1, 0, 1},
        {START_ERROR, EFI_TIMEOUT, 1, 1, 0}
    };
    for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; ++i) {
        setup(512);
        f.key = 'f';
        f.fault = cases[i].fault;
        f.release[0] = 0; /* Blank QBS1 and neither slot bootable. */
        assert(efi_main(&image, &system_table) == cases[i].status);
        assert(f.loads == cases[i].loads && f.rescues == cases[i].starts && f.unloads == cases[i].unloads);
        assert(!f.pools && !f.root_open && !f.file_open);
        assert(!f.reads && !f.page_writes && !f.written && !f.flushes && !f.launches && f.counter == 40);
    }
    setup(512);
    f.key = 'F';
    esp_path.path.nsid = 0;
    assert(efi_main(&image, &system_table) == EFI_UNSUPPORTED && !f.assets && !f.loads);
}

static void interrupted_seed(void) {
    setup(512);
    existing(EFI_NOT_FOUND);
    f.fault = TORN_SEED;
    struct qcom_macos_slot_manager *m = NULL;
    assert(EFI_ERROR(qcom_macos_slot_manager_open(&system_table, &esp, &m)) && !m && !f.pools);
    assert(f.page[0].state.binding.installation == 41 && !f.page[0].crc);
    f.fault = NONE;
    existing(EFI_DEVICE_ERROR);
    f.page[0].state.generation = 2;
    reject();
    f.page[0].state.generation = 1;
    boot(0, 0, 0);
    assert(f.binding.installation == 41 && !memcmp(f.page, f.page + 1, BLOCK));

    setup(512);
    f.fault = LOST_FLUSH;
    assert(EFI_ERROR(qcom_macos_slot_manager_open(&system_table, &esp, &m)) && !m && !f.pools);
    assert(f.page_writes == 1 && f.flushes == 1);
    f.fault = NONE;
    m = existing(EFI_SUCCESS);
    assert(qcom_macos_slot_manager_slots(m)->degraded);
    check(m, EFI_SUCCESS);
    qcom_macos_slot_manager_close(m);
    boot(0, 0, 0);
    assert(f.page_writes == 2 && f.binding.installation == 41 && !memcmp(f.page, f.page + 1, BLOCK));
}

static EFI_STATUS source_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(file && guid_eq(guid, &gEfiFileInfoGuid) && *size >= sizeof(EFI_FILE_INFO));
    EFI_FILE_INFO info = {.Size = sizeof info, .FileSize = QCOM_MACOS_SLOT_BYTES};
    memcpy(buffer, &info, sizeof info);
    *size = sizeof info;
    return EFI_SUCCESS;
}

static EFI_STATUS source_seek(EFI_FILE_PROTOCOL *file, UINT64 pos) {
    assert(file && !pos);
    f.position = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS source_read(EFI_FILE_PROTOCOL *file, UINTN *bytes, void *data) {
    assert(file && *bytes);
    if (f.position == QCOM_MACOS_SLOT_BYTES) *bytes = 0;
    assert(*bytes <= QCOM_MACOS_SLOT_BYTES - f.position);
    memset(data, f.incoming, *bytes);
    f.position += *bytes;
    return EFI_SUCCESS;
}

static EFI_STATUS update(struct qcom_macos_slot_manager *m) {
    EFI_FILE_PROTOCOL source = {.GetInfo = source_info, .SetPosition = source_seek, .Read = source_read};
    return recovery_slot_update(&services, qcom_macos_slot_manager_slots(m), &source, qcom_macos_slot_manager_write, m);
}

static void receipt(void) {
    struct boot_log_header log = {.version = 5, .header_bytes = sizeof log, .boot_id = 997,
        .first_lba = LOG_4K, .window_blocks = 8192, .rounds = 4, .slots_written = 4, .state = 2};
    memcpy(log.magic, "SHLOG001", 8);
    struct qcom_macos_health health = {.attempt = f.boot.attempt, .required = QcomMacosHealthAll,
        .observed = QcomMacosHealthAll, .data_state = 2, .ready_round = 3};
    qcom_macos_health_encode(f.log, &log, &health);
    struct qcom_macos_slot_receipt ready;
    assert(qcom_macos_slots_receipt(&ready, &f.binding, &f.boot, log.boot_id));
    memcpy(f.log + 512, &ready, sizeof ready);
}

static void upgrade(void) {
    setup(512);
    qcom_macos_slot_manager_close(open_manager());
    struct qcom_macos_slot_manager *m = existing(EFI_SUCCESS);
    check(m, EFI_SUCCESS);
    struct qcom_macos_slot_payload incoming = payload(f.incoming);
    assert(qcom_macos_slot_manager_write(m, 0, &f.incoming, QCOM_MACOS_SLOT_BYTES, &incoming) == EFI_NOT_READY);
    image.DeviceHandle = &disk;  /* Recovery itself is not loaded from this ESP. */
    assert(qcom_macos_slot_manager_boot(m, &image, 0) == EFI_UNSUPPORTED && !f.launches);
    assert(update(m) == EFI_SUCCESS && f.written == QCOM_MACOS_SLOT_BYTES && f.compared == f.written);
    assert(f.page_writes == 3 && f.flushes == 4 && f.release[0] == 5 && f.release[1] == 7);
    assert(update(m) == EFI_NOT_READY && qcom_macos_slot_manager_slots(m)->state.remaining == 3);
    check(m, EFI_SUCCESS);
    qcom_macos_slot_manager_close(m);
    image.DeviceHandle = &esp;

    /* Fragmentary receipt IDs must still be retired before the first handoff. */
    put64(f.log + offsetof(struct qcom_macos_health_block, attempt), 3);
    put64(f.log + 512 + offsetof(struct qcom_macos_slot_receipt, boot.attempt), 4);
    boot(1, 1, 0);
    assert(f.ticket == 5);
    receipt();
    f.log[512 + offsetof(struct qcom_macos_slot_receipt, crc)] ^= 1;
    boot(1, 1, 0);
    assert(f.ticket == 6);
    receipt();
    boot(1, 0, 0);
    assert(f.ticket != 6 && f.binding.installation == 41);
    m = open_manager();
    f.release[0] ^= 1;
    check(m, EFI_DEVICE_ERROR);
    f.release[0] ^= 1;
    check(m, EFI_SUCCESS);
    assert(!recovery_slot_revert(qcom_macos_slot_manager_slots(m)));
    qcom_macos_slot_manager_close(m);
    boot(0, 0, 0);

    /* After switching back to the retained B, only A is writable. */
    m = existing(EFI_SUCCESS);
    assert(!recovery_slot_revert(qcom_macos_slot_manager_slots(m)));
    f.target = 0;
    f.incoming = 9;
    f.written = f.compared = 0;
    assert(!update(m) && f.compared == QCOM_MACOS_SLOT_BYTES);
    assert(f.release[0] == 9 && f.release[1] == 7);
    qcom_macos_slot_manager_close(m);
    boot(0, 1, 0);
    boot(1, 0, 'S');
}

static void stage(void) {
    struct qcom_macos_slot_manager *m = open_manager();
    f.release[1] = f.incoming;
    struct qcom_macos_slot_payload incoming = payload(f.incoming);
    assert(qcom_macos_slots_stage(qcom_macos_slot_manager_slots(m), 1, &incoming));
    qcom_macos_slot_manager_close(m);
}

static void inspection(void) {
    setup(4096);
    stage();
    boot(1, 1, 0);
    receipt();
    disk.media.ReadOnly = TRUE;
    disk.io.WriteBlocks = NULL;
    disk.io.FlushBlocks = NULL;
    struct qcom_macos_slot_manager *m = existing(EFI_SUCCESS);
    check(m, EFI_SUCCESS);
    assert(qcom_macos_slot_manager_slots(m)->state.remaining == 2);
    assert(qcom_macos_slot_manager_slots(m)->state.attempt == f.ticket);
    qcom_macos_slot_manager_close(m);

    f.release[1] ^= 1;
    m = existing(EFI_SUCCESS);
    check(m, EFI_DEVICE_ERROR);
    qcom_macos_slot_manager_close(m);
    f.release[1] ^= 1;
    f.release[0] ^= 1;
    m = existing(EFI_SUCCESS);
    check(m, EFI_DEVICE_ERROR);
    qcom_macos_slot_manager_close(m);
    f.release[0] ^= 1;
    m = existing(EFI_SUCCESS);
    f.page[qcom_macos_slot_manager_slots(m)->current].crc ^= 1;
    check(m, EFI_DEVICE_ERROR);
    qcom_macos_slot_manager_close(m);
}

static void rollback(void) {
    setup(4096);
    stage();
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_TRIALS; ++i) {
        boot(1, 1, 0);
        assert(f.ticket == i + 3);
    }
    boot(0, 0, 0);
    assert(f.page_writes == 7);
    stage();
    boot(1, 1, 0);
    receipt();
    boot(0, 0, 's');
    stage();
    f.release[1] ^= 1;
    boot(0, 0, 0);

    stage();
    boot(1, 1, 0);
    UINT64 lost = f.ticket;
    unsigned newest = f.page[1].state.generation > f.page[0].state.generation;
    f.page[newest].crc ^= 1;
    boot(0, 0, 0);
    stage();
    boot(1, 1, 0);
    assert(f.ticket > lost);
}

static void update_faults(void) {
    static const enum fault faults[] = {FAIL_PAYLOAD, LOST_FLUSH, WRONG_TAIL};
    for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; ++i) {
        setup(512);
        struct qcom_macos_slot_manager *m = open_manager();
        f.fault = faults[i];
        assert(EFI_ERROR(update(m)) && f.written && f.page_writes == 2);
        assert(!qcom_macos_slot_manager_slots(m)->opened && f.release[0] == 5);
        qcom_macos_slot_manager_close(m);
        f.fault = NONE;
        boot(0, 0, 0);
    }
    setup(512);
    struct qcom_macos_slot_manager *m = open_manager();
    ++disk.media.MediaId;
    assert(EFI_ERROR(update(m)) && !f.written && f.page_writes == 2);
    qcom_macos_slot_manager_close(m);
    m = open_manager();
    fat_entry(5, 6);
    assert(EFI_ERROR(update(m)) && !f.written && f.page_writes == 2);
    qcom_macos_slot_manager_close(m);
}

int main(void) {
    refusals();
    binding_and_rescue();
    usb_rescue_faults();
    interrupted_seed();
    upgrade();
    inspection();
    rollback();
    update_faults();
    assert(!f.pools);
    puts("Q8B slot manager: J3, GPT, NXSB, identity, FAT, interrupted seed, read-only check, "
         "A/B update, receipts and independent NVMe USB rescue passed");
    return 0;
}
