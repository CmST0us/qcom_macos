/* Host-only EFI fixture. Every permitted read must target the selected
 * disk, even when another namespace presents the same partition GUIDs. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "boot_log_reader.h"
#include "../../board/package/QcomMacosBootHealth.h"

enum { REFERENCE_BLOCKS_4K = 31246336, REFERENCE_LOG_4K = 31237888 };

static const EFI_GUID esp_guid = {
    0xb8a21cc3, 0xff53, 0x4af4, {0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda}
};
static const EFI_GUID userdata_guid = {
    0x91a50c01, 0x7d42, 0x4888, {0x9f, 0x1a, 0x2b, 0x3c, 0x4d, 0x5e, 0x6f, 0x70}
};
static const EFI_GUID system_guid = {
    0xe5d704f9, 0x4d0c, 0x5c18, {0x9e, 0x4f, 0x2a, 0x93, 0x4a, 0x36, 0x9d, 0x89}
};
static const EFI_GUID data_guid = {
    0x5f5ca125, 0xa768, 0x5251, {0x8f, 0x14, 0x8f, 0x43, 0x1f, 0x07, 0xcd, 0x73}
};
static const EFI_GUID log_guid = {
    0x8f127ff0, 0x8f61, 0x55b4, {0xab, 0x10, 0xe6, 0x8c, 0x04, 0xac, 0xbb, 0x6a}
};

struct device_path {
    EFI_DEVICE_PATH_PROTOCOL pci;
    UINT8 function, device;
    EFI_DEVICE_PATH_PROTOCOL ufs;
    UINT8 target, lun;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
};

#pragma pack(push, 1)
struct nvme_path {
    EFI_DEVICE_PATH_PROTOCOL pci;
    UINT8 function, device;
    EFI_DEVICE_PATH_PROTOCOL nvme;
    UINT32 nsid;
    UINT64 eui;
    HARDDRIVE_DEVICE_PATH hd;
    EFI_DEVICE_PATH_PROTOCOL end;
};
#pragma pack(pop)

struct device {
    struct device_path path;
    struct nvme_path nvme;
    UINT8 custom[160];
    EFI_DEVICE_PATH_PROTOCOL *base;
    EFI_BLOCK_IO_MEDIA media;
    EFI_BLOCK_IO_PROTOCOL io;
};

static struct device esp, userdata, extra, macos_system, macos_data, log_partition;
static struct device disk, other;
static struct boot_log_fixture {
    EFI_HANDLE devices[8];
    UINTN count;
    struct device *expected;
    EFI_HANDLE *handles;
    UINT8 *pool;
    UINTN pool_bytes;
    UINT64 relative, absolute_4k;
    EFI_STATUS locate_status, allocate_status, read_status, guard_status;
    unsigned reads, gpt_reads, change_after, guard_reads, phase;
    int nvme, automatic, apfs;
} fixture;
static UINT8 raw[4096];
static struct boot_log_media observed;

static EFI_STATUS handle_protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    struct device *dev = handle;
    if (guid_eq(guid, &gEfiDevicePathProtocolGuid)) {
        if (!dev->base) return EFI_NOT_FOUND;
        *out = dev->base;
    } else {
        assert(guid_eq(guid, &gEfiBlockIoProtocolGuid));
        *out = &dev->io;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS locate_handles(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                                 UINTN *count, EFI_HANDLE **out) {
    assert(type == ByProtocol && guid_eq(guid, &gEfiBlockIoProtocolGuid) && !key);
    if (fixture.locate_status) return fixture.locate_status;
    assert(!fixture.handles);
    fixture.handles = malloc(sizeof(fixture.devices));
    assert(fixture.handles);
    memcpy(fixture.handles, fixture.devices, sizeof(fixture.devices));
    *out = fixture.handles;
    *count = fixture.count;
    return EFI_SUCCESS;
}

static EFI_STATUS allocate_pool(EFI_MEMORY_TYPE type, UINTN bytes, void **out) {
    assert(type == EfiLoaderData && !fixture.pool);
    if (fixture.allocate_status) return fixture.allocate_status;
    /* Give the reader only the normal 8-byte pool alignment. */
    UINT8 *base = malloc(bytes + 8);
    assert(base);
    fixture.pool = base + 8;
    fixture.pool_bytes = bytes;
    *out = fixture.pool;
    return EFI_SUCCESS;
}

static EFI_STATUS free_pool(void *buffer) {
    assert(buffer);
    if (buffer == fixture.handles) {
        free(fixture.handles);
        fixture.handles = NULL;
    } else {
        assert(buffer == fixture.pool);
        free(fixture.pool - 8);
        fixture.pool = NULL;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS read_blocks(EFI_BLOCK_IO_PROTOCOL *io, UINT32 media_id, UINT64 lba,
                              UINTN bytes, void *buffer) {
    assert(io == &fixture.expected->io && media_id == fixture.expected->media.MediaId);
    assert(!fixture.reads && lba == fixture.relative && bytes == sizeof(raw));
    assert(fixture.pool && (UINT8 *)buffer >= fixture.pool);
    assert((UINT8 *)buffer + bytes <= fixture.pool + fixture.pool_bytes);
    assert(!io->Media->IoAlign || (uintptr_t)buffer % io->Media->IoAlign == 0);
    fixture.reads++;
    /* A failed device read can still have overwritten its DMA buffer. */
    memcpy(buffer, raw, bytes);
    return fixture.read_status;
}

static EFI_STATUS calculate_crc(const void *data, UINTN bytes, UINT32 *out) {
    *out = qcom_macos_health_crc(data, (unsigned)bytes);
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {
    .HandleProtocol = handle_protocol, .LocateHandleBuffer = locate_handles,
    .AllocatePool = allocate_pool, .FreePool = free_pool, .CalculateCrc32 = calculate_crc
};

static void partition(struct device *dev, UINT32 number, const EFI_GUID *guid,
                      UINT64 start, UINT64 blocks, UINT32 block_size) {
    *dev = (struct device){
        .path = {
            .pci = {1, 1, {6, 0}}, .device = 4,
            .ufs = {3, 0x19, {6, 0}}, .target = 1,
            .hd = {
                .Header = {MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, {42, 0}},
                .PartitionNumber = number, .PartitionStart = start, .PartitionSize = blocks,
                .MBRType = 2, .SignatureType = SIGNATURE_TYPE_GUID
            },
            .end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}}
        },
        .base = &dev->path.pci,
        .media = {
            .MediaId = number + 30, .MediaPresent = TRUE, .LogicalPartition = TRUE,
            .BlockSize = block_size, .IoAlign = 4096, .LastBlock = blocks - 1
        },
        .io = {.Media = &dev->media, .ReadBlocks = read_blocks}
    };
    memcpy(dev->path.hd.Signature, guid, sizeof(*guid));
}

static void setup(UINT32 block_size) {
    UINT64 scale = 4096 / block_size;
    partition(&esp, 1, &esp_guid, 256 * scale, 131072 * scale, block_size);
    partition(&userdata, 2, &userdata_guid, 131328 * scale, 31114752 * scale, block_size);
    partition(&extra, 2, &userdata_guid, 131328 * scale, 31114752 * scale, block_size);
    extra.path.lun = 1;
    fixture = (struct boot_log_fixture){
        .devices = {&extra, &esp, &userdata}, .count = 3, .expected = &userdata,
        .relative = 31106560 * scale, .absolute_4k = REFERENCE_LOG_4K
    };
}

static void setup_full_capacity(UINT32 block_size, UINT64 blocks_4k) {
    UINT64 scale = 4096 / block_size;
    const UINT64 log_first = blocks_4k / 256 * 256 - 256 - 8192;
    setup(block_size);
    partition(&macos_system, 2, &system_guid, 131328 * scale, 4298752 * scale, block_size);
    partition(&macos_data, 3, &data_guid, 4430080 * scale, (log_first - 4430080) * scale, block_size);
    partition(&log_partition, 4, &log_guid, log_first * scale, 8192 * scale, block_size);
    fixture = (struct boot_log_fixture){
        .devices = {&log_partition, &macos_data, &esp, &macos_system, &extra},
        .count = 5, .expected = &log_partition, .relative = 0, .absolute_4k = log_first
    };
}

static void setup_full(UINT32 block_size) {
    setup_full_capacity(block_size, REFERENCE_BLOCKS_4K);
}

static EFI_STATUS attempt(void) {
    _Alignas(16) UINT8 output[sizeof(raw) + 2];
    memset(output, 0xa5, sizeof(output));
    UINT64 first_lba = UINT64_MAX;
    observed = (struct boot_log_media){
        .nvme = fixture.nvme, .automatic = fixture.automatic, .apfs = fixture.apfs
    };
    EFI_STATUS status = read_boot_log(&services, &esp, output + 1, &first_lba, &observed);
    assert(!fixture.pool && !fixture.handles);
    if (status == EFI_SUCCESS) {
        assert(fixture.reads == 1 && first_lba == fixture.absolute_4k);
        assert(output[0] == 0xa5 && output[sizeof(output) - 1] == 0xa5);
        assert(memcmp(output + 1, raw, sizeof(raw)) == 0);
    } else {
        assert(EFI_ERROR(status) && first_lba == UINT64_MAX);
        for (size_t i = 0; i < sizeof(output); i++) assert(output[i] == 0xa5);
    }
    return status;
}

static void reject_before_read(void) {
    assert(EFI_ERROR(attempt()));
    assert(!fixture.reads);
}

/* Construct the wire image independently of the loader's GPT structs.
 * Materialize only the two GPT regions, guard and health blocks. */
enum { TABLE_BYTES = 128 * 128, MIB = 1 << 20 };
static UINT8 primary[TABLE_BYTES + 4096], backup[TABLE_BYTES + 4096];

static void put32(UINT8 *dst, UINT32 value) { memcpy(dst, &value, sizeof(value)); }
static void put64(UINT8 *dst, UINT64 value) { memcpy(dst, &value, sizeof(value)); }

static void sign_header(UINT8 *header, const UINT8 *entries) {
    put32(header + 88, qcom_macos_health_crc(entries, TABLE_BYTES));
    put32(header + 16, 0);
    put32(header + 16, qcom_macos_health_crc(header, 92));
}

static EFI_STATUS read_namespace(EFI_BLOCK_IO_PROTOCOL *io, UINT32 id, UINT64 lba,
                                 UINTN bytes, void *buffer) {
    assert(io == &disk.io && id == 17);
    assert((uintptr_t)buffer % disk.media.IoAlign == 0);
    if (bytes == sizeof(raw)) {
        assert(fixture.gpt_reads == 2);
        if (lba == 4430079ULL * (4096 / disk.media.BlockSize)) {
            ++fixture.guard_reads;
            assert(fixture.guard_reads == 1);
            memset(buffer, 0xff, bytes);
            if (fixture.phase) {
                memcpy(buffer, "Q8BREC01", 8);
                put32((UINT8 *)buffer + 12, fixture.phase);
            }
            return fixture.guard_status;
        }
        EFI_STATUS status = read_blocks(io, id, lba, bytes, buffer);
        if (fixture.change_after == 3) disk.media.MediaId++;
        if (fixture.change_after == 4) esp.media.MediaId++;
        return status;
    }
    assert(bytes == TABLE_BYTES + disk.media.BlockSize);
    assert(fixture.gpt_reads < 2 && !fixture.reads);
    assert(lba == (fixture.gpt_reads ? disk.media.LastBlock - TABLE_BYTES / disk.media.BlockSize : 1));
    memcpy(buffer, fixture.gpt_reads ? backup : primary, bytes);
    fixture.gpt_reads++;
    if (fixture.change_after == fixture.gpt_reads) disk.media.MediaId++;
    return EFI_SUCCESS;
}

static void nvme_path(struct device *dev) {
    dev->nvme = (struct nvme_path){
        .pci = {1, 1, {6, 0}}, .device = 4, .nvme = {3, 0x17, {16, 0}},
        .nsid = 7, .eui = 0x0123456789abcdefULL, .hd = dev->path.hd,
        .end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}}
    };
    dev->base = &dev->nvme.pci;
}

static void setup_nvme(UINT32 sector, UINT64 capacity) {
    static const UINT8 guid[16] = {
        0xe9, 0xa0, 0x84, 0x0e, 0x4e, 0x93, 0xd8, 0x4f, 0xbc, 0x73, 0x96, 0xb7, 0xc0, 0x83, 0x38, 0xac
    };
    assert(capacity % sector == 0);
    const UINT64 last = capacity / sector - 1;
    const UINT64 mib = MIB / sector;
    const UINT64 log_mib = capacity / MIB - 33;
    const UINT64 starts[] = {1, 513, 17305, log_mib, log_mib + 32};
    struct device *parts[] = {&esp, &macos_system, &macos_data, &log_partition};
    const EFI_GUID *ids[] = {&esp_guid, &system_guid, &data_guid, &log_guid};
    memset(primary, 0, sizeof(primary));
    for (unsigned i = 0; i < 4; i++) {
        UINT64 first = starts[i] * mib, end = starts[i + 1] * mib;
        partition(parts[i], i + 1, ids[i], first, end - first, sector);
        nvme_path(parts[i]);
        UINT8 *entry = primary + sector + i * 128;
        memcpy(entry, &qcom_macos_full[i].type, 16);
        memcpy(entry + 16, ids[i], 16);
        put64(entry + 32, first);
        put64(entry + 40, end - 1);
        for (unsigned n = 0; qcom_macos_full[i].name[n]; n++) entry[56 + 2 * n] = qcom_macos_full[i].name[n];
    }
    memcpy(primary, "EFI PART", 8);
    put32(primary + 8, 0x10000);
    put32(primary + 12, 92);
    put64(primary + 24, 1);
    put64(primary + 32, last);
    put64(primary + 40, mib);
    put64(primary + 48, starts[4] * mib - 1);
    memcpy(primary + 56, guid, sizeof(guid));
    put64(primary + 72, 2);
    put32(primary + 80, 128);
    put32(primary + 84, 128);
    sign_header(primary, primary + sector);
    memcpy(backup, primary + sector, TABLE_BYTES);
    UINT8 *mirror = backup + TABLE_BYTES;
    memcpy(mirror, primary, sector);
    put64(mirror + 24, last);
    put64(mirror + 32, 1);
    put64(mirror + 72, last - TABLE_BYTES / sector);
    sign_header(mirror, backup);

    disk = (struct device){
        .media = {.MediaId = 17, .MediaPresent = TRUE, .BlockSize = sector,
                  .LastBlock = last, .IoAlign = 65536, .ReadOnly = TRUE},
        .io = {.Media = &disk.media, .ReadBlocks = read_namespace}
    };
    nvme_path(&disk);
    disk.nvme.hd.Header = disk.nvme.end;
    other = disk;
    other.base = &other.nvme.pci;
    other.io.Media = &other.media;
    other.nvme.nsid++;
    fixture = (struct boot_log_fixture){
        .nvme = 1, .expected = &disk, .absolute_4k = log_mib * 256, .relative = log_mib * mib,
        .devices = {&other, &esp, &disk, &log_partition, &macos_data, &macos_system}, .count = 6
    };
}

static void test_j3_path(void) {
    /* VenHw/PcieRoot(2)/Pci(0,0)/Pci(0,0)/Pci(3,0)/Pci(0,0)/NVMe(1)/HD(1,...). */
    UINT8 path[20 + 12 + 4 * 6 + 16 + sizeof(HARDDRIVE_DEVICE_PATH)] = {1, 4, 20, 0};
    const UINT8 acpi[] = {2, 1, 12, 0, 0xd0, 0x41, 8, 0x0a, 2, 0, 0, 0};
    memcpy(path + 20, acpi, sizeof(acpi));
    for (unsigned i = 0; i < 4; i++) {
        const UINT8 hop[] = {1, 1, 6, 0, 0, i == 2 ? 3 : 0};
        memcpy(path + 32 + 6*i, hop, sizeof(hop));
    }
    const UINT8 ns[16] = {3, 0x17, 16, 0, 1};
    memcpy(path + 56, ns, sizeof(ns));
    struct boot_log_partition part = {.path = (void *)path, .hd = (void *)(path + 72)};
    struct boot_log_media media = {.nvme = 1};
    assert(boot_log_namespace(&part, &media) && media.nsid == 1);
    path[28] = 5;
    assert(!boot_log_namespace(&part, &media));
    path[28] = 2;
    path[49] = 7;
    assert(!boot_log_namespace(&part, &media));
    memcpy(path + 44, ns, sizeof(ns));
    part.hd = (void *)(path + 60);
    assert(boot_log_namespace(&part, &media));
    path[42] = 1;
    assert(!boot_log_namespace(&part, &media));
}

static void set_prefix(struct device *dev, const UINT8 *prefix, UINTN length) {
    assert(length + sizeof(dev->path.hd) + sizeof(dev->path.end) <= sizeof(dev->custom));
    memcpy(dev->custom, prefix, length);
    if (dev->media.LogicalPartition) {
        memcpy(dev->custom + length, &dev->path.hd, sizeof(dev->path.hd));
        length += sizeof(dev->path.hd);
    }
    const EFI_DEVICE_PATH_PROTOCOL end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}};
    memcpy(dev->custom + length, &end, sizeof(end));
    dev->base = (void *)dev->custom;
}

static void set_disk_prefix(const UINT8 *prefix, UINTN size) {
    set_prefix(&disk, prefix, size);
    set_prefix(&esp, prefix, size);
    set_prefix(&macos_system, prefix, size);
    set_prefix(&macos_data, prefix, size);
    set_prefix(&log_partition, prefix, size);
}

static const UINT8 virtio_pci[] = {2, 1, 12, 0, 0xd0, 0x41, 3, 0x0a, 0, 0, 0, 0, 1, 1, 6, 0, 0, 5};
static const UINT8 pci_ufs[] = {1, 1, 6, 0, 0, 4, 3, 0x19, 6, 0, 1, 0};

static void setup_auto_capacity(UINT32 sector, int nvme, UINT64 capacity) {
    /* Equal capacities give both transports exactly the same extents.
     * Only the disk GUID differs between the two GPTs. */
    setup_nvme(sector, capacity);
    fixture.automatic = 1;
    fixture.nvme = 0;
    if (nvme) return;
    static const UINT8 lun_guid[16] = {
        0x38, 0x51, 0x4e, 0x8a, 0x00, 0x42, 0x41, 0x4d, 0x83, 0x4f, 0x53, 0x32, 0x37, 0x32, 0x30, 0x32
    };
    memcpy(primary + 56, lun_guid, sizeof(lun_guid));
    memcpy(backup + TABLE_BYTES + 56, lun_guid, sizeof(lun_guid));
    sign_header(primary, primary + sector);
    sign_header(backup + TABLE_BYTES, backup);
    if (sector == 512) set_disk_prefix(virtio_pci, sizeof(virtio_pci));
    else set_disk_prefix(pci_ufs, sizeof(pci_ufs));
}

static void setup_auto(UINT32 sector, int nvme) {
    setup_auto_capacity(sector, nvme, REFERENCE_BLOCKS_4K * 4096ULL);
}

static void test_auto_disk(UINT32 sector, int nvme) {
    const UINTN prefix = nvme ? 22 : (sector == 512 ? sizeof(virtio_pci) : sizeof(pci_ufs));
    setup_auto(sector, nvme);
    assert(attempt() == EFI_SUCCESS && fixture.gpt_reads == 2);
    assert(observed.valid_esp && observed.verified && observed.nvme == nvme);
    assert(observed.nsid == (nvme ? 7u : 0u) && observed.block_size == sector);
    assert(observed.last_lba == REFERENCE_BLOCKS_4K * (4096ULL / sector) - 1);
    assert(fixture.guard_reads == 1 && !observed.recovery_pending);
    for (unsigned phase = 1; phase <= 3; ++phase) {
        setup_auto(sector, nvme);
        fixture.phase = phase;
        assert(attempt() == EFI_NOT_READY && observed.recovery_pending && !observed.verified);
        assert(fixture.guard_reads == 1 && !fixture.reads);
    }
    setup_auto(sector, nvme);
    fixture.guard_status = EFI_TIMEOUT;
    assert(attempt() == EFI_TIMEOUT && !observed.recovery_pending && !observed.verified);
    assert(fixture.guard_reads == 1 && !fixture.reads);
    setup_auto(sector, nvme);
    fixture.count = 3; /* Firmware publishes only the ESP and the disk. */
    assert(attempt() == EFI_SUCCESS);
    setup_auto(sector, nvme);
    fixture.count = 2; /* A different disk and the ESP. */
    reject_before_read();
    setup_auto(sector, nvme);
    fixture.devices[1] = &other; /* Loaded image handle missing from Block I/O. */
    reject_before_read();
    setup_auto(sector, nvme);
    fixture.devices[fixture.count++] = &disk;
    reject_before_read();
    setup_auto(sector, nvme);
    fixture.devices[fixture.count++] = &esp;
    reject_before_read();
    setup_auto(sector, nvme);
    fixture.devices[fixture.count++] = &macos_data;
    reject_before_read();
    setup_auto(sector, nvme);
    disk.media.RemovableMedia = TRUE;
    reject_before_read();
    setup_auto(sector, nvme);
    esp.media.RemovableMedia = TRUE;
    reject_before_read();
    setup_auto(sector, nvme);
    ((UINT8 *)disk.base)[5]++;
    reject_before_read();
    setup_auto(sector, nvme);
    ((UINT8 *)macos_system.base)[prefix + sizeof(HARDDRIVE_DEVICE_PATH) + 1] = 1;
    reject_before_read();
    setup_auto(sector, nvme);
    ((UINT8 *)log_partition.base)[prefix + 24] ^= 1; /* Signature */
    reject_before_read();
    setup_auto(sector, nvme);
    ((UINT8 *)esp.base)[prefix + 8]++; /* ESP first LBA */
    reject_before_read();
    setup_auto(sector, nvme);
    primary[56] ^= 1;
    sign_header(primary, primary + sector);
    reject_before_read();
    assert(fixture.gpt_reads == 1 && !observed.verified);
    setup_auto(sector, nvme);
    backup[256] ^= 1; /* Re-sign a non-APFS Data type. */
    sign_header(backup + TABLE_BYTES, backup);
    reject_before_read();
    assert(fixture.gpt_reads == 2 && !observed.verified);
    setup_auto(sector, nvme);
    fixture.change_after = 4;
    assert(attempt() == BOOT_LOG_MEDIA_CHANGED && !observed.verified);
    setup_auto(sector, nvme);
    fixture.read_status = EFI_TIMEOUT;
    assert(attempt() == EFI_TIMEOUT && observed.verified && fixture.reads == 1);
    setup_auto(sector, nvme);
    fixture.read_status = BOOT_LOG_NO_MEDIA;
    assert(attempt() == BOOT_LOG_NO_MEDIA && !observed.verified);
}

static void test_auto_paths(void) {
    const UINT8 virtio_mmio[] = {1, 4, 28, 0, 0x9e, 0xca, 0x7d, 0x83, 0x74, 0xe8, 0x82, 0x4d,
                                 0xb2, 0x9a, 0x23, 0xfe, 0x0e, 0x23, 0xd1, 0xe2, 0, 0x3e, 0, 0x0a, 0, 0, 0, 0};
    const UINT8 lu0[] = {1, 4, 20, 0, 0xc1, 0x45, 0x08, 0x86, 0x09, 0xbe, 0x55, 0x43,
                         0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a};
    const UINT8 vendor_ufs[] = {1, 4, 20, 0, 0x42, 0x63, [20] = 3, 0x19, 6, 0, 0, 0};
    const UINT8 j3[60] = {
        1, 4, 20, 0, 0x66, 0x86, 0x07, 0xbb, 0xad, 0xc0, 0x1e, 0x41,
        0x98, 0x18, 0x3a, 0xc5, 0xe7, 0x68, 0x0b, 0x47,
        2, 1, 12, 0, 0xd0, 0x41, 8, 0x0a, 2, 0, 0, 0,
        1, 1, 6, 0, 0, 0, 1, 1, 6, 0, 0, 0, 3, 0x17, 16, 0, 7
    };
    setup_auto(4096, 1);
    set_disk_prefix(j3, sizeof(j3));
    assert(attempt() == EFI_SUCCESS && observed.verified && observed.nsid == 7);
    setup_auto(4096, 1);
    set_disk_prefix(j3, sizeof(j3));
    disk.custom[19]++;
    reject_before_read();
    setup_auto(512, 1);
    UINT8 pci_nvme[sizeof(virtio_pci) + 16];
    memcpy(pci_nvme, virtio_pci, sizeof(virtio_pci));
    memcpy(pci_nvme + sizeof(virtio_pci), j3 + sizeof(j3) - 16, 16);
    set_disk_prefix(pci_nvme, sizeof(pci_nvme));
    assert(attempt() == EFI_SUCCESS && observed.verified && observed.nsid == 7);
    setup_auto(512, 0);
    set_disk_prefix(pci_ufs, sizeof(pci_ufs));
    reject_before_read();
    assert(!fixture.gpt_reads);
    setup_auto(512, 0);
    set_disk_prefix(virtio_mmio, sizeof(virtio_mmio));
    assert(attempt() == EFI_SUCCESS && observed.verified && !observed.nvme);
    const UINT64 blocks[] = {17339ULL * 256, REFERENCE_BLOCKS_4K - 256, REFERENCE_BLOCKS_4K,
                             REFERENCE_BLOCKS_4K + 1, REFERENCE_BLOCKS_4K + 256,
                             (64ULL << 18) + 255, (256ULL << 18) + 13, 1ULL << 32};
    for (UINTN i = 0; i < sizeof(blocks) / sizeof(blocks[0]); ++i) {
        for (int automatic = 0; automatic <= 1; ++automatic) {
            setup_auto_capacity(4096, 0, blocks[i] * 4096);
            fixture.automatic = automatic;
            fixture.apfs = 1;
            if (automatic) set_disk_prefix(lu0, sizeof(lu0));
            else set_disk_prefix(vendor_ufs, sizeof(vendor_ufs));
            assert(attempt() == EFI_SUCCESS && observed.verified && !observed.nvme && !observed.virtio);
            assert(observed.last_lba == blocks[i] - 1 && fixture.gpt_reads == 2 && fixture.guard_reads == 1);
        }
    }
    setup_auto(4096, 0);
    set_disk_prefix(vendor_ufs, sizeof(vendor_ufs));
    fixture.count = 3; /* Only the ESP and its parent are visible on this LUN. */
    assert(attempt() == EFI_SUCCESS && observed.verified && !observed.nvme);
    setup_auto(4096, 0);
    set_disk_prefix(vendor_ufs, sizeof(vendor_ufs));
    fixture.automatic = 0;
    fixture.apfs = 1;
    fixture.phase = QCOM_MACOS_RECOVERY_READY;
    assert(attempt() == EFI_NOT_READY && observed.recovery_pending && !fixture.reads);
    setup_auto(512, 0);
    set_disk_prefix(lu0, sizeof(lu0));
    reject_before_read();
    assert(!fixture.gpt_reads);
    setup_auto(4096, 0);
    set_disk_prefix(lu0, sizeof(lu0));
    disk.custom[19]++;
    reject_before_read();
    setup_auto(4096, 0);
    disk.media.LastBlock++; /* Same aligned Data end, wrong alternate LBA. */
    reject_before_read();
    assert(fixture.gpt_reads == 1 && !fixture.guard_reads);
    setup_auto_capacity(4096, 0, (64ULL << 30) + 4096);
    put64(backup + 256 + 40, REFERENCE_LOG_4K - 1); /* Re-signed stale Data length. */
    sign_header(backup + TABLE_BYTES, backup);
    reject_before_read();
    assert(fixture.gpt_reads == 2 && !fixture.guard_reads);
    setup_auto(4096, 0);
    disk.media.LastBlock = 17338ULL * 256 - 1; /* Empty Data. */
    reject_before_read();
    assert(!fixture.gpt_reads);
    setup_auto(4096, 1);
    set_disk_prefix(lu0, sizeof(lu0)); /* NVMe GPT on a UFS path */
    reject_before_read();
    assert(fixture.gpt_reads == 1);
    const UINT8 nvme[22] = {1, 1, 6, 0, 0, 4, 3, 0x17, 16, 0, 7};
    setup_auto(4096, 0);
    set_disk_prefix(nvme, sizeof(nvme));
    reject_before_read();
    assert(fixture.gpt_reads == 1 && observed.nvme);
    setup_auto(4096, 1);
    esp.nvme.nsid = disk.nvme.nsid = 0;
    reject_before_read();
    setup_auto(4096, 1);
    other.nvme.nsid = disk.nvme.nsid;
    other.nvme.eui++;
    reject_before_read();
    setup_full(4096);
    fixture.automatic = 1; /* Matching HD() siblings alone cannot prove the parent GPT. */
    reject_before_read();
    setup(4096);
    fixture.automatic = 1; /* No fallback to a legacy userdata window. */
    reject_before_read();

    static const struct { UINTN size; UINT8 bytes[40]; } invalid[] = {
        {20, {1, 4, 20, 0, 0x42, 0x63}}, /* Unknown vendor without UFS */
        {26, {1, 4, 20, 0, [20] = 3, 5, 6, 0, 0, 0}}, /* Vendor plus USB */
        {26, {1, 4, 20, 0, [20] = 3, 0x19, 6, 0, 1, 0}}, /* Wrong target */
        {26, {1, 4, 20, 0, [20] = 3, 0x19, 6, 0, 0, 1}}, /* Wrong LUN */
        {26, {1, 4, 20, 0, 0x77, 0xd4, 0x90, 0x8d, 0xa3, 0x39, 0x38, 0x4a,
              0xab, 0x9e, 0x58, 0x6f, 0xf6, 0x9e, 0xd0, 0x51, 3, 0x19, 6, 0, 0, 0}}, /* LU1 plus UFS(0,0) */
        {6, {3, 0x19, 6, 0, 0, 0}}, /* Short-form UFS */
        {12, {1, 1, 6, 0, 0, 4, 3, 0x19, 6, 0, 1, 1}}, /* LUN 1 */
        {12, {1, 1, 6, 0, 0, 4, 3, 5, 6, 0, 0, 0}}, /* USB */
        {12, {1, 1, 6, 0, 0, 4, 3, 0x17, 6, 0, 0, 0}}, /* Short NVMe */
        {12, {1, 1, 6, 0, 0, 4, 4, 4, 6, 0, 0, 0}}, /* FilePath */
        {18, {1, 1, 6, 0, 0, 4, 3, 0x19, 6, 0, 1, 0, 3, 0x19, 6, 0, 1, 0}},
        {28, {1, 1, 6, 0, 0, 4, 3, 0x19, 6, 0, 1, 0, 3, 0x17, 16, 0, 7}},
        {28, {1, 1, 6, 0, 0, 4, 3, 0x17, 16, 0, 7, [22] = 3, 0x19, 6, 0, 1, 0}},
        {38, {1, 1, 6, 0, 0, 4, 3, 0x17, 16, 0, 7, [22] = 3, 0x17, 16, 0, 7}},
        {16, {1, 4, 16, 0}} /* Truncated VenHw */
    };
    for (UINTN i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        setup_auto(4096, 0);
        set_disk_prefix(invalid[i].bytes, invalid[i].size);
        reject_before_read();
        assert(!observed.valid_esp && !fixture.gpt_reads);
    }
}

static void test_nvme(UINT32 sector) {
    const UINT64 capacities[] = {
        127984992256ULL, 256ULL << 30, 512110190592ULL, 1000204886016ULL, 4000787030016ULL,
        (4ULL << 40) + sector, 16ULL << 40, (16ULL << 40) + MIB - sector
    };
    for (UINTN i = 0; i < sizeof(capacities) / sizeof(capacities[0]); i++) {
        setup_nvme(sector, capacities[i]);
        assert(attempt() == EFI_SUCCESS && fixture.gpt_reads == 2);
        assert(observed.verified && observed.nsid == 7 && observed.block_size == sector);
        assert(observed.last_lba == capacities[i] / sector - 1);
    }

    /* The XNU and installer limit applies after rounding down to whole MiB. */
    setup_nvme(sector, (16ULL << 40) + MIB);
    reject_before_read();
    assert(!fixture.gpt_reads);
    const UINT64 capacity = (4ULL << 40) + sector;
    setup_nvme(sector, capacity);
    fixture.count = 3; /* No partition handles apart from the ESP. */
    esp.nvme.eui = disk.nvme.eui = 0;
    assert(attempt() == EFI_SUCCESS);
    setup_nvme(sector, capacity);
    other.nvme.nsid = disk.nvme.nsid;
    other.nvme.device++;
    assert(attempt() == EFI_SUCCESS);
    setup_nvme(sector, capacity);
    other.nvme.nsid = disk.nvme.nsid;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.nvme.eui++;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.nvme.nsid++;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.nvme.device++;
    reject_before_read();
    setup_nvme(sector, capacity);
    esp.nvme.nsid = disk.nvme.nsid = 0;
    reject_before_read();
    setup_nvme(sector, capacity);
    esp.nvme.nsid = disk.nvme.nsid = UINT32_MAX;
    reject_before_read();
    setup_nvme(sector, capacity);
    esp.nvme.nvme.SubType = 0x19;
    reject_before_read();
    setup_nvme(sector, capacity);
    esp.nvme.pci = disk.nvme.pci = (EFI_DEVICE_PATH_PROTOCOL){3, 0x19, {6, 0}};
    reject_before_read();
    setup_nvme(sector, capacity);
    esp.nvme.hd.PartitionStart++;
    reject_before_read();
    setup_nvme(sector, capacity);
    macos_data.nvme.hd.PartitionSize--;
    macos_data.media.LastBlock--;
    reject_before_read();
    setup_nvme(sector, capacity);
    fixture.devices[fixture.count++] = &log_partition;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.media.LastBlock = UINT64_MAX / sector;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.media.LastBlock = (UINT64)17338 * MIB / sector - 1;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.media.LogicalPartition = TRUE;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.media.BlockSize = sector == 512 ? 4096 : 512;
    reject_before_read();
    setup_nvme(sector, capacity);
    disk.media.IoAlign = 12;
    reject_before_read();
    setup_nvme(sector, capacity);
    fixture.nvme = 0;
    reject_before_read();
    assert(!fixture.gpt_reads);
    setup_full(sector);
    fixture.nvme = 1;
    reject_before_read();

    /* Re-sign damaged headers and tables so CRC alone cannot pass a bad
     * disk identity, extent, type, label, attribute or extra partition. */
    const unsigned fields[] = {8, 12, 20, 24, 32, 40, 48, 56, 72, 80, 84};
    for (UINTN i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        setup_nvme(sector, capacity);
        primary[fields[i]] ^= 1;
        sign_header(primary, primary + sector);
        reject_before_read();
        assert(fixture.gpt_reads == 1 && !observed.verified);
    }
    const unsigned entries[] = {0, 128 + 16, 256 + 40, 384 + 32, 384 + 48, 384 + 57, 512};
    for (UINTN i = 0; i < sizeof(entries) / sizeof(entries[0]); i++) {
        setup_nvme(sector, capacity);
        backup[entries[i]] ^= 1;
        sign_header(backup + TABLE_BYTES, backup);
        reject_before_read();
        assert(fixture.gpt_reads == 2 && !observed.verified);
    }
    setup_nvme(sector, capacity);
    primary[16] ^= 1;
    reject_before_read();
    setup_nvme(sector, capacity);
    backup[TABLE_BYTES + 88] ^= 1;
    put32(backup + TABLE_BYTES + 16, 0);
    put32(backup + TABLE_BYTES + 16, qcom_macos_health_crc(backup + TABLE_BYTES, 92));
    reject_before_read();
    setup_nvme(sector, capacity);
    fixture.read_status = EFI_TIMEOUT;
    assert(attempt() == EFI_TIMEOUT && fixture.reads == 1 && observed.verified);
    for (unsigned transfer = 1; transfer <= 3; transfer++) {
        setup_nvme(sector, capacity);
        fixture.change_after = transfer;
        assert(attempt() == BOOT_LOG_MEDIA_CHANGED && !observed.verified);
        assert(fixture.gpt_reads + fixture.reads == transfer);
    }
    setup_nvme(sector, capacity);
    fixture.read_status = BOOT_LOG_NO_MEDIA;
    assert(attempt() == BOOT_LOG_NO_MEDIA && !observed.verified);
}

static void test_read(void) {
    /* A freshly provisioned, all-zero block is also a successful raw read. */
    setup(4096);
    assert(attempt() == EFI_SUCCESS);
    for (size_t i = 0; i < sizeof(raw); i++) raw[i] = (UINT8)(i * 13 + i / 512 + 5);

    const UINT32 alignments[] = {0, 1, 8, 512, 4096, 16384, 65536};
    for (size_t i = 0; i < sizeof(alignments) / sizeof(alignments[0]); i++) {
        setup(4096);
        userdata.media.IoAlign = alignments[i];
        userdata.media.ReadOnly = TRUE;
        assert(attempt() == EFI_SUCCESS);
    }
    setup(512);
    fixture.devices[0] = &userdata;
    fixture.devices[2] = &extra;
    assert(attempt() == EFI_SUCCESS);

    /* Exactly one log window and a different GPT offset, with a third,
     * adjacent partition on the same disk. */
    setup(512);
    partition(&userdata, 3, &userdata_guid, 1200000, 65536, 512);
    partition(&extra, 2, &(EFI_GUID){.Data1 = 7}, 1050624, 149376, 512);
    fixture.relative = 0;
    fixture.absolute_4k = 150000;
    assert(attempt() == EFI_SUCCESS);

    /* The development disk has its own slot-3 GUID and a smaller ESP. */
    setup(4096);
    partition(&esp, 1, &esp_guid, 256, 65536, 4096);
    partition(&extra, 2, &(EFI_GUID){.Data1 = 7}, 65792, 23592960, 4096);
    partition(&userdata, 3, &(EFI_GUID){0x124c6960, 0x40fe, 0x4d48,
              {0x8d, 0x66, 0x27, 0x4c, 0x51, 0xe5, 0x9c, 0xea}}, 23658752, 7587328, 4096);
    fixture.relative = 7587328 - 8192;
    assert(attempt() == EFI_SUCCESS);
    fixture.reads = 0;
    userdata.path.hd.PartitionStart++;
    reject_before_read();
}

static void test_identity(void) {
    setup(4096);
    userdata.path.device++;
    reject_before_read();
    setup(4096);
    userdata.base = &userdata.path.ufs;
    reject_before_read();
    setup(4096);
    esp.path.hd.Signature[0] ^= 1;
    reject_before_read();
    setup(4096);
    userdata.path.hd.Signature[15] ^= 1;
    reject_before_read();
    setup(4096);
    partition(&extra, 3, &userdata_guid, 32000000, 8192, 4096);
    fixture.devices[0] = &userdata;
    fixture.devices[2] = &extra;
    reject_before_read();
    setup(4096);
    userdata.path.hd.Header = userdata.path.end;
    userdata.media.LogicalPartition = FALSE;
    reject_before_read();
    setup(4096);
    esp.base = &esp.path.hd.Header;
    userdata.base = &userdata.path.hd.Header;
    reject_before_read();
    setup(4096);
    esp.base = NULL;
    reject_before_read();
    setup(4096);
    userdata.path.ufs.Length[0] = 0;
    reject_before_read();
    setup(4096);
    esp.path.pci.Length[1] = 0xff;
    reject_before_read();
    setup(4096);
    userdata.path.hd.Header.Length[0]--;
    reject_before_read();
    setup(4096);
    userdata.path.end.SubType = 1;
    reject_before_read();
    setup(4096);
    esp.path.hd.MBRType = 1;
    reject_before_read();
    setup(4096);
    userdata.path.hd.SignatureType = 1;
    reject_before_read();
}

static void test_dedicated_log(UINT32 block_size) {
    UINT64 scale = 4096 / block_size;
    /* Legacy HD()-only firmware can expose a dedicated log at other
     * capacities. A visible parent additionally fixes the end of Data. */
    const UINT64 blocks = (1ULL << 24) + 37;
    setup_full_capacity(block_size, blocks);
    assert(attempt() == EFI_SUCCESS && fixture.absolute_4k == (1ULL << 24) - 8448);
    setup_full_capacity(block_size, blocks);
    log_partition.path.hd.PartitionStart += 256 * scale;
    reject_before_read();
    setup_auto_capacity(block_size, 0, blocks * 4096);
    fixture.automatic = 0;
    fixture.expected = &log_partition;
    fixture.relative = 0;
    assert(attempt() == EFI_SUCCESS);
    fixture.reads = 0;
    disk.media.LastBlock += 256 * scale;
    reject_before_read();

    setup_full(block_size);
    log_partition.media.ReadOnly = TRUE;
    log_partition.media.IoAlign = 65536;
    assert(attempt() == EFI_SUCCESS);

    /* The firmware may publish no Block I/O handle for the APFS container.
     * Health still comes from the dedicated log at its own first block. */
    setup_full(block_size);
    fixture.devices[1] = &macos_system;
    fixture.count = 3;
    assert(attempt() == EFI_SUCCESS);

    setup_full(block_size);
    partition(&extra, 4, &log_guid, REFERENCE_LOG_4K * scale, 8192 * scale, block_size);
    extra.path.lun = 1;
    fixture.devices[0] = &extra;
    fixture.devices[4] = &log_partition;
    assert(attempt() == EFI_SUCCESS);

    setup_full(block_size);
    log_partition.path.lun = 1;
    reject_before_read();
    setup_full(block_size);
    log_partition.path.hd.Signature[15] ^= 1;
    reject_before_read();
    setup_full(block_size);
    log_partition.path.hd.PartitionNumber = 5;
    reject_before_read();
    setup_full(block_size);
    log_partition.path.hd.PartitionStart += scale;
    reject_before_read();
    setup_full(block_size);
    log_partition.media.BlockSize = block_size == 512 ? 4096 : 512;
    reject_before_read();
    setup_full(block_size);
    macos_data.path.hd.PartitionSize--;
    reject_before_read();
    setup_full(block_size);
    macos_data.media.LastBlock++;
    reject_before_read();
    setup_full(block_size);
    macos_system.path.hd.Signature[0] ^= 1;
    reject_before_read();
    for (int delta = -1; delta <= 1; delta += 2) {
        setup_full(block_size);
        partition(&log_partition, 4, &log_guid, REFERENCE_LOG_4K * scale, 8192 * scale + delta, block_size);
        reject_before_read();
    }
    /* Neither enumeration order nor a disjoint extent can disambiguate
     * legacy and dedicated log candidates on the same LUN. */
    for (unsigned i = 0; i < 2; i++) {
        setup_full(block_size);
        partition(&userdata, 2, &userdata_guid, 131328 * scale, 31106560 * scale, block_size);
        fixture.count = 3;
        fixture.devices[i] = &userdata;
        fixture.devices[1 - i] = &log_partition;
        reject_before_read();
    }
    setup_full(block_size);
    partition(&extra, 5, &log_guid, 32000000 * scale, 8192 * scale, block_size);
    reject_before_read();
    setup_full(block_size);
    partition(&log_partition, 4, &userdata_guid, REFERENCE_LOG_4K * scale, 8192 * scale, block_size);
    reject_before_read();
    setup_full(block_size);
    fixture.read_status = EFI_DEVICE_ERROR;
    assert(attempt() == EFI_DEVICE_ERROR && fixture.reads == 1);
}

static void test_bounds(void) {
    setup(4096);
    userdata.path.hd.PartitionStart--;
    reject_before_read();
    setup(4096);
    partition(&extra, 3, &(EFI_GUID){.Data1 = 7}, 31246079, 100, 4096);
    reject_before_read();
    setup(4096);
    userdata.path.hd.PartitionNumber = 1;
    reject_before_read();
    setup(4096);
    userdata.path.hd.PartitionNumber = 0;
    reject_before_read();
    setup(4096);
    userdata.path.hd.PartitionNumber = 129;
    reject_before_read();
    setup(4096);
    esp.path.hd.PartitionStart = 1;
    reject_before_read();
    setup(4096);
    userdata.path.hd.PartitionStart = UINT64_MAX - 10;
    reject_before_read();
    setup(4096);
    userdata.path.hd.PartitionStart = UINT64_MAX / 4096 - 1;
    reject_before_read();
    setup(4096);
    esp.path.hd.PartitionSize = 0;
    esp.media.LastBlock = UINT64_MAX;
    reject_before_read();
    setup(4096);
    partition(&userdata, 2, &userdata_guid, 131328, 8191, 4096);
    reject_before_read();
    setup(512);
    partition(&userdata, 2, &userdata_guid, 1050624, 65535, 512);
    reject_before_read();
    setup(512);
    userdata.path.hd.PartitionStart++;
    reject_before_read();
    setup(4096);
    userdata.media.LastBlock++;
    reject_before_read();
    setup(4096);
    esp.media.LastBlock--;
    reject_before_read();
    setup(4096);
    userdata.media.BlockSize = 512;
    reject_before_read();
    setup(4096);
    esp.media.BlockSize = userdata.media.BlockSize = 2048;
    reject_before_read();
}

static void test_errors(void) {
    setup(4096);
    userdata.media.IoAlign = 24;
    reject_before_read();
    setup(512);
    userdata.media.IoAlign = UINT32_MAX;
    reject_before_read();
    setup(4096);
    userdata.media.MediaPresent = FALSE;
    reject_before_read();
    setup(4096);
    userdata.media.LogicalPartition = FALSE;
    reject_before_read();
    setup(4096);
    esp.io.Media = NULL;
    reject_before_read();
    setup(4096);
    userdata.io.ReadBlocks = NULL;
    reject_before_read();
    setup(4096);
    fixture.locate_status = EFI_NOT_FOUND;
    reject_before_read();
    setup(4096);
    fixture.allocate_status = EFI_OUT_OF_RESOURCES;
    assert(attempt() == EFI_OUT_OF_RESOURCES && !fixture.reads);
    setup(4096);
    fixture.read_status = EFI_TIMEOUT;
    assert(attempt() == EFI_TIMEOUT && fixture.reads == 1);
    setup(512);
    fixture.read_status = 1; /* EFI warning */
    assert(EFI_ERROR(attempt()) && fixture.reads == 1);
}

int main(void) {
    test_read();
    test_identity();
    test_dedicated_log(4096);
    test_dedicated_log(512);
    test_j3_path();
    test_auto_paths();
    for (int nvme = 0; nvme <= 1; nvme++) {
        test_auto_disk(4096, nvme);
        test_auto_disk(512, nvme);
    }
    test_nvme(4096);
    test_nvme(512);
    test_bounds();
    test_errors();
    puts("PASS: auto and legacy UFS/NVMe, complete ESP paths, both GPTs, aligned 4K/512 reads and failures");
    return 0;
}
