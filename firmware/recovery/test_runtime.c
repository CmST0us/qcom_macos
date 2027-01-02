/* Host-only EFI fixture. The source disappears before DarwinBoot starts.
 * No disk, global loader lookup or write services are supplied. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "runtime.h"
#include "storage.h"
#include "../fastboot/fb_uefi_ext.h"
#include "../loader/kernel_volume.h"

enum { INDEX, DARWIN, KERNEL, TREE, ROOT, TRUST, ADDON, SEED, COUNT };
static struct {
    const CHAR16 *path;
    UINTN length;
    UINT8 data[280];
} source[COUNT] = {
    {u"\\RUNTIME\\FILES.IDX", 280, {0}},
    {u"\\RUNTIME\\DARWIN.EFI", 64, "MZ"},
    {u"\\RUNTIME\\KERNEL.BIN", 65, "kernel"},
    {u"\\RUNTIME\\TREE.ADT",   66, "tree"},
    {u"\\RUNTIME\\ROOT.BIN",   67, "VROOTB01"},
    {u"\\RUNTIME\\TRUST.BIN",  68, "trust"},
    {u"\\RUNTIME\\ADDON.BIN",  69, "NGPUADD2"},
    {u"\\RUNTIME\\SEED.DBR",   32, "DBRDISK1\x01\0\0\0\x00\x10\0\0\x00\x10"}
};

enum fault {
    NONE, IMAGE_PROTOCOL, FAT_PROTOCOL, OPEN_VOLUME, CLOSE_VOLUME,
    OPEN_FILE, GET_INFO, SHORT_INFO, LONG_INFO, BAD_SIZE, DIRECTORY, WRONG_LENGTH, READ_ERROR,
    SHORT_READ, CORRUPT, CLOSE_FILE, NO_MEMORY, NULL_POOL,
    LOAD_IMAGE, START_IMAGE, NO_PROTOCOL, BAD_REVISION, NO_BOOT, INSTALL, NULL_VOLUME,
    EARLY_RETURN, SUCCESS_RETURN
};
static struct {
    enum fault fault;
    unsigned at, next, current, pools, boots;
    int root_open, file_open, driver_live, started;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *volume;
    UINT8 digest[32];
    UINT32 nsid;
    UINT64 attempt;
} test;
static unsigned cases;

#ifndef QCOM_MACOS_TEST_NVME_HASH
/* Standalone C test double. Define QCOM_MACOS_TEST_NVME_HASH to link nvme_hash.cpp. */
void nvme_digest(const void *src, UINTN bytes, UINT8 out[32]) {
    const UINT8 *data = src;
    memset(out, 0, 32);
    for (UINTN i = 0; i < bytes; ++i) out[i % 32] ^= data[i];
}
#endif

static void put_length(UINT8 *record, UINT64 length) {
    for (unsigned j = 0; j < 8; ++j) record[j] = (UINT8)(length >> (8 * j));
}

static void make_index(void) {
    for (unsigned i = DARWIN; i < COUNT; ++i) {
        UINT8 *record = source[INDEX].data + (i - 1) * 40;
        put_length(record, source[i].length);
        nvme_digest(source[i].data, source[i].length, record + 8);
    }
    nvme_digest(source[INDEX].data, source[INDEX].length, test.digest);
}

static int same(const CHAR16 *left, const CHAR16 *right) {
    while (*left && *left == *right) {
        ++left;
        ++right;
    }
    return *left == *right;
}

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN bytes, void **out) {
    assert(type == EfiLoaderData && bytes && bytes <= sizeof(source[0].data));
    if (test.next == test.at && test.fault == NO_MEMORY) return EFI_OUT_OF_RESOURCES;
    if (test.next == test.at && test.fault == NULL_POOL) {
        *out = NULL;
        return EFI_SUCCESS;
    }
    *out = malloc(bytes);
    assert(*out);
    ++test.pools;
    return EFI_SUCCESS;
}

static EFI_STATUS release(void *data) {
    assert(data && test.pools);
    --test.pools;
    free(data);
    return EFI_SUCCESS;
}

static void copy(void *dst, const void *src, UINTN bytes) { memcpy(dst, src, bytes); }
static void fill(void *dst, UINTN bytes, UINT8 value) { memset(dst, value, bytes); }

static int failing(enum fault fault) {
    return test.current == test.at && test.fault == fault;
}

static EFI_FILE_PROTOCOL file, root;

static EFI_STATUS get_info(EFI_FILE_PROTOCOL *self, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(self == &file && test.file_open && guid_eq(guid, &gEfiFileInfoGuid));
    assert(*size >= sizeof(EFI_FILE_INFO));
    if (failing(GET_INFO)) return EFI_DEVICE_ERROR;
    EFI_FILE_INFO *info = buffer;
    *info = (EFI_FILE_INFO) {
        .Size = sizeof(*info) + failing(BAD_SIZE),
        .FileSize = source[test.current].length + failing(WRONG_LENGTH),
        .Attribute = failing(DIRECTORY) ? EFI_FILE_DIRECTORY : 1
    };
    if (failing(LONG_INFO)) ++*size;
    else *size = failing(SHORT_INFO) ? offsetof(EFI_FILE_INFO, FileName) - 1 : sizeof(*info);
    return EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *self, UINTN *size, void *buffer) {
    assert(self == &file && test.file_open && *size == source[test.current].length);
    if (failing(READ_ERROR)) return EFI_DEVICE_ERROR;
    if (failing(SHORT_READ)) --*size;
    memcpy(buffer, source[test.current].data, *size);
    if (failing(CORRUPT)) ((UINT8 *)buffer)[*size - 1] ^= 1;
    return EFI_SUCCESS;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, UINT64 mode, UINT64 attributes) {
    assert(self == &root && test.root_open && !test.file_open && test.next < COUNT);
    assert(mode == EFI_FILE_MODE_READ && !attributes && same(path, source[test.next].path));
    test.current = test.next++;
    if (failing(OPEN_FILE)) return EFI_NOT_FOUND;
    test.file_open = 1;
    *out = &file;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *self) {
    if (self == &root) {
        assert(test.root_open && !test.file_open);
        test.root_open = 0;
        return test.fault == CLOSE_VOLUME ? EFI_DEVICE_ERROR : EFI_SUCCESS;
    }
    assert(self == &file && test.file_open);
    test.file_open = 0;
    return failing(CLOSE_FILE) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_FILE_PROTOCOL file = {.GetInfo = get_info, .Read = read_file, .Close = close_file};
static EFI_FILE_PROTOCOL root = {.Open = open_file, .Close = close_file};
static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fat;

static EFI_STATUS open_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *self, EFI_FILE_PROTOCOL **out) {
    assert(self == &fat && !test.root_open && !test.next && !test.driver_live);
    if (test.fault == OPEN_VOLUME) return EFI_DEVICE_ERROR;
    test.root_open = 1;
    *out = &root;
    return EFI_SUCCESS;
}

static EFI_SIMPLE_FILE_SYSTEM_PROTOCOL fat = {.OpenVolume = open_volume};
static EFI_LOADED_IMAGE_PROTOCOL image = {.DeviceHandle = &fat};
static UNIXNU_LOADER_PROTOCOL loader;

static EFI_STATUS protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    if (handle == &image) {
        assert(guid_eq(guid, &gEfiLoadedImageProtocolGuid));
        if (test.fault == IMAGE_PROTOCOL) return EFI_NOT_FOUND;
    } else if (handle == &fat) {
        assert(guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
        if (test.fault == FAT_PROTOCOL) return EFI_NOT_FOUND;
    } else {
        assert(handle == &loader && test.started && guid_eq(guid, &gUniXNULoaderProtocolGuid));
        if (test.fault == NO_PROTOCOL) return EFI_NOT_FOUND;
    }
    *out = handle;
    return EFI_SUCCESS;
}

static EFI_STATUS load_image(BOOLEAN policy, EFI_HANDLE parent, void *path, void *data,
                             UINTN bytes, EFI_HANDLE *handle) {
    assert(!policy && parent == &image && !path && !test.driver_live);
    assert(test.next == COUNT && !test.file_open && !test.root_open);
    assert(bytes == source[DARWIN].length && !memcmp(data, source[DARWIN].data, bytes));
    test.driver_live = 1;
    *handle = &loader;
    return test.fault == LOAD_IMAGE ? EFI_UNSUPPORTED : EFI_SUCCESS;
}

static EFI_STATUS start_image(EFI_HANDLE handle, UINTN *size, CHAR16 **message) {
    assert(handle == &loader && test.driver_live && !test.started);
    if (test.fault == START_IMAGE) {
        *size = 8;
        void *data = NULL;
        assert(allocate(EfiLoaderData, *size, &data) == EFI_SUCCESS);
        *message = data;
        return EFI_DEVICE_ERROR;
    }
    test.started = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS unload_image(EFI_HANDLE handle) {
    assert(handle == &loader && test.driver_live);
    test.driver_live = test.started = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS install(EFI_HANDLE *handle, EFI_GUID *guid, UINT32 type, void *fs) {
    assert(!*handle && !test.volume && !type && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
    if (test.fault == INSTALL) return EFI_OUT_OF_RESOURCES;
    if (test.fault == NULL_VOLUME) return EFI_SUCCESS;
    test.volume = fs;
    *handle = fs;
    return EFI_SUCCESS;
}

static EFI_STATUS uninstall(EFI_HANDLE handle, EFI_GUID *guid, void *fs) {
    assert(handle == fs && fs == test.volume && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
    test.volume = NULL;
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES services = {
    .AllocatePool = allocate, .FreePool = release, .SetMem = fill, .CopyMem = copy,
    .HandleProtocol = protocol, .LoadImage = load_image, .StartImage = start_image,
    .UnloadImage = unload_image, .InstallProtocolInterface = install, .UninstallProtocolInterface = uninstall
};
static EFI_SYSTEM_TABLE system_table = {.BootServices = &services};

static void check_file(EFI_FILE_PROTOCOL *directory, CHAR16 *path, unsigned which) {
    EFI_FILE_PROTOCOL *entry = NULL;
    assert(directory->Open(directory, &entry, path, EFI_FILE_MODE_WRITE, 0) == EFI_UNSUPPORTED);
    assert(!directory->Open(directory, &entry, path, EFI_FILE_MODE_READ, 0));
    assert(entry && !entry->Write && !entry->Delete);
    UINTN bytes = 0;
    EFI_GUID guid = gEfiFileInfoGuid;
    union { EFI_FILE_INFO info; UINT8 space[256]; } details;
    assert(entry->GetInfo(entry, &guid, &bytes, NULL) == EFI_BUFFER_TOO_SMALL);
    assert(bytes <= sizeof(details) && !entry->GetInfo(entry, &guid, &bytes, &details));
    assert(details.info.FileSize == source[which].length && details.info.Attribute == 1);
    UINT8 data[280];
    bytes = sizeof(data);
    assert(!entry->Read(entry, &bytes, data) && bytes == source[which].length);
    assert(!memcmp(data, source[which].data, bytes) && !entry->Close(entry));
    assert(directory->Open(directory, &entry, path, EFI_FILE_MODE_READ, 0) == EFI_NOT_READY);
}

static EFI_STATUS boot(UNIXNU_LOADER_PROTOCOL *self, const UNIXNU_LOADER_BOOT_REQUEST *request) {
    assert(self == &loader && test.started && test.volume && request->Volume == test.volume);
    assert(!test.root_open && !test.file_open && same(request->KernelPath, QCOM_MACOS_KERNEL_PATH));
    assert(!request->DeviceTree && !request->DeviceTreeSize && !request->Kexts && !request->KextCount);
    assert(request->RamdiskSize == source[SEED].length && request->Ramdisk != source[SEED].data);
    assert(!memcmp(request->Ramdisk, source[SEED].data, request->RamdiskSize));
    ++test.boots;
    char args[1024], expected[1024];
    unsigned n = 0;
    while (request->BootArgs[n]) {
        assert(n + 1 < sizeof(args) && request->BootArgs[n] < 128);
        args[n] = (char)request->BootArgs[n];
        ++n;
    }
    args[n] = 0;
    char job[32] = "", ns[32] = "";
    if (test.attempt)
        snprintf(job, sizeof(job), " q8b-job=0x%016llx", (unsigned long long)test.attempt);
    if (test.nsid)
        snprintf(ns, sizeof(ns), " q8b-nsid=0x%08x", test.nsid);
    snprintf(expected, sizeof(expected),
           "-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 -no_slto_panic "
           "use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 kernel_stack_pages=2 window-auto=0 "
           "native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 aks=1 aks-sls=3 offline-key-events=1 "
           "log=0 smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks-data-identity=2 data-persist=0 "
           "apfs-boot-shim=1 vm_compressor=2 vm_compression_limit=294912 vm_max_num_swap_files=1 "
           "kern.compressor_pool_multiplier=3 log-reserve=32 %s q8b-ram=1 q8b-recovery=%d%s%s",
           test.nsid ? "q8b-nvme=1" : "q8b-nvme=0 q8b-ufs-lun=0",
           test.attempt ? 1 : 2, job, ns);
    assert(!strcmp(args, expected));

    EFI_FILE_PROTOCOL *directory = NULL, *other = NULL;
    assert(!test.volume->OpenVolume(test.volume, &directory));
    assert(directory->Open(directory, &other, u"\\BOOT_ARGS.TXT", EFI_FILE_MODE_READ, 0) == EFI_NOT_FOUND);
    check_file(directory, QCOM_MACOS_KERNEL_PATH, KERNEL);
    if (test.fault == EARLY_RETURN) return EFI_TIMEOUT;
    check_file(directory, QCOM_MACOS_KERNEL_PATH u".adt", TREE);
    check_file(directory, QCOM_MACOS_KERNEL_PATH u".trustcache", TRUST);
    check_file(directory, QCOM_MACOS_KERNEL_PATH u".gpuaddon", ADDON);
    check_file(directory, QCOM_MACOS_KERNEL_PATH u".vroot", ROOT);
    assert(!directory->Close(directory));
    return test.fault == SUCCESS_RETURN ? EFI_SUCCESS : EFI_TIMEOUT;
}

static void setup(enum fault fault, unsigned at) {
    memset(&test, 0, sizeof(test));
    test.fault = fault;
    test.at = at;
    loader.Revision = fault == BAD_REVISION ? 0x10000 : 0x20000;
    loader.Boot = fault == NO_BOOT ? NULL : boot;
    make_index();
}

static void check_closed(void) {
    assert(!test.root_open && !test.file_open && !test.driver_live && !test.volume && !test.pools);
    assert(recovery_runtime_boot(1, 0) == EFI_NOT_READY);
    assert(recovery_runtime_boot_ufs(1) == EFI_NOT_READY);
    recovery_runtime_close();
    recovery_runtime_close();
    ++cases;
}

static EFI_STATUS esp_vroot(EFI_FILE_PROTOCOL *self, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, UINT64 mode, UINT64 attributes) {
    assert(self == &root && test.root_open && !test.file_open);
    assert(same(path, QCOM_MACOS_KERNEL_PATH u".vroot") && mode == EFI_FILE_MODE_READ && !attributes);
    test.file_open = 1;
    *out = &file;
    return EFI_SUCCESS;
}

/* An absent policy is a miss on a RAM-only volume. Existing Fastboot
 * callers explicitly attach their ESP and still get its policy file. */
static void check_vroot_sources(void) {
    setup(NONE, 0);
    struct kernel_volume volume = {.bs = &services};
    EFI_FILE_PROTOCOL *dir = NULL, *entry = NULL;
    CHAR16 *path = QCOM_MACOS_KERNEL_PATH u".vroot";
    assert(!kernel_volume_install(&volume));
    assert(!test.volume->OpenVolume(test.volume, &dir));
    assert(dir->Open(dir, &entry, path, EFI_FILE_MODE_READ, 0) == EFI_NOT_FOUND);
    assert(!dir->Close(dir));
    volume.esp = &fat;
    root.Open = esp_vroot;
    assert(!test.volume->OpenVolume(test.volume, &dir));
    assert(!dir->Open(dir, &entry, path, EFI_FILE_MODE_READ, 0) && entry == &file);
    assert(!entry->Close(entry) && !dir->Close(dir));
    root.Open = open_file;
    kernel_volume_close(&volume);
    check_closed();
}

static void reject(void) {
    assert(EFI_ERROR(recovery_runtime_load(&system_table, &image, test.digest)));
    assert(!test.boots);
    check_closed();
}

static void check_failures(void) {
    for (enum fault fault = IMAGE_PROTOCOL; fault <= CLOSE_VOLUME; ++fault) {
        setup(fault, 0);
        reject();
    }
    for (unsigned i = INDEX; i < COUNT; ++i) {
        for (enum fault fault = OPEN_FILE; fault <= CLOSE_FILE; ++fault) {
            setup(fault, i);
            reject();
            assert(test.next == i + 1);
        }
    }
    const UINTN limit_mib[COUNT] = {0, 16, 256, 16, 128, 16, 64, 256};
    for (unsigned i = DARWIN; i < COUNT; ++i) {
        setup(NO_MEMORY, i);
        reject();
        setup(NULL_POOL, i);
        reject();
        const UINT64 lengths[] = {0, (limit_mib[i] << 20) + 1, UINT64_MAX};
        for (unsigned j = 0; j < sizeof(lengths) / sizeof(lengths[0]); ++j) {
            setup(NONE, 0);
            put_length(source[INDEX].data + 40 * (i - 1), lengths[j]);
            nvme_digest(source[INDEX].data, source[INDEX].length, test.digest);
            reject();
            assert(test.next == 1);
        }
    }
    for (enum fault fault = LOAD_IMAGE; fault <= NULL_VOLUME; ++fault) {
        setup(fault, 0);
        reject();
    }
    source[SEED].data[0] ^= 1;
    setup(NONE, 0);
    reject();
    source[SEED].data[0] ^= 1;
}

static void handoff(UINT32 nsid, UINT64 attempt, enum fault fault) {
    setup(fault, 0);
    test.nsid = nsid;
    test.attempt = attempt;
    assert(!recovery_runtime_load(&system_table, &image, test.digest));
    assert(test.volume && test.started && !test.root_open && !test.file_open && !test.boots);
    EFI_STATUS status = nsid ? recovery_runtime_boot(nsid, attempt) : recovery_runtime_boot_ufs(attempt);
    assert(status == (fault == SUCCESS_RETURN ? EFI_DEVICE_ERROR : EFI_TIMEOUT));
    assert(test.boots == 1);
    check_closed();
}

int main(void) {
    check_closed();
    check_vroot_sources();
    check_failures();
    setup(NONE, 0);
    assert(!recovery_runtime_load(&system_table, &image, test.digest));
    recovery_runtime_close();
    check_closed();
    setup(NONE, 0);
    assert(!recovery_runtime_load(&system_table, &image, test.digest));
    assert(recovery_runtime_load(&system_table, &image, NULL) == EFI_INVALID_PARAMETER);
    check_closed();
    const UINT32 invalid[] = {0, UINT32_MAX};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        for (unsigned attempt = 0; attempt <= 1; ++attempt) {
            setup(NONE, 0);
            assert(!recovery_runtime_load(&system_table, &image, test.digest));
            assert(recovery_runtime_boot(invalid[i], attempt) == EFI_INVALID_PARAMETER && !test.boots);
            check_closed();
        }
    }
    setup(NONE, 0);
    assert(!recovery_runtime_load(&system_table, &image, test.digest));
    assert(recovery_runtime_boot_ufs(0) == EFI_INVALID_PARAMETER && !test.boots);
    check_closed();
    handoff(0, 1, NONE);
    handoff(0, 0xfedcba9876543210ULL, NONE);
    const UINT32 valid[] = {1, 7, 0x80000000, UINT32_MAX - 1};
    for (unsigned i = 0; i < sizeof(valid) / sizeof(valid[0]); ++i) {
        handoff(valid[i], 0, NONE);
        handoff(valid[i], 0xfedcba9876543210ULL, NONE);
    }
    handoff(7, 1, EARLY_RETURN);
    handoff(7, UINT64_MAX, SUCCESS_RETURN);
    printf("Recovery runtime: %u cases passed\n", cases);
    return 0;
}
