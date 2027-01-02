#include "ufs_probe.h"

#if !__STDC_HOSTED__
/* build_efi uses -ffreestanding. The hosted build below uses synthetic media. */
EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    (void)image;
    return radxa_q8b_ufs_probe_console(system);
}
#else

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "ufs_target.h"
#include "layout.h"

/* Synthetic node encodings only. These fixtures make no board-path claim. */
#define END_NODE 0x7f, 0xff, 4, 0
#define LU0_BYTES 0xc1, 0x45, 0x08, 0x86, 0x09, 0xbe, 0x55, 0x43, \
                  0x8b, 0xc1, 0x30, 0xd6, 0x4f, 0xf8, 0xe6, 0x3a
static const UINT8 vendor0[] = {1, 4, 20, 0, LU0_BYTES, END_NODE};
static const UINT8 vendor1[] = {
    1, 4, 20, 0, 0x77, 0xd4, 0x90, 0x8d, 0xa3, 0x39, 0x38, 0x4a,
    0xab, 0x9e, 0x58, 0x6f, 0xf6, 0x9e, 0xd0, 0x51, END_NODE
};
static const UINT8 standard0[] = {3, 25, 6, 0, 0, 0, END_NODE};
static const UINT8 standard7[] = {3, 25, 6, 0, 0, 7, END_NODE};
static const UINT8 rpmb[] = {3, 25, 6, 0, 0, 0xc4, END_NODE};

struct device {
    EFI_BLOCK_IO_MEDIA media;
    EFI_BLOCK_IO_PROTOCOL io;
    const UINT8 *path;
};

static struct {
    struct device devices[6];
    EFI_HANDLE handles[6];
    UINTN count, length, releases, paths;
    EFI_STATUS locate_status, output_status;
    char output[2048];
} fixture;

static struct device *add_disk(const UINT8 *path) {
    assert(fixture.count < 6);
    struct device *disk = &fixture.devices[fixture.count];
    fixture.handles[fixture.count++] = disk;
    disk->media = (EFI_BLOCK_IO_MEDIA){
        .MediaId = 987654321, .MediaPresent = TRUE, .BlockSize = 4096, .LastBlock = 31246335
    };
    /* The mock provides metadata only. Every transfer method is NULL. */
    disk->io.Media = &disk->media;
    disk->path = path;
    return disk;
}

static EFI_STATUS locate(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                         UINTN *count, EFI_HANDLE **handles) {
    assert(type == ByProtocol && guid_eq(guid, &gEfiBlockIoProtocolGuid) && !key);
    *count = fixture.count;
    *handles = fixture.handles;
    return fixture.locate_status;
}

static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    struct device *disk = handle;
    if (guid_eq(guid, &gEfiBlockIoProtocolGuid)) {
        *out = &disk->io;
        return EFI_SUCCESS;
    }
    assert(guid_eq(guid, &gEfiDevicePathProtocolGuid));
    ++fixture.paths;
    *out = (void *)disk->path;
    return disk->path ? EFI_SUCCESS : EFI_NOT_FOUND;
}

static EFI_STATUS release(void *buffer) {
    assert(buffer == fixture.handles && fixture.releases == 0);
    ++fixture.releases;
    return EFI_SUCCESS;
}

static EFI_STATUS output(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out, CHAR16 *text) {
    (void)out;
    if (fixture.output_status) return fixture.output_status;
    while (*text) {
        assert(*text < 128 && fixture.length + 1 < sizeof(fixture.output));
        fixture.output[fixture.length++] = (char)*text++;
    }
    fixture.output[fixture.length] = 0;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL console = {.OutputString = output};
static EFI_BOOT_SERVICES services = {
    .LocateHandleBuffer = locate, .HandleProtocol = protocol, .FreePool = release
};
static EFI_SYSTEM_TABLE system_table = {.ConOut = &console, .BootServices = &services};

static void check(EFI_STATUS expected, const char *summary) {
    fixture.length = fixture.releases = fixture.paths = 0;
    fixture.output[0] = 0;
    assert(radxa_q8b_ufs_probe_console(&system_table) == expected);
    assert(fixture.releases == 1);
    assert(strstr(fixture.output, summary));
    assert(!strstr(fixture.output, "987654321"));
}

static void inventory(void) {
    memset(&fixture, 0, sizeof(fixture));
    add_disk(vendor1);
    add_disk(standard7);
    add_disk(rpmb);
    add_disk(vendor0)->media.LogicalPartition = TRUE;
    add_disk(standard0)->media.MediaPresent = FALSE;
    check(EFI_SUCCESS, "LUN0-hints=0 unique-hint=no\r\n");
    assert(fixture.paths == 3);
    assert(strstr(fixture.output, "8d90d477-39a3-4a38-ab9e-586ff69ed051 LUN=1"));
    assert(strstr(fixture.output, "3.25 LUN=7"));
    assert(strstr(fixture.output, "3.25 LUN=196"));
    add_disk(standard0)->media.LastBlock = 31246336;
    check(EFI_SUCCESS, "LUN0-hints=1 unique-hint=yes\r\n");
    assert(strstr(fixture.output, "blocks=31246337 block_size=4096 nodes=3.25 LUN=0"));

    memset(&fixture, 0, sizeof(fixture));
    add_disk(vendor0);
    check(EFI_SUCCESS, "LUN0-hints=1 unique-hint=yes\r\n");
    assert(strstr(fixture.output, "1.4 guid=860845c1-be09-4355-8bc1-30d64ff8e63a LUN=0"));
    struct device *second = add_disk(standard0);
    second->media.ReadOnly = TRUE;
    second->media.BlockSize = 512;
    check(EFI_SUCCESS, "LUN0-hints=2 unique-hint=no\r\n");
    fixture.handles[0] = second;
    fixture.handles[1] = &fixture.devices[0];
    check(EFI_SUCCESS, "LUN0-hints=2 unique-hint=no\r\n");
}

static void redaction(void) {
    /* A one-byte difference from a public GUID must suppress all 16 bytes.
     * The second node has opaque namespace and EUI fields. */
    UINT8 private_path[] = {1, 4, 20, 0, LU0_BYTES, 3, 23, 16, 0,
                            'S', 'Y', 'N', 'T', 'H', 'E', 'T', 'I', 'C', '1', '2', '3', END_NODE};
    private_path[19] ^= 1;
    memset(&fixture, 0, sizeof(fixture));
    add_disk(private_path);
    check(EFI_SUCCESS, "LUN0-hints=0 unique-hint=no\r\n");
    assert(!strcmp(fixture.output, "blocks=31246336 block_size=4096 nodes=1.4/3.23 LUN=?\r\n"
                                   "LUN0-hints=0 unique-hint=no\r\n"));

    UINT8 extra[] = {1, 4, 24, 0, LU0_BYTES, 'D', 'A', 'T', 'A', END_NODE};
    fixture.devices[0].path = extra;
    check(EFI_DEVICE_ERROR, "unique-hint=?");
    assert(!strstr(fixture.output, "DATA"));
}

static void malformed_paths(void) {
    static const UINT8 bad[][32] = {
        {END_NODE}, {1, 4, 0, 0}, {1, 4, 19, 0}, {1, 4, 0xff, 0xff},
        {3, 25, 5, 0, 0, END_NODE}, {3, 25, 6, 0, 1, 0, END_NODE},
        {3, 25, 6, 0, 0, 0, 0x7f, 1, 4, 0},
        {3, 25, 6, 0, 0, 0, 0x7f, 0xff, 5, 0},
        {3, 25, 6, 0, 0, 0, 4, 1, 4, 0, END_NODE},
        {1, 4, 20, 0, LU0_BYTES, 3, 25, 6, 0, 0, 1, END_NODE},
        {3, 5, 6, 0, 0, 0, 3, 25, 6, 0, 0, 0, END_NODE}
    };
    memset(&fixture, 0, sizeof(fixture));
    add_disk(standard0);
    struct device *peer = add_disk(NULL);
    check(EFI_DEVICE_ERROR, "LUN0-hints=1 unique-hint=?");
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        peer->path = bad[i];
        check(EFI_DEVICE_ERROR, "LUN0-hints=1 unique-hint=?");
    }
    struct ufs_probe_console sink = {&console, 0};
    for (UINTN n = 0; n < sizeof(vendor0); ++n)
        assert(ufs_probe_path(&sink, (const void *)vendor0, n) == UFS_PROBE_INCOMPLETE);
}

static void limits_and_errors(void) {
    memset(&fixture, 0, sizeof(fixture));
    struct device *disk = add_disk(standard0);
    disk->media.LastBlock = UINT32_MAX;
    check(EFI_SUCCESS, "blocks=4294967296 block_size=4096");
    disk->media.LastBlock = UINT64_MAX / 4096;
    check(EFI_DEVICE_ERROR, "blocks=?");
    disk->media.LastBlock = UINT64_MAX;
    check(EFI_DEVICE_ERROR, "blocks=?");
    disk->media.LastBlock = 31246335;
    disk->media.BlockSize = 0;
    check(EFI_DEVICE_ERROR, "blocks=?");
    disk->io.Media = NULL;
    check(EFI_DEVICE_ERROR, "unique-hint=?");
    disk->io.Media = &disk->media;
    disk->media.BlockSize = 4096;
    fixture.locate_status = EFI_NOT_FOUND;
    check(EFI_NOT_FOUND, "unique-hint=?");
    fixture.locate_status = 1;
    check(EFI_DEVICE_ERROR, "unique-hint=?");
    fixture.locate_status = EFI_SUCCESS;
    fixture.output_status = EFI_DEVICE_ERROR;
    check(EFI_DEVICE_ERROR, "");
    assert(!fixture.length);
    assert(radxa_q8b_ufs_probe_console(NULL) == EFI_INVALID_PARAMETER);
}

/* Synthetic controller data. Check the bytes passed to the digest, not
 * the hash implementation shared by the other firmware applications. */
void nvme_digest(const void *data, UINTN size, UINT8 out[32]) {
    assert(size == 4 && !memcmp(data, "\0A\0B", 4));
    memset(out, 0x5a, 32);
}

static EFI_STATUS get_descriptor(struct qcom_macos_ufs_config *config, BOOLEAN read, UINT8 id,
                                 UINT8 index, UINT8 selector, UINT8 *data, UINT32 *size) {
    assert(config && read && !selector && *size >= 32);
    if (!id) {
        assert(!index);
        data[0] = 32;
        data[0x16] = 3;
        *size = 32;
    } else {
        assert(id == 5 && index == 3);
        memcpy(data, "\x06\x05\0A\0B", 6);
        *size = 6;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS card_info(struct radxa_q8b_card_protocol *card, struct radxa_q8b_card_info *info) {
    assert(card);
    memcpy(info->type, "UFS", 4);
    memcpy(info->serial, "\0A\0B", 4);
    info->serial_bytes = 4;
    return EFI_SUCCESS;
}

static EFI_STATUS controller(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    static struct qcom_macos_ufs_config config = {get_descriptor};
    static struct radxa_q8b_card_protocol card = {0x10003, card_info};
    if (handle == &fixture.devices[0] && guid->Data1 == 0xb81bfab0) *out = &config;
    else if (handle == &fixture.devices[1] && guid->Data1 == 0x85c1f7d2) *out = &card;
    else return EFI_UNSUPPORTED;
    return EFI_SUCCESS;
}

static EFI_STATUS crc(const void *data, UINTN size, UINT32 *out) {
    assert(data && (size == BOOT_GPT_BYTES || size == sizeof(struct boot_gpt_header)));
    *out = 0;
    return EFI_SUCCESS;
}

static void recovery_targets(void) {
    const UINT8 terminal[] = {1, 4, 20, 0, LU0_BYTES, 3, 25, 6, 0, 0, 0, END_NODE};
    const UINT8 usb[] = {1, 4, 20, 0, LU0_BYTES, 3, 5, 6, 0, 0, 0, END_NODE};
    const UINT8 *paths[] = {vendor0, terminal, vendor1, rpmb, standard7, usb};
    struct boot_log_partition target;
    for (unsigned i = 0; i < sizeof(paths) / sizeof(*paths); ++i) {
        assert(boot_log_parse_device(NULL, (const void *)paths[i], &target));
        assert(recovery_ufs_lun0(&target) == (i < 2));
    }
    EFI_BOOT_SERVICES bs = {.HandleProtocol = controller, .CalculateCrc32 = crc};
    for (unsigned i = 0; i < 3; ++i) {
        UINT8 digest[32] = {0};
        CHAR16 model[41];
        assert(boot_log_parse_device(&fixture.devices[i], (const void *)vendor0, &target));
        EFI_STATUS status = recovery_ufs_identify(&bs, &target, digest, model);
        assert(i == 2 ? status == EFI_UNSUPPORTED : !status && digest[0] == 0x5a);
    }
    struct qcom_macos_recovery_disk selected = {.sector = 4096, .sectors = 31246336 + 269,
                                         .data_blocks = 26807808 + 256, .ufs = 1};
    struct recovery_gpt table;
    assert(!recovery_gpt_build(&bs, &selected, &table));
    assert(table.backup_lba + 5 == selected.sectors && table.edges[QCOM_MACOS_LOG] == 31237888 + 256);
    assert(table.primary[450] == 0xee && !table.primary[448] && !table.primary[451]);
    selected.nsid = 1;
    assert(recovery_gpt_build(&bs, &selected, &table) == EFI_UNSUPPORTED);
}

int main(void) {
    inventory();
    redaction();
    malformed_paths();
    limits_and_errors();
    recovery_targets();
    puts("UFS read-only inventory tests passed");
    return 0;
}
#endif
