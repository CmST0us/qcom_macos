/* Host fixture for the real Fastboot storage callbacks. Link with fb_storage.c
 * and fb_proto.c. Only the two GPT copies and a download live in memory. */
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "fb_storage.h"
#include "../../board/package/QcomMacosBootHealth.h"

struct device {
    UINT8 prefix[16];  /* Room for a full PCI/NVMe or Qualcomm LU device path. */
    EFI_DEVICE_PATH_PROTOCOL ufs;
    UINT8 target, lun;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
    EFI_BLOCK_IO_MEDIA media;
    EFI_BLOCK_IO_PROTOCOL io;
};

static struct device disk, esp, system_part, data_part, log_part, other;
static EFI_LOADED_IMAGE_PROTOCOL image;
static EFI_HANDLE handles[6];
static UINTN count, path_offset;
static EFI_GUID disk_guid;
static UINT8 entries[128 * 128], download[1024 * 1024 + 4097];
static unsigned allocations, writes, flushes, early_blocks;
static int bad_crc, different_backup, stale_tail, change_after_read, change_after_write;
static EFI_STATUS write_status, flush_status;
static struct device *expected;
static UINTN transferred;
static int erasing;
static fb_storage_t storage;

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **ptr) {
    assert(type == EfiLoaderData && size < 2 * 1024 * 1024);
    *ptr = malloc(size);
    assert(*ptr);
    allocations++;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *ptr) {
    assert(allocations && ptr);
    allocations--;
    free(ptr);
    return EFI_SUCCESS;
}

static EFI_STATUS crc32_efi(const void *data, UINTN size, UINT32 *out) {
    *out = qcom_macos_health_crc(data, (unsigned)size);
    return EFI_SUCCESS;
}

static void put32(UINT8 *dst, UINT32 value) { memcpy(dst, &value, sizeof value); }
static void put64(UINT8 *dst, UINT64 value) { memcpy(dst, &value, sizeof value); }

static EFI_STATUS read_gpt(EFI_BLOCK_IO_PROTOCOL *io, UINT32 id, UINT64 lba, UINTN bytes, void *buffer) {
    assert(io == &disk.io && id == disk.media.MediaId);
    const UINT32 block = disk.media.BlockSize;
    const UINT64 last = disk.media.LastBlock;
    assert((uintptr_t)buffer % disk.media.IoAlign == 0);
    if (bytes == 4096) {
        assert(lba * block == 16 * 4096);
        memset(buffer, 0, bytes);
        memcpy(buffer, "Q8BLOG01", 8);
        return EFI_SUCCESS;
    }
    int backup = lba != 1;
    assert(!backup || lba == last - sizeof(entries) / block);
    assert(bytes == block + sizeof(entries));
    UINT8 *hdr = (UINT8 *)buffer + (backup ? sizeof(entries) : 0);
    UINT8 *table = (UINT8 *)buffer + (backup ? 0 : block);
    memcpy(table, entries, sizeof(entries));
    if (backup && different_backup) table[16] ^= 1;
    memset(hdr, 0, block);
    memcpy(hdr, "EFI PART", 8);
    put32(hdr + 8, 0x10000);
    put32(hdr + 12, 92);
    put64(hdr + 24, backup ? last : 1);
    put64(hdr + 32, backup ? 1 : last - stale_tail);
    const UINT64 mib = (1 << 20) / block;
    put64(hdr + 40, mib);
    put64(hdr + 48, ((last + 1) / mib - 1) * mib - 1);
    memcpy(hdr + 56, &disk_guid, sizeof(disk_guid));
    put64(hdr + 72, backup ? lba : 2);
    put32(hdr + 80, 128);
    put32(hdr + 84, 128);
    put32(hdr + 88, qcom_macos_health_crc(table, sizeof(entries)));
    put32(hdr + 16, qcom_macos_health_crc(hdr, 92));
    if (bad_crc && !backup) hdr[16] ^= 1;
    if (change_after_read == backup + 1) ++disk.media.MediaId;
    return EFI_SUCCESS;
}

static EFI_STATUS write_blocks(EFI_BLOCK_IO_PROTOCOL *io, UINT32 id, UINT64 lba, UINTN size, void *buffer) {
    assert(expected && io == &expected->io && id == expected->media.MediaId);
    assert((uintptr_t)buffer % io->Media->IoAlign == 0 && size <= 1024 * 1024);
    if (io == &disk.io) {
        assert(lba == 16 + early_blocks && lba <= 255 && size == 4096);
        for (UINTN i = 0; i < size; i++) assert(!((UINT8 *)buffer)[i]);
        early_blocks++;
        return write_status;
    }
    assert(lba * io->Media->BlockSize == transferred);
    if (erasing) {
        assert(!lba && size == io->Media->BlockSize);
        for (UINTN i = 0; i < size; i++) assert(!((UINT8 *)buffer)[i]);
    } else {
        assert(transferred + size < sizeof(download));
        assert(!memcmp(buffer, download + 1 + transferred, size));
    }
    transferred += size;
    writes++;
    if (change_after_write) ++disk.media.MediaId;
    return write_status;
}

static EFI_STATUS flush(EFI_BLOCK_IO_PROTOCOL *io) {
    assert(expected && io == &expected->io);
    flushes++;
    return flush_status;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, UINT64 mode, UINT64 attrs) {
    assert(root && out && path && mode && !attrs);
    return EFI_NOT_FOUND;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *file) {
    assert(file);
    return EFI_SUCCESS;
}

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, EFI_FILE_PROTOCOL **out) {
    static EFI_FILE_PROTOCOL root = {.Open = open_file, .Close = close_file};
    assert(fs);
    *out = &root;
    return EFI_SUCCESS;
}

static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fs = {.OpenVolume = open_volume};
    struct device *dev = handle;
    if (guid_eq(guid, &gEfiLoadedImageProtocolGuid)) {
        assert(handle == &image);
        *out = &image;
    } else if (guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid)) {
        assert(handle == &esp);
        *out = &fs;
    } else if (guid_eq(guid, &gEfiBlockIoProtocolGuid)) {
        *out = &dev->io;
    } else {
        assert(guid_eq(guid, &gEfiDevicePathProtocolGuid));
        *out = (UINT8 *)dev + path_offset;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                         UINTN *size, EFI_HANDLE **out) {
    assert(type == ByProtocol && !key && guid_eq(guid, &gEfiBlockIoProtocolGuid));
    void *buffer;
    allocate(EfiLoaderData, sizeof(handles), &buffer);
    memcpy(buffer, handles, sizeof(handles));
    *out = buffer;
    *size = count;
    return EFI_SUCCESS;
}

static EFI_STATUS init(void) {
    static EFI_BOOT_SERVICES bs = {.HandleProtocol = protocol, .LocateHandleBuffer = locate,
        .CalculateCrc32 = crc32_efi, .AllocatePool = allocate, .FreePool = release};
    static EFI_SYSTEM_TABLE st = {.BootServices = &bs};
    EFI_STATUS status = fb_storage_init(&storage, &image, &st);
    assert(!allocations && !writes && !flushes);
    return status;
}

static void add(struct device *dev, UINT32 number, const char *name, EFI_GUID type,
                EFI_GUID guid, UINT64 first, UINT64 blocks) {
    const UINT64 scale = 4096 / disk.media.BlockSize;
    UINT8 *entry = entries + (number - 1) * 128;
    memcpy(entry, &type, 16);
    memcpy(entry + 16, &guid, 16);
    put64(entry + 32, first * scale);
    put64(entry + 40, (first + blocks) * scale - 1);
    for (UINTN i = 0; name[i]; i++) entry[56 + i * 2] = name[i];
    *dev = (struct device){
        .hd = {.Header = {MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, {42, 0}},
               .PartitionNumber = number, .PartitionStart = first * scale, .PartitionSize = blocks * scale,
               .SignatureType = SIGNATURE_TYPE_GUID, .MBRType = 2},
        .end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}},
        .media = {.MediaId = number, .LogicalPartition = TRUE, .MediaPresent = TRUE,
                  .BlockSize = disk.media.BlockSize, .LastBlock = blocks * scale - 1, .IoAlign = 16384},
        .io = {.Media = &dev->media, .WriteBlocks = write_blocks, .FlushBlocks = flush}
    };
    memcpy(dev, &disk, offsetof(struct device, hd));
    memcpy(dev->hd.Signature, &guid, 16);
    handles[count++] = dev;
}

enum layout { V3, V2, LEGACY, DUAL };
enum { REFERENCE_BLOCKS_4K = 31246336 };

static const EFI_GUID ufs_disk_guid = {
    0x8a4e5138, 0x4200, 0x4d41, {0x83, 0x4f, 0x53, 0x32, 0x37, 0x32, 0x30, 0x32}
};
static const UINT8 pci_ufs[] = {1, 1, 6, 0, 0, 4, 3, 0x19, 6, 0, 0, 0};
static const UINT8 virtio_pci[] = {1, 1, 6, 0, 0, 4};
static const EFI_GUID apfs_type = {
    0x7c3457ef, 0x0000, 0x11aa, {0xaa, 0x11, 0, 0x30, 0x65, 0x43, 0xec, 0xac}
};
static const EFI_GUID data_type_v2 = {
    0xe4499e69, 0xc08a, 0x5323, {0x8a, 0xf9, 0x97, 0x13, 0xdc, 0x7f, 0xcc, 0x57}
};

static void set_parent(const UINT8 *path, UINTN length) {
    assert(length <= offsetof(struct device, hd));
    path_offset = offsetof(struct device, hd) - length;
    for (UINTN i = 0; i < count; i++) memcpy((UINT8 *)handles[i] + path_offset, path, length);
}

static void setup_capacity(UINT32 block, enum layout layout, UINT64 blocks_4k) {
    assert(!allocations);
    disk_guid = ufs_disk_guid;
    writes = flushes = early_blocks = 0;
    bad_crc = different_backup = stale_tail = change_after_read = change_after_write = 0;
    write_status = flush_status = EFI_SUCCESS;
    expected = NULL;
    memset(entries, 0, sizeof(entries));
    for (UINTN i = 0; i < sizeof(download); i++) download[i] = (UINT8)(i * 13 + 7);
    disk = (struct device){
        .hd.Header = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}},
        .media = {.MediaPresent = TRUE, .BlockSize = block, .LastBlock = blocks_4k * (4096 / block) - 1,
                  .IoAlign = 65536}, .io = {.Media = &disk.media, .ReadBlocks = read_gpt,
                                            .WriteBlocks = write_blocks, .FlushBlocks = flush}
    };
    image.DeviceHandle = &esp;
    handles[0] = &disk;
    count = 1;
    if (block == 512) set_parent(virtio_pci, sizeof(virtio_pci));
    else set_parent(pci_ufs, sizeof(pci_ufs));
    add(&esp, 1, "efi",
        (EFI_GUID){0xc12a7328, 0xf81f, 0x11d2, {0xba, 0x4b, 0, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b}},
        (EFI_GUID){0xb8a21cc3, 0xff53, 0x4af4, {0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda}},
        256, layout == DUAL ? 65536 : 131072);
    const EFI_GUID linux_guid = {0x0fc63daf, 0x8483, 0x4772, {0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4}};
    if (layout == LEGACY) {
        add(&system_part, 2, "userdata", linux_guid,
            (EFI_GUID){0x91a50c01, 0x7d42, 0x4888, {0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70}},
            131328, 31114752);
    } else if (layout == DUAL) {
        add(&data_part, 2, "rootfs", linux_guid, (EFI_GUID){.Data1 = 7}, 65792, 23592960);
        add(&system_part, 3, "userdata", linux_guid,
            (EFI_GUID){0x124c6960, 0x40fe, 0x4d48, {0x8d, 0x66, 0x27, 0x4c, 0x51, 0xe5, 0x9c, 0xea}},
            23658752, 7587328);
    } else {
        const UINT64 log_first = (blocks_4k & ~255ULL) - 256 - 8192;
        add(&log_part, 4, "q8b-log",
            (EFI_GUID){0x51da5b7e, 0xaf33, 0x58e7, {0x8b, 0x27, 0x68, 0x3b, 0xbe, 0xf0, 0x4f, 0x77}},
            (EFI_GUID){0x8f127ff0, 0x8f61, 0x55b4, {0xab, 0x10, 0xe6, 0x8c, 0x04, 0xac, 0xbb, 0x6a}},
            log_first, 8192);
        add(&data_part, 3, "macos-data", layout == V3 ? apfs_type : data_type_v2,
            (EFI_GUID){0x5f5ca125, 0xa768, 0x5251, {0x8f, 0x14, 0x8f, 0x43, 0x1f, 0x07, 0xcd, 0x73}},
            4430080, log_first - 4430080);
        add(&system_part, 2, "macos-system",
            (EFI_GUID){0x5d59b988, 0xf356, 0x5bc0, {0x89, 0x7b, 0xdc, 0x32, 0xe8, 0xb6, 0x98, 0xde}},
            (EFI_GUID){0xe5d704f9, 0x4d0c, 0x5c18, {0x9e, 0x4f, 0x2a, 0x93, 0x4a, 0x36, 0x9d, 0x89}},
            131328, 4298752);
    }
}

static void setup(UINT32 block, enum layout layout) {
    setup_capacity(block, layout, REFERENCE_BLOCKS_4K);
}

static void setup_recovery(UINT32 block, enum layout layout, UINT64 blocks_4k) {
    static const UINT8 lu0[] = {1, 4, 20, 0, 0xc1, 0x45, 0x08, 0x86, 0x09, 0xbe, 0x55, 0x43,
                                0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a};
    setup_capacity(block, layout, blocks_4k);
    set_parent(lu0, sizeof(lu0));
}

static void denied(const char *target) {
    unsigned before = writes, synced = flushes;
    expected = NULL;
    char error[64];
    assert(fb_storage_flash_target(&storage, target, download, 4096, error, sizeof(error)) < 0);
    assert(fb_storage_erase_target(&storage, target, error, sizeof(error)) < 0);
    assert(writes == before && flushes == synced && !allocations);
}

static void allowed(const char *target, struct device *dev) {
    char error[64];
    expected = dev;
    unsigned before = writes, synced = flushes;
    erasing = 0;
    transferred = 0;
    assert(!fb_storage_flash_target(&storage, target, download + 1, sizeof(download) - 1, error, sizeof(error)));
    assert(transferred == sizeof(download) - 1 && writes == before + 2);
    erasing = 1;
    transferred = 0;
    assert(!fb_storage_erase_target(&storage, target, error, sizeof(error)));
    assert(transferred == dev->media.BlockSize && writes == before + 3 && flushes == synced + 2);
    assert(!allocations && storage.root);
}

static void check_listing(void *ctx, const char *name, const char *type, uint64_t bytes) {
    const char *reported;
    uint64_t size;
    assert(fb_storage_target_info(&storage, name, &reported, &size));
    assert(!strcmp(type, reported) && bytes == size);
    if (!strcmp(name, "userdata")) (*(unsigned *)ctx)++;
}

static void check_early_log(void *ctx, const char *line) {
    assert(!strcmp(line, "Q8BLOG01"));
    (*(unsigned *)ctx)++;
}

static void check_layout(UINT32 block, enum layout layout) {
    setup(block, layout);
    image.DeviceHandle = NULL;  /* Chain-loaded from memory. */
    assert(init() == EFI_SUCCESS);
    assert(storage.part_count == count - 1 && storage.part_userdata == &system_part.io);
    unsigned aliases = 0;
    fb_storage_list_partitions(&storage, check_listing, &aliases);
    assert(aliases == 1);
    unsigned lines = 0;
    assert(!fb_storage_oem_cmd(&storage, "read-earlylog", check_early_log, &lines, NULL, 0));
    assert(lines == 1 && !allocations);
    UINT64 size;
    const char *type;
    assert(fb_storage_target_info(&storage, "userdata", &type, &size));
    assert(!strcmp(type, "raw") && size == (system_part.media.LastBlock + 1) * block);
    const int full = layout == V3 || layout == V2;
    if (full) {
        assert(fb_storage_target_info(&storage, "macos-system", NULL, &size) && size == 4298752ULL * 4096);
        assert(fb_storage_target_info(&storage, "macos-data", &type, &size));
        assert(!strcmp(type, layout == V3 ? "apfs" : "raw") && size == 26807808ULL * 4096);
        assert(fb_storage_target_info(&storage, "q8b-log", NULL, &size) && size == 8192ULL * 4096);
        char error[64] = {0};
        assert(fb_storage_flash_target(&storage, "macos-data", download, 4096, error, sizeof error) < 0);
        assert(!strcmp(error, "protected partition"));
        error[0] = 0;
        assert(fb_storage_erase_target(&storage, "MACOS-DATA", error, sizeof error) < 0);
        assert(!strcmp(error, "protected partition"));
        allowed("macos-system", &system_part);
    } else {
        denied("macos-system");
    }
    allowed("UsErDaTa", &system_part);
    allowed("efi", &esp);
    denied("macos-data");
    denied("Q8B-LOG");
    denied("rootfs");
    if (!full && block == 4096) {
        expected = &disk;
        unsigned before = flushes;
        assert(!fb_storage_erase_target(&storage, "earlylog", NULL, 0));
        assert(early_blocks == 240 && flushes == before + 1 && !allocations);
    } else {
        denied("earlylog");
    }
    denied("testpart");
    expected = NULL;
    assert(fb_storage_flash_target(&storage, "userdata", download, 4297729ULL * 4096, NULL, 0) < 0);
    assert(fb_storage_flash_target(&storage, "efi", download, block - 1, NULL, 0) < 0);
    system_part.media.ReadOnly = TRUE;
    denied("userdata");
    system_part.media.ReadOnly = FALSE;
    system_part.media.LastBlock++;
    denied("userdata");
    fb_storage_close(&storage);
}

/* Former 64 MiB QEMU ESP and a dynamically named 2 MiB partition. */
static void check_legacy_esp(void) {
    setup(512, LEGACY);
    disk.media.LastBlock = 2048 + 131072 + 4096 + 2048 - 1;
    esp.hd.PartitionSize = 131072;
    esp.media.LastBlock = 131071;
    put64(entries + 40, 2048 + 131072 - 1);
    memset(entries + 128, 0, 128);
    count = 2;
    add(&other, 2, "testpart", (EFI_GUID){.Data1 = 7}, (EFI_GUID){.Data1 = 8}, 16640, 512);
    assert(init() == EFI_SUCCESS && storage.part_count == 2);
    UINT64 bytes;
    assert(fb_storage_target_info(&storage, "efi", NULL, &bytes) && bytes == (64 << 20));
    assert(fb_storage_target_info(&storage, "testpart", NULL, &bytes) && bytes == (2 << 20));
    allowed("efi", &esp);
    denied("testpart");
    denied("userdata");
    denied("earlylog");
    fb_storage_close(&storage);

    /* A standalone ESP can also carry the filesystem label Q8BESP. */
    memset(entries + 56, 0, 72);
    memcpy(entries + 56, u"Q8BESP", sizeof(u"Q8BESP"));
    writes = flushes = 0;
    assert(init() == EFI_SUCCESS);
    assert(fb_storage_target_info(&storage, "efi", NULL, &bytes) && bytes == (64 << 20));
    allowed("efi", &esp);
    fb_storage_close(&storage);
}

static void reject_raw(void) {
    assert(init() == EFI_SUCCESS);
    denied("userdata");
    denied("macos-system");
    denied("macos-data");
    denied("q8b-log");
    denied("efi");
    denied("earlylog");
    fb_storage_close(&storage);
}

static void check_recovery_ufs(void) {
    const UINT64 blocks = (1ULL << 24) + 37;  /* Physical backup beyond the last whole MiB. */
    setup_recovery(4096, V3, blocks);
    assert(init() == EFI_SUCCESS && storage.lun0_disk == &disk.io && storage.part_count == 4);
    UINT64 size;
    const char *type;
    assert(fb_storage_target_info(&storage, "macos-data", &type, &size));
    assert(!strcmp(type, "apfs") && size == 12338688ULL * 4096);
    assert(fb_storage_target_info(&storage, "q8b-log", NULL, &size) && size == 8192ULL * 4096);
    assert(fb_storage_target_info(&storage, "userdata", NULL, &size) && size == 4298752ULL * 4096);
    allowed("userdata", &system_part);
    allowed("macos-system", &system_part);
    allowed("efi", &esp);
    denied("macos-data");
    denied("q8b-log");
    denied("earlylog");
    unsigned lines = 0;
    assert(!fb_storage_oem_cmd(&storage, "read-earlylog", check_early_log, &lines, NULL, 0));
    assert(lines == 1 && !early_blocks);
    fb_storage_close(&storage);

    setup_recovery(4096, V3, 1ULL << 26);
    set_parent(pci_ufs, sizeof(pci_ufs));
    image.DeviceHandle = NULL;
    assert(init() == EFI_SUCCESS && storage.part_userdata == &system_part.io && storage.part_efi == &esp.io);
    fb_storage_close(&storage);

    setup_recovery(4096, V2, blocks);
    reject_raw();
    setup_recovery(512, V3, blocks);
    reject_raw();
    setup_recovery(4096, V3, blocks);
    disk_guid.Data1 ^= 1;
    reject_raw();
    setup_recovery(4096, V3, blocks);
    disk.media.LastBlock += 256;  /* Both GPT copies still agree, but the log ends too early. */
    reject_raw();
    setup_recovery(4096, V3, blocks);
    set_parent(pci_ufs, sizeof(pci_ufs));
    for (UINTN i = 0; i < count; i++) ((struct device *)handles[i])->lun = 1;
    reject_raw();
    static const UINT8 pci_nvme[22] = {1, 1, 6, 0, 0, 4, 3, 0x17, 16, 0, 1};
    setup_recovery(4096, V3, blocks);
    set_parent(pci_nvme, sizeof(pci_nvme));
    reject_raw();

    /* The original capacity is no substitute for the path, disk GUID,
     * native block size, or the actual reciprocal backup address. */
    setup_recovery(4096, V3, REFERENCE_BLOCKS_4K);
    disk_guid.Data1 ^= 1;
    reject_raw();
    setup_recovery(4096, V3, REFERENCE_BLOCKS_4K);
    set_parent(pci_nvme, sizeof(pci_nvme));
    reject_raw();
    setup_recovery(512, V3, REFERENCE_BLOCKS_4K);
    reject_raw();
    setup(4096, V3);
    for (UINTN i = 0; i < count; ++i) ((struct device *)handles[i])->lun = 1;
    reject_raw();
    setup_recovery(4096, V3, blocks);
    stale_tail = 1;
    reject_raw();
    setup_recovery(4096, V3, (1ULL << 32) + 1);
    reject_raw();
    setup_recovery(4096, V3, 17338ULL * 256);
    reject_raw();
}

static void check_native_boundaries(void) {
    const UINT64 capacities[] = {17339ULL * 256, REFERENCE_BLOCKS_4K - 256,
                                 REFERENCE_BLOCKS_4K + 256, (1ULL << 32)};
    for (UINTN i = 0; i < sizeof(capacities) / sizeof(capacities[0]); ++i) {
        const UINT64 blocks = capacities[i];
        setup_recovery(4096, V3, blocks);
        assert(init() == EFI_SUCCESS);
        UINT64 size;
        const char *type;
        assert(fb_storage_target_info(&storage, "macos-data", &type, &size));
        assert(!strcmp(type, "apfs") && size == (blocks - 256 - 8192 - 4430080) * 4096);
        allowed("userdata", &system_part);
        allowed("efi", &esp);
        denied("macos-data");
        denied("q8b-log");
        denied("earlylog");
        fb_storage_close(&storage);
    }
    for (int copy = 1; copy <= 2; ++copy) {
        setup(4096, V3);
        change_after_read = copy;
        reject_raw();
    }
    setup(4096, V3);
    assert(init() == EFI_SUCCESS);
    ++disk.media.LastBlock;
    denied("efi");
    denied("macos-system");
    unsigned lines = 0;
    assert(fb_storage_oem_cmd(&storage, "read-earlylog", check_early_log, &lines, NULL, 0) < 0);
    assert(!lines);
    fb_storage_close(&storage);
    setup(4096, V3);
    assert(init() == EFI_SUCCESS);
    expected = &system_part;
    erasing = 0;
    transferred = 0;
    change_after_write = 1;
    assert(fb_storage_flash_target(&storage, "userdata", download + 1, sizeof(download) - 1, NULL, 0) < 0);
    assert(writes == 1 && !flushes && !allocations);
    fb_storage_close(&storage);
    setup(4096, LEGACY);
    assert(init() == EFI_SUCCESS);
    ++system_part.media.MediaId;
    denied("userdata");
    denied("earlylog");
    fb_storage_close(&storage);
    setup(4096, DUAL);
    disk.media.LastBlock += 256;
    assert(init() == EFI_SUCCESS);
    denied("earlylog");
    fb_storage_close(&storage);
}

static void check_failures(enum layout layout) {
    setup(4096, layout);
    bad_crc = 1;
    reject_raw();
    setup(512, layout);
    different_backup = 1;
    reject_raw();
    setup(4096, layout);
    entries[128 + 48] = 1;
    reject_raw();
    setup(4096, layout);
    entries[256] ^= 1;
    reject_raw();
    setup(4096, layout);
    memcpy(entries + 128, entries + 256, sizeof(EFI_GUID)); /* Data type on the system slot */
    reject_raw();
    setup(512, layout);
    entries[256 + 16] ^= 1;
    data_part.hd.Signature[0] ^= 1;
    reject_raw();
    setup(4096, layout);
    entries[256 + 48] = 1;
    reject_raw();
    setup(4096, layout);
    put64(entries + 256 + 40, 31237886);
    data_part.hd.PartitionSize--;
    data_part.media.LastBlock--;
    reject_raw();
    setup(4096, LEGACY);
    memcpy(entries + 128, layout == V3 ? &apfs_type : &data_type_v2, sizeof(EFI_GUID));
    reject_raw();
    setup(4096, layout);
    entries[4 * 128 + 16] = 1;
    reject_raw();
    setup(4096, layout);
    entries[384 + 16] ^= 1;
    log_part.hd.Signature[0] ^= 1;
    reject_raw();
    setup(4096, layout);
    memcpy(entries + 256 + 56, u"userdata", sizeof(u"userdata"));
    reject_raw();
    setup(4096, layout);
    data_part.hd.PartitionStart++;
    reject_raw();
    setup(512, layout);
    handles[count++] = &system_part;
    reject_raw();
    setup(4096, layout);
    other = esp;
    other.lun = 1;
    handles[count++] = &other;
    image.DeviceHandle = NULL;
    assert(EFI_ERROR(init()));
    denied("userdata");
    setup(4096, layout);
    disk.lun = 1;
    reject_raw();
    setup(4096, layout);
    disk.media.ReadOnly = TRUE;
    reject_raw();
    assert(fb_storage_target_info(&storage, "userdata", NULL, NULL));
    setup(512, layout);
    other = system_part;
    other.lun = 1;
    other.io.Media = &other.media;
    handles[count++] = &other;
    assert(init() == EFI_SUCCESS);
    allowed("userdata", &system_part);
    fb_storage_close(&storage);
    setup(4096, layout);
    assert(init() == EFI_SUCCESS);
    expected = &system_part;
    erasing = 1;
    transferred = 0;
    write_status = EFI_DEVICE_ERROR;
    assert(fb_storage_erase_target(&storage, "userdata", NULL, 0) < 0 && writes == 1 && !flushes);
    transferred = 0;
    write_status = EFI_SUCCESS;
    flush_status = EFI_TIMEOUT;
    assert(fb_storage_erase_target(&storage, "macos-system", NULL, 0) < 0 && writes == 2 && flushes == 1);
    assert(!allocations);
    fb_storage_close(&storage);
}

int main(void) {
    check_layout(4096, V3);
    check_layout(512, V3);
    check_layout(4096, V2);
    check_layout(512, V2);
    check_layout(4096, LEGACY);
    check_layout(512, LEGACY);
    check_layout(4096, DUAL);
    check_legacy_esp();
    check_recovery_ufs();
    check_native_boundaries();
    check_failures(V3);
    check_failures(V2);
    puts("PASS: Fastboot APFS and legacy GPT binding, system alias, protected regions and aligned transfers");
    return 0;
}
