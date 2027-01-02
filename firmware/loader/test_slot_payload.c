// SPDX-License-Identifier: MIT
/* Host-only EFI fixture. Define QCOM_MACOS_TEST_NVME_HASH to link nvme_hash.cpp
 * and optionally pass a production SLOT0.BIN for a complete handoff test. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "slot_payload.h"
#include "boot_args.h"
#include "boot_log_reader.h"
#include "kernel_volume.h"

static const char release_args[] =
    "-v vc-text=0 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 -no_slto_panic "
    "use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 kernel_stack_pages=2 window-auto=0 "
    "native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 aks=1 aks-sls=3 offline-key-events=1 "
    "log=1 smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks-data-identity=2 data-persist=2 q8b-apfs=1 "
    "log-reserve=32 apfs-boot-shim=1 vm_compressor=2 vm_compression_limit=294912 vm_max_num_swap_files=1 "
    "kern.compressor_pool_multiplier=3 offline-mobile-graphics-load=1 offline-legacy-register=1 "
    "offline-legacy-phase=4 offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1 "
    "offline-legacy-validate=1 q8b-dpu=3 vmm-hide=WindowServer vsync=60 dpu-scanout=0 gop-hw-vblank=1 "
    "fb-gpu=0 fb-half=2 backlight-control=0 ethernet=1 log-display=1 gpu-addon=1 q8b-gpu=4 q8b-metal=2 "
    "log-gpu=1 ci-mps=0 q8b-hid=1 aks-keybag=1 data-fua=1 launchdsuffix=release q8b-usb=1 q8v=1 "
    "q8b-disk=auto\n";

static UINT8 *slot;
static struct qcom_macos_slot_header *header;
static struct qcom_macos_slot_binding binding = {
    .device = {1}, .disk = {2}, .installation = 3, .log_first_4k = 31237888
};
static struct qcom_macos_slot_choice choice;
static unsigned cases;

void nvme_digest(const void *data, UINTN bytes, UINT8 out[32]);
#ifndef QCOM_MACOS_TEST_NVME_HASH
/* Fast deterministic substitute for the standalone C fault matrix. */
void nvme_digest(const void *data, UINTN bytes, UINT8 out[32]) {
    const UINT8 *src = data;
    memset(out, 0, 32);
    memcpy(out, &bytes, sizeof bytes);
    while (bytes >= 32) {
        for (unsigned i = 0; i < 32; ++i) out[i] ^= src[i];
        src += 32;
        bytes -= 32;
    }
    for (unsigned i = 0; i < bytes; ++i) out[i] ^= src[i];
}
#endif

static void put32(UINT8 *data, UINT32 value) { memcpy(data, &value, sizeof value); }
static void put64(UINT8 *data, UINT64 value) { memcpy(data, &value, sizeof value); }

static UINT8 *property(UINT8 *p, const char *key, const char *name) {
    UINT32 length = name ? (UINT32)strlen(name) + 1 : 16;
    strcpy((char *)p, key);
    put32(p + 32, length);
    if (name) memcpy(p + 36, name, length);
    return p + 36 + ((length + 3) & ~3u);
}

static UINT8 *part(unsigned index) {
    return slot + header->entries[index].offset;
}

static void seal(unsigned index) {
    struct qcom_macos_slot_entry *entry = &header->entries[index];
    nvme_digest(part(index), entry->bytes, entry->sha256);
}

static void arguments(const char *text) {
    assert(strlen(text) < 4096);
    memset(part(QCOM_MACOS_SLOT_ARGS), 0, 4096);
    header->entries[QCOM_MACOS_SLOT_ARGS].bytes = strlen(text);
    memcpy(part(QCOM_MACOS_SLOT_ARGS), text, strlen(text));
    seal(QCOM_MACOS_SLOT_ARGS);
}

static void fixture(void) {
    *header = (struct qcom_macos_slot_header){
        .version = 1, .header_bytes = sizeof *header,
        .release = 7, .count = QCOM_MACOS_SLOT_COUNT
    };
    memcpy(header->magic, QCOM_MACOS_SLOT_MAGIC, sizeof header->magic);
    memcpy(header->build, qcom_macos_slot_build, 32);
    const unsigned lengths[] = {4101, 512, 96, 32, 64, sizeof release_args - 1, 512};
    UINTN offset = sizeof *header;
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_COUNT; ++i) {
        header->entries[i].offset = offset;
        header->entries[i].bytes = lengths[i];
        offset += (lengths[i] + 4095) & ~4095u;
    }
    UINT8 *kernel = part(QCOM_MACOS_SLOT_KERNEL);
    put32(kernel, 0xfeedfacf);
    put32(kernel + 4, 0x100000c);
    put32(kernel + 8, 2);
    put32(kernel + 12, 12);
    put32(kernel + 16, 1);
    put32(kernel + 20, 8);
    put32(kernel + 36, 8);
    UINT8 *tree = part(QCOM_MACOS_SLOT_ADT);
    put32(tree, 1);
    put32(tree + 4, 1);
    UINT8 *chosen = property(tree + 8, "name", "device-tree");
    put32(chosen, 1);
    put32(chosen + 4, 1);
    UINT8 *map = property(chosen + 8, "name", "chosen");
    put32(map, 4);
    UINT8 *p = property(map + 8, "name", "memory-map");
    p = property(p, "TrustCache", NULL);
    p = property(p, "RootPolicies", NULL);
    p = property(p, "GpuAddon", NULL);
    header->entries[QCOM_MACOS_SLOT_ADT].bytes = p - tree;
    UINT8 *root = part(QCOM_MACOS_SLOT_VROOT);
    memcpy(root, "VROOTB01", 8);
    put64(root + 8, 1);
    put64(root + 16, 1);
    put64(root + 24, lengths[QCOM_MACOS_SLOT_VROOT]);
    UINT8 *trust = part(QCOM_MACOS_SLOT_TRUST);
    put32(trust, 1);
    put32(trust + 4, 8);
    put32(trust + 8, 2);
    UINT8 *addon = part(QCOM_MACOS_SLOT_ADDON);
    memcpy(addon, "NGPUADD2", 8);
    put64(addon + 16, lengths[QCOM_MACOS_SLOT_ADDON]);
    arguments(release_args);
    UINT8 *driver = part(QCOM_MACOS_SLOT_DARWIN);
    memcpy(driver, "MZ", 2);
    put32(driver + 60, 64);
    put32(driver + 64, 0x4550);
    put32(driver + 68, 0x0001aa64);
    put32(driver + 84, 240);
    put32(driver + 88, 0x20b);
    put32(driver + 156, 11);
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_COUNT; ++i) seal(i);
}

static void refused(void) {
    struct qcom_macos_slot_payload out = {0};
    assert(EFI_ERROR(qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES, &out)) && !out.release);
    ++cases;
}

static void corrupt(UINTN offset) {
    slot[offset] ^= 1;
    refused();
    slot[offset] ^= 1;
}

static void inspect_faults(void) {
    struct qcom_macos_slot_payload out;
    assert(qcom_macos_slot_inspect(NULL, QCOM_MACOS_SLOT_BYTES, &out) == EFI_INVALID_PARAMETER);
    assert(qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES - 1, &out) == EFI_INVALID_PARAMETER);
    assert(qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES + 1, &out) == EFI_INVALID_PARAMETER);
    assert(qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES, NULL) == EFI_INVALID_PARAMETER);
    refused(); /* unprovisioned slot */
    fixture();
    const UINTN offsets[] = {0, 7, 8, 12, 24, 55, 56, 60, 400, 4095, QCOM_MACOS_SLOT_BYTES - 1};
    for (unsigned i = 0; i < sizeof offsets / sizeof offsets[0]; ++i) corrupt(offsets[i]);
    header->release = 0;
    refused();
    header->release = UINT64_MAX;
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_COUNT; ++i) {
        struct qcom_macos_slot_entry *e = &header->entries[i], good = *e;
        e->offset += 4096;
        refused();
        e->offset = UINT64_MAX;
        refused();
        e->offset = good.offset;
        e->bytes = UINT64_MAX;
        refused();
        e->bytes = 0;
        refused();
        *e = good;
        corrupt(e->offset + e->bytes);
        corrupt((UINT8 *)e->sha256 - slot + 31);
    }
    /* Re-seal malformed inputs so preflight must reject their contents. */
    const struct { unsigned index, byte; } broken[] = {
        {QCOM_MACOS_SLOT_KERNEL, 4}, {QCOM_MACOS_SLOT_VROOT, 24}, {QCOM_MACOS_SLOT_TRUST, 4},
        {QCOM_MACOS_SLOT_ADDON, 16}, {QCOM_MACOS_SLOT_DARWIN, 68}, {QCOM_MACOS_SLOT_DARWIN, 156}
    };
    for (unsigned i = 0; i < sizeof broken / sizeof broken[0]; ++i) {
        unsigned index = broken[i].index;
        UINT8 *byte = part(index) + broken[i].byte;
        *byte ^= 1;
        seal(index);
        refused();
        *byte ^= 1;
        seal(index);
    }
    UINT8 *tree = part(QCOM_MACOS_SLOT_ADT);
    UINT8 original[512];
    memcpy(original, tree, sizeof original);
    put32(tree + 4, UINT32_MAX);
    seal(QCOM_MACOS_SLOT_ADT);
    refused();
    memcpy(tree, original, sizeof original);
    put32(tree + 40, UINT32_MAX);
    seal(QCOM_MACOS_SLOT_ADT);
    refused();
    memcpy(tree, original, sizeof original);
    /* Preserve the original "chosen" name, inject a second property. */
    struct qcom_macos_slot_entry *adt = &header->entries[QCOM_MACOS_SLOT_ADT];
    UINTN insert = 8 + 36 + 12 + 8 + 36 + 8;
    memmove(tree + insert + 52, tree + insert, adt->bytes - insert);
    memset(tree + insert, 0, 52);
    property(tree + insert, QCOM_MACOS_SLOT_PROPERTY, NULL);
    put32(tree + 56, 2);
    adt->bytes += 52;
    seal(QCOM_MACOS_SLOT_ADT);
    refused();
    adt->bytes -= 52;
    memcpy(tree, original, sizeof original);
    seal(QCOM_MACOS_SLOT_ADT);
    const char *bad[] = {
        "bt-transport-override=1", "no-lc=1", "bt-transport-override=1 no-lc=1",
        "q8b-disk=auto", "q8b-nvme=0", "q8b-nsid=1", "q8b-boot=1", "q8b-rtc=1", "q8b-ram=0",
        "q8b-recovery=1", "log-sys=1", "q8b-commission=1", "data-reset=0", "data-init-empty=1",
        "armcpu-spi-ipi=1", "native-ufs-probe=1", "serial=3", "lab=1", "unknown", "\t", "\n"
    };
    char args[1024];
    const char *pm = strstr(release_args, "offline-legacy-pm=1");
    const char *sync = strstr(release_args, "vsync=60");
    assert(pm && sync);
    snprintf(args, sizeof args, "%.*sq8b-dpu=3 vmm-hide=WindowServer,bluetoothd "
             "bt-transport-override=1 no-lc=1 %s", (int)(pm - release_args), release_args, sync);
    arguments(args);
    assert(!qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES, &out));
    for (unsigned i = 0; i < sizeof bad / sizeof bad[0]; ++i) {
        snprintf(args, sizeof args, "%s %s", bad[i], release_args);
        arguments(args);
        refused();
    }
    const char *required[] = {
        "q8b-usb=1", "log-display=1", "q8b-apfs=1", "data-fua=1", "data-persist=2",
        "native-ufs-coherent=0", "native-source-storage=1", "q8b-disk=auto", "launchdsuffix=release"
    };
    for (unsigned i = 0; i < sizeof required / sizeof required[0]; ++i) {
        strcpy(args, release_args);
        char *token = strstr(args, required[i]);
        assert(token);
        memmove(token, token + strlen(required[i]) + 1, strlen(token + strlen(required[i]) + 1) + 1);
        arguments(args);
        refused();
    }
    arguments(release_args);
    header->entries[QCOM_MACOS_SLOT_ARGS].bytes = 991;
    refused();
    arguments(release_args);
    part(QCOM_MACOS_SLOT_ARGS)[2] = 0;
    seal(QCOM_MACOS_SLOT_ARGS);
    refused();
    snprintf(args, sizeof args, "native-ufs-probe=0 %s", release_args);
    arguments(args);
    refused(); /* NVMe suffix would overflow */
    strcpy(args, release_args);
    args[strlen(args) - 1] = 0;
    arguments(args);
    assert(!qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES, &out) && out.release == UINT64_MAX);
    arguments(release_args);
}

enum fault {
    NONE, OTHER_FS, WRONG_NSID, OPEN_VOLUME, OPEN_FILE, BAD_INFO, WRONG_NAME, WRONG_SIZE,
    WRONG_ALLOCATION, DIRECTORY, SEEK, SHORT_READ, READ_WARNING, READ_ERROR, BLANK, CHANGED,
    FILE_CLOSE, ROOT_CLOSE, NULL_POOL, LOAD, NULL_DRIVER, START, NO_PROTOCOL, BAD_REVISION,
    NO_BOOT, INSTALL, NO_HANDLE, BAD_RTC, BOOT_RETURN
};

static struct {
    enum fault fault;
    unsigned fail_allocation, allocations, pools, boots, rtc_reads;
    int root, file, loaded, started;
    UINTN position;
    UINT32 nsid;
    UINT64 attempt;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *ram;
} mock;
static EFI_FILE_PROTOCOL root, file;
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL esp;
static EFI_LOADED_IMAGE_PROTOCOL image = {.DeviceHandle = &esp};
static UNIXNU_LOADER_PROTOCOL loader;

static int equal16(const CHAR16 *a, const CHAR16 *b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **out) {
    assert(type == EfiLoaderData && size && size <= QCOM_MACOS_SLOT_BYTES);
    if (++mock.allocations == mock.fail_allocation) return EFI_OUT_OF_RESOURCES;
    if (mock.fault == NULL_POOL) {
        *out = NULL;
        return EFI_SUCCESS;
    }
    *out = calloc(1, size);
    assert(*out);
    ++mock.pools;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *data) {
    assert(data && mock.pools);
    free(data);
    --mock.pools;
    return EFI_SUCCESS;
}

static void copy(void *dst, const void *src, UINTN size) { memcpy(dst, src, size); }
static void fill(void *dst, UINTN size, UINT8 byte) { memset(dst, byte, size); }

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, EFI_FILE_PROTOCOL **out) {
    assert(fs == &esp && !mock.root && !mock.file && !mock.loaded);
    if (mock.fault == OPEN_VOLUME) return EFI_NOT_FOUND;
    *out = &root;
    mock.root = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out, CHAR16 *name,
                            UINT64 mode, UINT64 attributes) {
    assert(self == &root && mock.root && !mock.file && mode == EFI_FILE_MODE_READ && !attributes);
    assert(equal16(name, choice.slot ? QCOM_MACOS_SLOT1_PATH : QCOM_MACOS_SLOT0_PATH));
    if (mock.fault == OPEN_FILE) return EFI_NOT_FOUND;
    mock.file = 1;
    mock.position = UINT64_MAX;
    *out = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *self) {
    if (self == &root) {
        assert(mock.root && !mock.file);
        mock.root = 0;
        return mock.fault == ROOT_CLOSE ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    assert(self == &file && mock.file);
    mock.file = 0;
    return mock.fault == FILE_CLOSE ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(self == &file && mock.file && guid_eq(guid, &gEfiFileInfoGuid));
    UINTN required = offsetof(EFI_FILE_INFO, FileName) + sizeof(u"slot0.bin");
    assert(*size >= required);
    EFI_FILE_INFO *value = buffer;
    value->Size = required;
    value->FileSize = QCOM_MACOS_SLOT_BYTES - (mock.fault == WRONG_SIZE);
    value->PhysicalSize = QCOM_MACOS_SLOT_BYTES + (mock.fault == WRONG_ALLOCATION);
    value->Attribute = mock.fault == DIRECTORY ? EFI_FILE_DIRECTORY : 1;
    const CHAR16 *name = (choice.slot ^ (mock.fault == WRONG_NAME)) ? u"slot1.bin" : u"slot0.bin";
    memcpy((UINT8 *)buffer + offsetof(EFI_FILE_INFO, FileName), name, sizeof(u"slot0.bin"));
    *size = required - (mock.fault == BAD_INFO);
    return EFI_SUCCESS;
}

static EFI_STATUS seek(EFI_FILE_PROTOCOL *self, UINT64 position) {
    assert(self == &file && mock.file && !position);
    mock.position = position;
    return mock.fault == SEEK ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *self, UINTN *bytes, void *buffer) {
    assert(self == &file && mock.file && *bytes && mock.position <= QCOM_MACOS_SLOT_BYTES - *bytes);
    const struct qcom_macos_slot_entry *last = &header->entries[QCOM_MACOS_SLOT_DARWIN];
    /* Both the test disk and AllocatePool are zero-filled beyond the used data. */
    if (mock.position < last->offset + last->bytes && mock.fault != BLANK)
        memcpy(buffer, slot + mock.position, *bytes);
    if (mock.fault == CHANGED && !mock.position) ((UINT8 *)buffer)[16] ^= 1;
    mock.position += *bytes;
    if (mock.position == QCOM_MACOS_SLOT_BYTES) {
        if (mock.fault == READ_ERROR) return EFI_DEVICE_ERROR;
        if (mock.fault == READ_WARNING) return 1;
        if (mock.fault == SHORT_READ) --*bytes;
    }
    return EFI_SUCCESS;
}

static EFI_FILE_PROTOCOL root = {.Open = open_file, .Close = close_file};
static EFI_FILE_PROTOCOL file = {
    .Read = read_file, .SetPosition = seek, .GetInfo = info, .Close = close_file
};
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL esp = {.OpenVolume = open_volume};

static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    if (handle == &image) {
        assert(guid_eq(guid, &gEfiLoadedImageProtocolGuid));
        *out = &image;
    } else if (handle == &esp && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid)) {
        *out = mock.fault == OTHER_FS ? NULL : &esp;
    } else if (handle == &esp) {
        assert(guid_eq(guid, &gEfiDevicePathProtocolGuid));
        static UINT8 path[6 + 16 + sizeof(HARDDRIVE_DEVICE_PATH) + 4] = {1, 1, 6};
        UINT8 *p = path + 6;
        if (mock.nsid) {
            memcpy(p, (UINT8[]){3, 0x17, 16, 0}, 4);
            put32(p + 4, mock.nsid + (mock.fault == WRONG_NSID));
            p += 16;
        }
        HARDDRIVE_DEVICE_PATH hd = {
            .Header = {4, 1, {sizeof hd, 0}}, .PartitionNumber = 1,
            .PartitionStart = 256, .PartitionSize = 131072, .SignatureType = 2, .MBRType = 2
        };
        memcpy(hd.Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, 16);
        memcpy(p, &hd, sizeof hd);
        memcpy(p + sizeof hd, (UINT8[]){0x7f, 0xff, 4, 0}, 4);
        *out = path;
    } else {
        assert(handle == &loader && mock.started && guid_eq(guid, &gUniXNULoaderProtocolGuid));
        if (mock.fault == NO_PROTOCOL) return EFI_NOT_FOUND;
        *out = &loader;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS load(BOOLEAN policy, EFI_HANDLE parent, void *path, void *data,
                       UINTN bytes, EFI_HANDLE *handle) {
    assert(!policy && parent == &image && !path && !mock.root && !mock.file && !mock.loaded);
    assert(bytes == header->entries[QCOM_MACOS_SLOT_DARWIN].bytes && !memcmp(data, part(QCOM_MACOS_SLOT_DARWIN), bytes));
    if (mock.fault == LOAD) return EFI_DEVICE_ERROR;
    if (mock.fault == NULL_DRIVER) return EFI_SUCCESS;
    *handle = &loader;
    mock.loaded = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS start(EFI_HANDLE handle, UINTN *size, CHAR16 **exit_data) {
    assert(handle == &loader && mock.loaded && !mock.started && !mock.file && !mock.root);
    *size = 4;
    void *data = NULL;
    assert(!allocate(EfiLoaderData, *size, &data));
    *exit_data = data;
    mock.started = 1;
    return mock.fault == START ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS unload(EFI_HANDLE handle) {
    assert(mock.loaded && handle == &loader && !mock.ram);
    mock.loaded = mock.started = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS install(EFI_HANDLE *handle, EFI_GUID *guid, UINT32 type, void *fs) {
    assert(mock.started && !type && fs && !mock.ram && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
    if (mock.fault == INSTALL) return EFI_DEVICE_ERROR;
    if (mock.fault == NO_HANDLE) return EFI_SUCCESS;
    *handle = mock.ram = fs;
    return EFI_SUCCESS;
}

static EFI_STATUS uninstall(EFI_HANDLE handle, EFI_GUID *guid, void *fs) {
    assert(handle == mock.ram && fs == mock.ram && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
    mock.ram = NULL;
    return EFI_SUCCESS;
}

static EFI_STATUS get_time(EFI_TIME *time, EFI_TIME_CAPABILITIES *capabilities) {
    assert(!capabilities);
    ++mock.rtc_reads;
    *time = (EFI_TIME){
        .Year = 2028, .Month = 2, .Day = mock.fault == BAD_RTC ? 30 : 29,
        .Hour = 12, .Minute = 34, .Second = 56, .TimeZone = EFI_UNSPECIFIED_TIMEZONE
    };
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES bs = {
    .AllocatePool = allocate, .FreePool = release, .CopyMem = copy, .SetMem = fill,
    .HandleProtocol = protocol, .LoadImage = load, .StartImage = start, .UnloadImage = unload,
    .InstallProtocolInterface = install, .UninstallProtocolInterface = uninstall
};
static EFI_RUNTIME_SERVICES rt = {.GetTime = get_time};
static EFI_SYSTEM_TABLE system_table = {.BootServices = &bs, .RuntimeServices = &rt};

static void check_tree(const UINT8 *data, UINTN length) {
    const UINT8 *original = part(QCOM_MACOS_SLOT_ADT);
    const UINTN bytes = header->entries[QCOM_MACOS_SLOT_ADT].bytes;
    const UINTN extra = 36 + sizeof(struct qcom_macos_slot_handoff);
    assert(length == bytes + extra);
    UINTN node = 0, insert = 0;
    while (node < bytes && data[node] == original[node]) ++node;
    assert(node + 8 < bytes && !(node & 3));
    UINT32 before, after;
    memcpy(&before, original + node, 4);
    memcpy(&after, data + node, 4);
    assert(after == before + 1);
    insert = node + 8;
    int chosen = 0;
    for (UINT32 i = 0; i < before; ++i) {
        assert(insert + 36 <= bytes);
        UINT32 size;
        memcpy(&size, data + insert + 32, 4);
        assert(size <= bytes - insert - 36);
        if (!strcmp((const char *)data + insert, "name") && size == 7 &&
            !memcmp(data + insert + 36, "chosen", 7)) chosen = 1;
        insert += 36 + ((size + 3) & ~3u);
    }
    assert(chosen && insert <= bytes);
    assert(!memcmp(data + node + 4, original + node + 4, insert - node - 4));
    assert(!memcmp(data + insert + extra, original + insert, bytes - insert));
    assert(!strcmp((const char *)data + insert, QCOM_MACOS_SLOT_PROPERTY));
    UINT32 size;
    memcpy(&size, data + insert + 32, 4);
    assert(size == 200);
    assert(!memcmp(data + insert + 36, &binding, sizeof binding));
    assert(!memcmp(data + insert + 36 + sizeof binding, &choice, sizeof choice));
}

static void check_args(const CHAR16 *args) {
    assert(mock.rtc_reads == 1);
    char expected[BOOT_ARGS_CAP];
    UINTN n = header->entries[QCOM_MACOS_SLOT_ARGS].bytes;
    memcpy(expected, part(QCOM_MACOS_SLOT_ARGS), n);
    if (expected[n - 1] == '\n') --n;
    expected[n] = 0;
    char *at = strstr(expected, "q8b-disk=auto");
    assert(at);
    char *tail = at + strlen("q8b-disk=auto");
    if (mock.nsid) {
        memcpy(at, "q8b-nvme=1", 10);
        at += 10;
    } else if (at == expected) {
        ++tail;
    } else {
        --at;
    }
    memmove(at, tail, strlen(tail) + 1);
    char rtc[32] = {0}, nsid[24] = {0};
#ifdef QCOM_MACOS_SLOT_TEST_SECONDS
    if (mock.fault != BAD_RTC && (UINT64)QCOM_MACOS_SLOT_TEST_SECONDS <= UINT32_MAX)
        snprintf(rtc, sizeof rtc, " q8b-rtc=0x6d669970%08x", (unsigned)QCOM_MACOS_SLOT_TEST_SECONDS);
#endif
    if (mock.nsid) snprintf(nsid, sizeof nsid, " q8b-nsid=0x%08x", mock.nsid);
    n = strlen(expected);
    int suffix = snprintf(expected + n, sizeof expected - n, "%s%s q8b-boot=0x%016llx",
                          rtc, nsid, (unsigned long long)mock.attempt);
    assert(suffix > 0 && n + suffix < sizeof expected);
    for (UINTN i = 0; i <= n + suffix; ++i) assert(args[i] == (UINT8)expected[i]);
}

static EFI_STATUS boot(UNIXNU_LOADER_PROTOCOL *self, const UNIXNU_LOADER_BOOT_REQUEST *request) {
    assert(self == &loader && request->Volume == mock.ram && mock.ram && !mock.file && !mock.root);
    assert(equal16(request->KernelPath, QCOM_MACOS_KERNEL_PATH) && !request->DeviceTree && !request->DeviceTreeSize);
    assert(!request->Ramdisk && !request->RamdiskSize && !request->Kexts && !request->KextCount);
    check_args(request->BootArgs);
    ++mock.boots;
    EFI_FILE_PROTOCOL *dir = NULL, *input = NULL;
    assert(!mock.ram->OpenVolume(mock.ram, &dir));
    assert(dir->Open(dir, &input, u"\\EFI\\Q8B\\BOOT_ARGS.TXT", 1, 0) == EFI_NOT_FOUND);
    static const CHAR16 *const paths[] = {
        QCOM_MACOS_KERNEL_PATH, QCOM_MACOS_KERNEL_PATH u".adt", QCOM_MACOS_KERNEL_PATH u".vroot",
        QCOM_MACOS_KERNEL_PATH u".trustcache", QCOM_MACOS_KERNEL_PATH u".gpuaddon"
    };
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_ARGS; ++i) {
        assert(!dir->Open(dir, &input, (CHAR16 *)paths[i], EFI_FILE_MODE_READ, 0));
        UINTN size = 0;
        EFI_GUID guid = gEfiFileInfoGuid;
        assert(input->GetInfo(input, &guid, &size, NULL) == EFI_BUFFER_TOO_SMALL);
        EFI_FILE_INFO *details = malloc(size);
        assert(details && !input->GetInfo(input, &guid, &size, details));
        UINTN bytes = details->FileSize;
        UINT8 *data = malloc(bytes);
        assert(data && !input->Read(input, &bytes, data) && bytes == details->FileSize);
        if (i == QCOM_MACOS_SLOT_ADT) check_tree(data, bytes);
        else assert(bytes == header->entries[i].bytes && !memcmp(data, part(i), bytes));
        free(data);
        free(details);
        assert(!input->Close(input));
        if (mock.fault == BOOT_RETURN) return EFI_NOT_READY;
    }
    assert(!dir->Close(dir));
    return EFI_SUCCESS;
}

static void closed(void) {
    assert(!mock.root && !mock.file && !mock.loaded && !mock.started && !mock.ram && !mock.pools);
    ++cases;
}

static void dispatch(enum fault fault, unsigned fail_allocation, UINT32 nsid) {
    memset(&mock, 0, sizeof mock);
    mock.fault = fault;
    mock.fail_allocation = fail_allocation;
    mock.nsid = nsid;
    mock.attempt = choice.attempt ? choice.attempt : 0x100000005ULL;
    loader.Revision = fault == BAD_REVISION ? 1 : 0x20000;
    loader.Boot = fault == NO_BOOT ? NULL : boot;
    EFI_STATUS status = qcom_macos_slot_boot(&system_table, &image, &esp, &binding, &choice, nsid, mock.attempt);
    assert(EFI_ERROR(status));
    if (fail_allocation || fault == NULL_POOL) assert(status == EFI_OUT_OF_RESOURCES);
    if (fault == BOOT_RETURN) assert(status == EFI_NOT_READY);
    int reached = !fail_allocation && (fault == NONE || fault == BAD_RTC || fault == BOOT_RETURN);
    assert(mock.boots == (unsigned)reached);
    if (reached && fault != BOOT_RETURN) assert(status == EFI_DEVICE_ERROR);
    closed();
}

static void validate(void) {
    assert(!qcom_macos_slot_inspect(slot, QCOM_MACOS_SLOT_BYTES, &choice.payload));
    assert(choice.payload.release == header->release && !memcmp(choice.payload.build, qcom_macos_slot_build, 32));
    UINT8 digest[32];
    nvme_digest(slot, QCOM_MACOS_SLOT_BYTES, digest);
    assert(!memcmp(choice.payload.sha256, digest, 32));
    ++cases;
}

static void efi_faults(void) {
    choice.slot = QCOM_MACOS_SLOT_B;
    choice.attempt = 0x123456789abcdef0ULL;
    validate();
    EFI_BOOT_SERVICES read_only = {.AllocatePool = allocate, .FreePool = release};
    struct qcom_macos_slot_payload payload;
    assert(!qcom_macos_slot_read(&read_only, &esp, QCOM_MACOS_SLOT_B, &payload));
    assert(!memcmp(&payload, &choice.payload, sizeof payload));
    assert(!qcom_macos_slot_verify(&read_only, &esp, QCOM_MACOS_SLOT_B, &payload));
    payload.sha256[31] ^= 1;
    assert(EFI_ERROR(qcom_macos_slot_verify(&read_only, &esp, QCOM_MACOS_SLOT_B, &payload)));
    assert(EFI_ERROR(qcom_macos_slot_read(&read_only, &esp, QCOM_MACOS_SLOT_NONE, &payload)));
    assert(EFI_ERROR(qcom_macos_slot_boot(&system_table, &image, &esp, &binding, &choice, 7, 0)));
    assert(EFI_ERROR(qcom_macos_slot_boot(&system_table, &image, &esp, &binding, &choice, 7, 1)));
    assert(EFI_ERROR(qcom_macos_slot_boot(&system_table, &image, &esp, &binding, &choice, UINT32_MAX, choice.attempt)));
    binding.build[0] ^= 1;
    assert(EFI_ERROR(qcom_macos_slot_boot(&system_table, &image, &esp, &binding, &choice, 7, choice.attempt)));
    binding.build[0] ^= 1;
    closed();
    for (enum fault fault = NONE; fault <= BOOT_RETURN; ++fault) dispatch(fault, 0, 7);
    dispatch(NONE, 0, 0);
    dispatch(BAD_RTC, 0, 0);
    for (unsigned i = 1; i <= 7; ++i) dispatch(NONE, i, 7);
    choice.slot = QCOM_MACOS_SLOT_A;
    choice.attempt = 0;
    dispatch(NONE, 0, 0);
    dispatch(NONE, 0, 0xfffffffeu);
    /* The selector can precede the other tokens. Exercise a shorter DPU 2
     * release without Iris, and a UFS boot with no leading separator. */
    char args[BOOT_ARGS_CAP];
    int prefix = (int)(strstr(release_args, " q8v=1") - release_args);
    snprintf(args, sizeof args, "q8b-disk=auto %.*s", prefix, release_args);
    strstr(args, "q8b-dpu=3")[8] = '2';
    strstr(args, "gop-hw-vblank=1")[14] = '0';
    arguments(args);
    validate();
    dispatch(NONE, 0, 0);
    dispatch(NONE, 0, 7);
}

int main(int argc, char **argv) {
    slot = calloc(1, QCOM_MACOS_SLOT_BYTES);
    assert(slot);
    header = (struct qcom_macos_slot_header *)slot;
    memcpy(binding.build, qcom_macos_slot_build, 32);
    if (argc == 1) {
        inspect_faults();
        efi_faults();
    } else {
#ifdef QCOM_MACOS_TEST_NVME_HASH
        assert(argc == 2);
        FILE *source = fopen(argv[1], "rb");
        assert(source && fread(slot, 1, QCOM_MACOS_SLOT_BYTES, source) == QCOM_MACOS_SLOT_BYTES);
        assert(fgetc(source) == EOF && !ferror(source) && !fclose(source));
        validate();
        printf("Q8BSLOT1 SHA-256 ");
        for (unsigned i = 0; i < 32; ++i) printf("%02x", choice.payload.sha256[i]);
        puts("");
        dispatch(NONE, 0, 7);
        choice.attempt = 9;
        dispatch(NONE, 0, 0);
#else
        (void)argv;
        assert(!"Use QCOM_MACOS_TEST_NVME_HASH with a real slot");
#endif
    }
    free(slot);
    printf("slot payload PASS (%u cases)\n", cases);
    return 0;
}
