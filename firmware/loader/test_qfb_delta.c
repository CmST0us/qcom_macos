/* In-memory EFI protocols for test_qfb_delta.py. Exercise the actual request
 * consumer, keeping the freestanding memory routines private to the fixture. */
#define memcpy loader_memcpy
#define memset loader_memset
#define memmove loader_memmove
#include "q8b_start.c"
#undef memcpy
#undef memset
#undef memmove

#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

static EFI_FILE_PROTOCOL request, baseline;
static struct {
    const UINT8 *flag, *base;
    UINTN flag_size, base_size, position;
    const char *fault;
    int deleted, reopened, opened_base, closed_base, sought, verified_crc, installed, pools;
} esp;

static int fault(const char *name) {
    return strcmp(esp.fault, name) == 0;
}

static int path_is(const CHAR16 *path, const CHAR16 *name) {
    while (*name && *path == *name) {
        path++;
        name++;
    }
    return *path == *name;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out,
                            CHAR16 *path, UINT64 mode, UINT64 attributes) {
    (void)root;
    assert(!attributes);
    if (path_is(path, Q8B_KERNEL_PATH)) {
        assert(mode == EFI_FILE_MODE_READ && esp.deleted && esp.reopened);
        assert(!esp.opened_base && !fault("no-base-access"));
        if (fault("missing")) return EFI_NOT_FOUND;
        esp.opened_base = 1;
        *out = &baseline;
        return EFI_SUCCESS;
    }
    assert(path_is(path, u"\\EFI\\Q8B\\BOOT_XNU.FLAG") || path_is(path, u"\\EFI\\Q8B\\FBBOOT.LZ4"));
    if (esp.deleted) {
        esp.reopened = 1;
        if (fault("reopen")) return EFI_DEVICE_ERROR;
        if (!fault("present")) return EFI_NOT_FOUND;
    }
    *out = &request;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *file) {
    if (file == &baseline) esp.closed_base++;
    return EFI_SUCCESS;
}

static EFI_STATUS delete_file(EFI_FILE_PROTOCOL *file) {
    assert(file == &request && !esp.deleted);
    esp.deleted = 1;
    return fault("delete") ? 1 : EFI_SUCCESS;  /* EFI warning */
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    EFI_FILE_INFO *info = buffer;
    assert(guid_eq(guid, &gEfiFileInfoGuid) && *size >= sizeof(*info));
    *size = sizeof(*info);
    info->FileSize = esp.flag_size;
    info->Attribute = 0;
    if (file == &baseline) {
        info->FileSize = QFD2_BASE_SIZE + fault("large") - fault("small");
        if (fault("directory")) info->Attribute = EFI_FILE_DIRECTORY;
        if (fault("short-info")) *size = 1;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS seek_base(EFI_FILE_PROTOCOL *file, UINT64 position) {
    assert(file == &baseline && position < esp.base_size);
    if (esp.flag[3] == '2') assert(position == QFD2_BASE_SIZE - QFD2_TAIL_SIZE);
    if (fault("seek")) return EFI_DEVICE_ERROR;
    esp.position = position;
    esp.sought = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *buffer) {
    if (file == &request) {
        assert(*size == esp.flag_size && !esp.deleted);
        memcpy(buffer, esp.flag, *size);
    } else {
        assert(*size && *size <= 1024 * 1024 && !esp.closed_base);
        if (fault("read")) return EFI_DEVICE_ERROR;
        if (fault("short-read") || (esp.sought && fault("short-tail"))) (*size)--;
        assert(esp.position + *size <= esp.base_size);
        memcpy(buffer, esp.base + esp.position, *size);
        esp.position += *size;
    }
    return EFI_SUCCESS;
}

static EFI_STATUS allocate_pool(EFI_MEMORY_TYPE type, UINTN size, void **buffer) {
    assert(type == EfiLoaderData && size != QFD2_BASE_SIZE);
    if (esp.opened_base && fault("allocation")) return EFI_OUT_OF_RESOURCES;
    *buffer = malloc(size);
    assert(*buffer);
    esp.pools++;
    return EFI_SUCCESS;
}

static EFI_STATUS free_pool(void *buffer) {
    assert(buffer && esp.pools > 0);
    free(buffer);
    esp.pools--;
    return EFI_SUCCESS;
}

static void copy_mem(void *dest, const void *src, UINTN count) {
    memcpy(dest, src, count);
}

static EFI_STATUS calculate_crc(const void *data, UINTN size, UINT32 *crc) {
    assert(esp.closed_base == esp.opened_base && !esp.verified_crc);
    *crc = crc32(0, data, size);
    esp.verified_crc = 1;
    return EFI_SUCCESS;
}

static EFI_STATUS install(EFI_HANDLE *handle, EFI_GUID *guid, UINT32 type, void *fs) {
    assert(esp.verified_crc && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid) && !type);
    *handle = fs;
    esp.installed++;
    return EFI_SUCCESS;
}

static EFI_STATUS uninstall(EFI_HANDLE handle, EFI_GUID *guid, void *fs) {
    assert(handle == fs && guid_eq(guid, &gEfiSimpleFileSystemProtocolGuid));
    return EFI_SUCCESS;
}

int test_boot(const UINT8 *flag, UINTN flag_size, const UINT8 *base, UINTN base_size,
              int usb, const char *failure, char *log, UINTN capacity) {
    memset(&esp, 0, sizeof(esp));
    esp.flag = flag;
    esp.flag_size = flag_size;
    esp.base = base;
    esp.base_size = base_size;
    esp.fault = failure;
    EFI_FILE_PROTOCOL root = { .Open = open_file };
    request = (EFI_FILE_PROTOCOL) {
        .Close = close_file, .Delete = delete_file, .GetInfo = file_info, .Read = read_file
    };
    baseline = (EFI_FILE_PROTOCOL) {
        .Close = close_file, .GetInfo = file_info, .Read = read_file,
        .SetPosition = fault("no-seek") ? NULL : seek_base
    };
    EFI_BOOT_SERVICES bs = {
        .AllocatePool = allocate_pool, .FreePool = free_pool, .CopyMem = copy_mem,
        .CalculateCrc32 = calculate_crc, .InstallProtocolInterface = install,
        .UninstallProtocolInterface = uninstall
    };
    struct kernel_volume volume = { .bs = &bs };
    struct trial_inputs trial = {0};
    LOGBUF lb = { log, capacity, 0 };
    enum usb_request result = consume_boot_request(&root, &volume, usb ? NULL : &trial, &lb);
    assert(esp.closed_base == esp.opened_base && esp.installed == (result == USB_CONSUMED));
    assert((result == USB_ABSENT) == !esp.deleted);
    if (result == USB_CONSUMED) {
        if (esp.opened_base && esp.flag[3] == '2') {
            assert(esp.position == (volume.kernel.length < QFD2_TAIL_SIZE ?
                                    volume.kernel.length : QFD2_BASE_SIZE));
        }
        if (!usb) {
            const UINT8 *adt = volume.kernel.data + volume.kernel.length;
            const UINT8 *seed = adt + volume.adt.length;
            const UINT8 *trust = seed + trial.seed_size + trial.args_size;
            assert(!memcmp(volume.adt.data, adt, volume.adt.length));
            assert(!memcmp(trial.seed, seed, trial.seed_size + trial.args_size));
            if (volume.trust.length) {
                assert(!memcmp(volume.trust.data, trust, volume.trust.length));
                assert(!memcmp(volume.addon.data, trust + volume.trust.length, volume.addon.length));
            }
            free_pool(trial.seed);
        }
        kernel_volume_close(&volume);
    }
    assert(!esp.pools);
    return result;
}
