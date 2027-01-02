#include "runtime.h"
#include "storage.h"
#include "../fastboot/boot_payload.h"
#include "../fastboot/fb_uefi_ext.h"
#include "../loader/boot_args.h"
#include "../loader/kernel_volume.h"

struct runtime_record {
    UINT64 bytes;
    UINT8 sha[32];
};
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Recovery index byte order");
_Static_assert(sizeof(struct runtime_record) == 40, "Recovery index entry");

static struct {
    struct kernel_volume volume;
    struct kernel_file darwin, seed;
    EFI_HANDLE driver;
    UNIXNU_LOADER_PROTOCOL *loader;
} runtime;

/* FILES.IDX contains only sizes and digests. Paths and destinations are
 * fixed here, in media order, with DarwinBoot's per-input limits. */
enum { MIB = 1024 * 1024, DARWIN_BOOT_REVISION = 0x00020000 };
static const struct {
    const CHAR16 *path;
    UINTN minimum, limit;
    struct kernel_file *file;
} inputs[] = {
    {u"\\RUNTIME\\DARWIN.EFI", 64,  16 * MIB, &runtime.darwin},
    {u"\\RUNTIME\\KERNEL.BIN", 32, FB_KERNEL_LIMIT, &runtime.volume.kernel},
    {u"\\RUNTIME\\TREE.ADT",    8,  16 * MIB, &runtime.volume.adt},
    {u"\\RUNTIME\\ROOT.BIN",   32, 128 * MIB, &runtime.volume.vroot},
    {u"\\RUNTIME\\TRUST.BIN",   8,  16 * MIB, &runtime.volume.trust},
    {u"\\RUNTIME\\ADDON.BIN",  24,  64 * MIB, &runtime.volume.addon},
    {u"\\RUNTIME\\SEED.DBR",   32, 256 * MIB, &runtime.seed},
};
enum { INPUT_COUNT = sizeof(inputs) / sizeof(inputs[0]) };
_Static_assert(INPUT_COUNT == 7, "Recovery index count");

void recovery_runtime_close(void) {
    EFI_BOOT_SERVICES *bs = runtime.volume.bs;
    if (!bs) return;
    kernel_volume_close(&runtime.volume);
    if (runtime.driver) bs->UnloadImage(runtime.driver);
    if (runtime.darwin.data) bs->FreePool(runtime.darwin.data);
    if (runtime.seed.data) bs->FreePool(runtime.seed.data);
    __builtin_memset(&runtime, 0, sizeof(runtime));
}

static EFI_STATUS read_exact(EFI_FILE_PROTOCOL *file, void *buffer, UINTN bytes) {
    if (!file->GetInfo || !file->Read) return EFI_UNSUPPORTED;
    union { EFI_FILE_INFO info; UINT8 space[256]; } details = {0};
    UINTN size = sizeof(details);
    EFI_STATUS status = file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &size, &details);
    if (status) return status;
    if (size < offsetof(EFI_FILE_INFO, FileName) || size > sizeof(details) ||
        details.info.Size < offsetof(EFI_FILE_INFO, FileName) || details.info.Size > size ||
        (details.info.Attribute & EFI_FILE_DIRECTORY) || details.info.FileSize != bytes)
        return EFI_INVALID_PARAMETER;
    size = bytes;
    status = file->Read(file, &size, buffer);
    if (status) return status;
    return size == bytes ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

static EFI_STATUS read_verified(EFI_FILE_PROTOCOL *root, const CHAR16 *path, void *buffer,
                                UINTN bytes, const UINT8 expected[32]) {
    EFI_FILE_PROTOCOL *file = NULL;
    EFI_STATUS status = root->Open(root, &file, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (!file || !file->Close) return status ? status : EFI_DEVICE_ERROR;
    if (!status) status = read_exact(file, buffer, bytes);
    EFI_STATUS closed = file->Close(file);
    if (status || closed) return status ? status : closed;
    UINT8 digest[32];
    nvme_digest(buffer, bytes, digest);
    for (UINTN i = 0; i < sizeof(digest); ++i)
        if (digest[i] != expected[i]) return EFI_DEVICE_ERROR;
    return EFI_SUCCESS;
}

static EFI_STATUS read_inputs(EFI_FILE_PROTOCOL *root, const UINT8 index_digest[32]) {
    if (!root->Open) return EFI_UNSUPPORTED;
    struct runtime_record index[INPUT_COUNT];
    EFI_STATUS status = read_verified(root, u"\\RUNTIME\\FILES.IDX", index, sizeof(index), index_digest);
    if (status) return status;
    for (UINTN i = 0; i < INPUT_COUNT; ++i) {
        if (index[i].bytes < inputs[i].minimum || index[i].bytes > inputs[i].limit)
            return EFI_INVALID_PARAMETER;
    }
    for (UINTN i = 0; i < INPUT_COUNT; ++i) {
        struct kernel_file *file = inputs[i].file;
        void *data = NULL;
        status = runtime.volume.bs->AllocatePool(EfiLoaderData, index[i].bytes, &data);
        file->data = data;
        if (status) return status;
        if (!data) return EFI_OUT_OF_RESOURCES;
        file->length = index[i].bytes;
        status = read_verified(root, inputs[i].path, data, file->length, index[i].sha);
        if (status) return status;
    }
    /* DarwinBoot also accepts raw ramdisks. Recovery requires a packed seed. */
    for (UINTN i = 0; i < 8; ++i)
        if (runtime.seed.data[i] != "DBRDISK1"[i]) return EFI_INVALID_PARAMETER;
    return EFI_SUCCESS;
}

static EFI_STATUS read_source(EFI_BOOT_SERVICES *bs, EFI_HANDLE image, const UINT8 index_digest[32]) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    EFI_STATUS status = bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid, (void **)&loaded);
    if (status) return status;
    if (!loaded || !loaded->DeviceHandle) return EFI_NOT_FOUND;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    status = bs->HandleProtocol(loaded->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                (void **)&fs);
    if (status) return status;
    if (!fs || !fs->OpenVolume) return EFI_NOT_FOUND;
    EFI_FILE_PROTOCOL *root = NULL;
    status = fs->OpenVolume(fs, &root);
    if (!root || !root->Close) return status ? status : EFI_DEVICE_ERROR;
    if (!status) status = read_inputs(root, index_digest);
    EFI_STATUS closed = root->Close(root);
    return status ? status : closed;
}

static EFI_STATUS start_driver(EFI_BOOT_SERVICES *bs, EFI_HANDLE image) {
    EFI_STATUS status = bs->LoadImage(FALSE, image, NULL, runtime.darwin.data, runtime.darwin.length,
                                      &runtime.driver);
    if (status) return status;
    if (!runtime.driver) return EFI_DEVICE_ERROR;
    UINTN exit_size = 0;
    CHAR16 *exit_data = NULL;
    status = bs->StartImage(runtime.driver, &exit_size, &exit_data);
    if (exit_data) bs->FreePool(exit_data);
    if (status) return status;
    /* DarwinBoot publishes on its own image handle. Bind only to this copy. */
    status = bs->HandleProtocol(runtime.driver, (EFI_GUID *)&gUniXNULoaderProtocolGuid,
                                (void **)&runtime.loader);
    if (status) return status;
    if (!runtime.loader || runtime.loader->Revision != DARWIN_BOOT_REVISION || !runtime.loader->Boot)
        return EFI_UNSUPPORTED;
    status = kernel_volume_install(&runtime.volume);
    if (status) return status;
    return runtime.volume.handle ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

EFI_STATUS recovery_runtime_load(EFI_SYSTEM_TABLE *system, EFI_HANDLE image,
                                 const UINT8 index_digest[32]) {
    recovery_runtime_close();
    if (!system || !system->BootServices || !image || !index_digest) return EFI_INVALID_PARAMETER;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!bs->HandleProtocol || !bs->AllocatePool || !bs->FreePool || !bs->CopyMem || !bs->SetMem ||
        !bs->LoadImage || !bs->StartImage || !bs->UnloadImage ||
        !bs->InstallProtocolInterface || !bs->UninstallProtocolInterface) return EFI_UNSUPPORTED;
    runtime.volume.bs = bs;
    EFI_STATUS status = read_source(bs, image, index_digest);
    if (!status) status = start_driver(bs, image);
    if (status) recovery_runtime_close();
    return status;
}

EFI_STATUS recovery_embedded_load(EFI_SYSTEM_TABLE *system, EFI_HANDLE image, const UINT8 *payload, UINTN size) {
    recovery_runtime_close();
    struct runtime_record index[INPUT_COUNT];
    if (!system || !system->BootServices || !image || !payload || size <= sizeof(index))
        return EFI_INVALID_PARAMETER;
    __builtin_memcpy(index, payload, sizeof(index));
    payload += sizeof(index);
    size -= sizeof(index);
    runtime.volume.bs = system->BootServices;
    EFI_STATUS status = EFI_SUCCESS;
    for (UINTN i = 0; i < INPUT_COUNT; ++i) {
        UINTN bytes = index[i].bytes;
        if (bytes < inputs[i].minimum || bytes > inputs[i].limit || bytes > size) {
            status = EFI_INVALID_PARAMETER;
            break;
        }
        UINT8 digest[32];
        nvme_digest(payload, bytes, digest);
        for (UINTN j = 0; j < sizeof(digest); ++j)
            if (digest[j] != index[i].sha[j]) status = EFI_DEVICE_ERROR;
        if (status) break;
        struct kernel_file *file = inputs[i].file;
        status = runtime.volume.bs->AllocatePool(EfiLoaderData, bytes, (void **)&file->data);
        if (status) break;
        __builtin_memcpy(file->data, payload, bytes);
        file->length = bytes;
        payload += bytes;
        size -= bytes;
    }
    if (!status && size) status = EFI_INVALID_PARAMETER;
    for (UINTN i = 0; !status && i < 8; ++i)
        if (runtime.seed.data[i] != "DBRDISK1"[i]) status = EFI_INVALID_PARAMETER;
    if (!status) status = start_driver(system->BootServices, image);
    if (status) recovery_runtime_close();
    return status;
}

static CHAR16 *append_hex(CHAR16 *cursor, const CHAR16 *prefix, UINT64 value, unsigned digits) {
    while (*prefix) *cursor++ = *prefix++;
    for (unsigned shift = digits * 4; shift; shift -= 4)
        *cursor++ = u"0123456789abcdef"[(value >> (shift - 4)) & 15];
    return cursor;
}

static EFI_STATUS boot_runtime(BOOLEAN ufs, UINT32 nsid, UINT64 attempt) {
    if (!runtime.loader) return EFI_NOT_READY;
    if (ufs ? !attempt : (!nsid || nsid == UINT32_MAX)) {
        recovery_runtime_close();
        return EFI_INVALID_PARAMETER;
    }
    /* data-resume with RAM Data, disk logging disabled and FIXED_WINDOW_ARGS. */
    static const CHAR16 base[] =
        u"-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 -no_slto_panic "
        u"use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 kernel_stack_pages=2 window-auto=0 "
        u"native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 aks=1 aks-sls=3 offline-key-events=1 "
        u"log=0 smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks-data-identity=2 data-persist=0 "
        u"apfs-boot-shim=1 vm_compressor=2 vm_compression_limit=294912 vm_max_num_swap_files=1 "
        u"kern.compressor_pool_multiplier=3 log-reserve=32";
    static const CHAR16 nvme[] = u" q8b-nvme=1";
    static const CHAR16 lun0[] = u" q8b-nvme=0 q8b-ufs-lun=0";
    static const CHAR16 mode[] = u" q8b-ram=1 q8b-recovery=";
    static const CHAR16 job[] = u" q8b-job=0x";
    static const CHAR16 ns[] = u" q8b-nsid=0x";
    CHAR16 args[BOOT_ARGS_CAP];
    _Static_assert(sizeof(nvme) <= sizeof(lun0) && sizeof(base) + sizeof(lun0) + sizeof(mode) +
                   sizeof(job) + sizeof(ns) + (1 + 16 + 8) * sizeof(CHAR16) <= sizeof(args),
                   "Recovery boot args");
    __builtin_memcpy(args, base, sizeof(base));
    CHAR16 *cursor = args + sizeof(base) / sizeof(CHAR16) - 1;
    const CHAR16 *storage = ufs ? lun0 : nvme;
    while (*storage) *cursor++ = *storage++;
    cursor = append_hex(cursor, mode, attempt ? 1 : 2, 1);
    if (attempt) cursor = append_hex(cursor, job, attempt, 16);
    if (!ufs) cursor = append_hex(cursor, ns, nsid, 8);
    *cursor = 0;

    UNIXNU_LOADER_BOOT_REQUEST request = {
        .Volume = runtime.volume.handle, .KernelPath = QCOM_MACOS_KERNEL_PATH, .BootArgs = args,
        .Ramdisk = runtime.seed.data, .RamdiskSize = runtime.seed.length
    };
    EFI_STATUS status = runtime.loader->Boot(runtime.loader, &request);
    recovery_runtime_close();
    return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
}

EFI_STATUS recovery_runtime_boot(UINT32 nsid, UINT64 attempt) {
    return boot_runtime(FALSE, nsid, attempt);
}

EFI_STATUS recovery_runtime_boot_ufs(UINT64 attempt) {
    return boot_runtime(TRUE, 0, attempt);
}
