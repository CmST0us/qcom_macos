/* Host-only EFI fixture. Every permitted read must target the selected
 * partition, even when another disk presents the same partition GUID. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "boot_log_reader.h"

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

struct device {
    struct device_path path;
    EFI_DEVICE_PATH_PROTOCOL *base;
    EFI_BLOCK_IO_MEDIA media;
    EFI_BLOCK_IO_PROTOCOL io;
};

static struct device esp, userdata, extra, macos_system, macos_data, log_partition;
static struct boot_log_fixture {
    EFI_HANDLE devices[5];
    UINTN count;
    struct device *expected;
    EFI_HANDLE *handles;
    UINT8 *pool;
    UINTN pool_bytes;
    UINT64 relative, absolute_4k;
    EFI_STATUS locate_status, allocate_status, read_status;
    unsigned reads;
} fixture;
static UINT8 raw[4096];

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

static EFI_BOOT_SERVICES services = {
    .HandleProtocol = handle_protocol, .LocateHandleBuffer = locate_handles,
    .AllocatePool = allocate_pool, .FreePool = free_pool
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
        .relative = 31106560 * scale, .absolute_4k = 31237888
    };
}

static void setup_full(UINT32 block_size) {
    UINT64 scale = 4096 / block_size;
    setup(block_size);
    partition(&macos_system, 2, &system_guid, 131328 * scale, 4298752 * scale, block_size);
    partition(&macos_data, 3, &data_guid, 4430080 * scale, 26807808 * scale, block_size);
    partition(&log_partition, 4, &log_guid, 31237888 * scale, 8192 * scale, block_size);
    fixture = (struct boot_log_fixture){
        .devices = {&log_partition, &macos_data, &esp, &macos_system, &extra},
        .count = 5, .expected = &log_partition, .relative = 0, .absolute_4k = 31237888
    };
}

static EFI_STATUS attempt(void) {
    _Alignas(16) UINT8 output[sizeof(raw) + 2];
    memset(output, 0xa5, sizeof(output));
    UINT64 first_lba = UINT64_MAX;
    EFI_STATUS status = read_boot_log(&services, &esp, output + 1, &first_lba);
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
    partition(&extra, 4, &log_guid, 31237888 * scale, 8192 * scale, block_size);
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
    macos_system.path.hd.Signature[0] ^= 1;
    reject_before_read();
    for (int delta = -1; delta <= 1; delta += 2) {
        setup_full(block_size);
        partition(&log_partition, 4, &log_guid, 31237888 * scale, 8192 * scale + delta, block_size);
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
    partition(&log_partition, 4, &userdata_guid, 31237888 * scale, 8192 * scale, block_size);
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
    test_bounds();
    test_errors();
    puts("PASS: dedicated and legacy boot logs, identity, bounds, aligned 4K/512 reads and failures");
    return 0;
}
