// SPDX-License-Identifier: MIT
#include "slot_payload.h"
#include "boot_args.h"
#include "boot_log_reader.h"
#include "kernel_volume.h"
#include "../fastboot/boot_payload.h"

extern void nvme_digest(const void *src, UINTN bytes, UINT8 out[32]);

_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "Q8BSLOT1 byte order");
_Static_assert(sizeof(struct qcom_macos_slot_entry) == 48, "Q8BSLOT1 entry");
_Static_assert(offsetof(struct qcom_macos_slot_header, entries) == 64, "Q8BSLOT1 index");
_Static_assert(offsetof(struct qcom_macos_slot_header, padding) == 400, "Q8BSLOT1 reserved bytes");
_Static_assert(sizeof(struct qcom_macos_slot_header) == 4096, "Q8BSLOT1 header");
_Static_assert(offsetof(struct qcom_macos_slot_handoff, boot) == 112 &&
               sizeof(struct qcom_macos_slot_handoff) == 200, "QBR1 handoff prefix");

enum {
    MIB = 1024 * 1024, DARWIN_BOOT_REVISION = 0x00020000,
    ADT_PROPERTY = 36, HANDOFF_BYTES = ADT_PROPERTY + sizeof(struct qcom_macos_slot_handoff)
};

struct slot_input {
    const UINT8 *data;
    UINTN bytes;
};

struct slot_view {
    struct slot_input files[QCOM_MACOS_SLOT_COUNT];
    struct qcom_macos_slot_payload payload;
    UINTN args_length, selector, chosen, insert;
    int memory_map;
};

/* The caller may supply an unaligned receive buffer. */
static UINT32 get32(const UINT8 *data) {
    UINT32 value;
    __builtin_memcpy(&value, data, sizeof value);
    return value;
}

static UINT64 get64(const UINT8 *data) {
    UINT64 value;
    __builtin_memcpy(&value, data, sizeof value);
    return value;
}

static int zeroes(const UINT8 *data, UINTN bytes) {
    for (UINTN i = 0; i < bytes; ++i)
        if (data[i]) return 0;
    return 1;
}

static int word_is(const UINT8 *data, UINTN length, const char *word) {
    UINTN i = 0;
    while (i < length && word[i] && data[i] == (UINT8)word[i]) ++i;
    return i == length && !word[i];
}

#define AUTO_DISK "q8b-disk=auto"
#define NVME_DISK "q8b-nvme=1"
#define RTC_ARG " q8b-rtc=0x"
#define NSID_ARG " q8b-nsid=0x"
#define BOOT_ARG " q8b-boot=0x"

/* Native Adreno release profiles from resident_package_policy.py. Accept
 * token reordering, DPU 0/2/3 and optional Iris. A closed set also excludes
 * firmware-owned arguments and new lab switches by default. */
static int valid_args(struct slot_view *view) {
    enum { DPU2, DPU3, DISPLAY, TRANSFER, VBLANK0, VBLANK1, H4, NO_LC, BLUETOOTH, BOTH };
    static const char *const optional[] = {
        [DPU2] = "q8b-dpu=2", [DPU3] = "q8b-dpu=3", [DISPLAY] = "vmm-hide=WindowServer",
        [TRANSFER] = "offline-legacy-transfer=1", [VBLANK0] = "gop-hw-vblank=0",
        [VBLANK1] = "gop-hw-vblank=1",
        [H4] = "bt-transport-override=1", [NO_LC] = "no-lc=1",
        [BLUETOOTH] = "vmm-hide=bluetoothd", [BOTH] = "vmm-hide=WindowServer,bluetoothd",
        "offline-legacy-pm=1", "offline-legacy-validate=1",
        "q8b-radio=1", "q8b-wlan=1", "q8b-lan=1", "awdl=1",
        "q8v=1", "native-ufs-probe=0",
        "-v", "debug=0x14e", "-enable_kprintf_spam", "kt_fixed_zones=120", "-no_slto_panic",
        "use_contiguous_hint=0", "timebase-hz=24000000", "acm_fastsim=1",
        "kernel_stack_pages=2", "offline-key-events=1"
    };
    static const char *const required[] = {
        AUTO_DISK, "vc-text=0", "window-auto=0", "native-source-storage=1",
        "native-ufs-root=1", "native-ufs-coherent=0", "smp=1", "armcpu-self-ipi=1",
        "armcpu-edge=1", "aks=1", "aks-sls=3", "q8b-apfs=1", "log-reserve=32",
        "aks-data-identity=2", "data-persist=2", "log=1", "apfs-boot-shim=1",
        "vm_compressor=2", "vm_compression_limit=294912", "vm_max_num_swap_files=1",
        "kern.compressor_pool_multiplier=3", "offline-mobile-graphics-load=1",
        "offline-legacy-register=1", "offline-legacy-phase=4", "offline-legacy-gop=1",
        "offline-legacy-cpu-present=1",
        "vsync=60", "dpu-scanout=0", "fb-gpu=0", "fb-half=2", "backlight-control=0",
        "ethernet=1", "log-display=1", "gpu-addon=1", "q8b-gpu=4", "q8b-metal=2",
        "log-gpu=1", "ci-mps=0", "q8b-hid=1", "aks-keybag=1", "data-fua=1",
        "launchdsuffix=release", "q8b-usb=1"
    };
    enum {
        DISK = sizeof optional / sizeof optional[0],
        COUNT = DISK + sizeof required / sizeof required[0]
    };
    UINT8 seen[COUNT] = {0};
    const struct slot_input *args = &view->files[QCOM_MACOS_SLOT_ARGS];
    const UINT8 *data = args->data;
    /* Hash the complete file, but never pass its optional LF to DarwinBoot. */
    UINTN length = args->bytes;
    if (length && data[length - 1] == '\n') --length;
    if (!length || data[length - 1] == ' ') return 0;
    view->args_length = length;
    for (UINTN start = 0; start < length; ) {
        UINTN end = start;
        while (end < length && data[end] != ' ') ++end;
        UINTN i = 0;
        while (i < COUNT) {
            const char *word = i < DISK ? optional[i] : required[i - DISK];
            if (word_is(data + start, end - start, word)) break;
            ++i;
        }
        if (i == COUNT || seen[i]) return 0;
        seen[i] = 1;
        if (i == DISK) view->selector = start;
        start = end + 1;
    }
    for (UINTN i = DISK; i < COUNT; ++i)
        if (!seen[i]) return 0;
    if (seen[DPU2] + seen[DPU3] + seen[TRANSFER] != 1 ||
        seen[VBLANK1] != seen[DPU3] || seen[VBLANK0] == seen[VBLANK1]) return 0;
    if (seen[DISPLAY] + seen[BLUETOOTH] + seen[BOTH] > 1 ||
        seen[DISPLAY] + seen[BOTH] != !seen[TRANSFER] ||
        seen[BLUETOOTH] + seen[BOTH] != seen[H4] || seen[NO_LC] != seen[H4]) return 0;
    const UINTN suffix = sizeof(RTC_ARG NSID_ARG BOOT_ARG) - 1 + 16 + 8 + 16;
    return length - sizeof(AUTO_DISK) + sizeof(NVME_DISK) + suffix < BOOT_ARGS_CAP;
}

/* Locate the end of /chosen's property list before its first child. Never
 * accept a handoff supplied by a slot, even if the file hashes are valid. */
static int adt_node(struct slot_view *view, UINTN *cursor, unsigned depth, int parent_chosen) {
    const struct slot_input *tree = &view->files[QCOM_MACOS_SLOT_ADT];
    const UINT8 *data = tree->data;
    UINTN node = *cursor;
    if (depth > 64 || tree->bytes - node < 8) return 0;
    UINT32 properties = get32(data + node), children = get32(data + node + 4);
    *cursor += 8;
    int chosen = 0, map = 0, named = 0;
    unsigned ranges = 0;
    for (UINT32 i = 0; i < properties; ++i) {
        if (tree->bytes - *cursor < ADT_PROPERTY) return 0;
        const UINT8 *key = data + *cursor;
        UINTN length = get32(key + 32);
        *cursor += ADT_PROPERTY;
        UINTN padded = (length + 3) & ~(UINTN)3;
        if (padded > tree->bytes - *cursor) return 0;
        const UINT8 *value = data + *cursor;
        *cursor += padded;
        UINTN n = 0;
        while (n < 32 && key[n]) ++n;
        if (!n || n == 32 || word_is(key, n, QCOM_MACOS_SLOT_PROPERTY) ||
            word_is(key, n, "RAMDisk") || word_is(key, n, "PackedRAMDisk") ||
            word_is(key, n, "ephemeral-storage")) return 0;
        if (word_is(key, n, "name")) {
            if (named || !length || value[length - 1]) return 0;
            for (UINTN j = 0; j + 1 < length; ++j)
                if (!value[j]) return 0;
            named = 1;
            chosen = depth == 1 && word_is(value, length - 1, "chosen");
            map = parent_chosen && word_is(value, length - 1, "memory-map");
        } else if (parent_chosen) {
            unsigned bit = 0;
            if (word_is(key, n, "TrustCache")) bit = 1;
            if (word_is(key, n, "GpuAddon")) bit = 2;
            if (word_is(key, n, "RootPolicies")) bit = 4;
            if (bit && (length != 16 || !zeroes(value, length) || (ranges & bit))) return 0;
            ranges |= bit;
        }
    }
    if (chosen) {
        if (view->chosen) return 0;
        view->chosen = node;
        view->insert = *cursor;
    }
    if (map) {
        if (view->memory_map || ranges != 7 || properties != 4) return 0;
        view->memory_map = 1;
    }
    for (UINT32 i = 0; i < children; ++i)
        if (!adt_node(view, cursor, depth + 1, chosen)) return 0;
    return 1;
}

static int valid_driver(const struct slot_input *driver) {
    const UINT8 *data = driver->data;
    UINTN pe = get32(data + 60);
    if (data[0] != 'M' || data[1] != 'Z' || pe < 64 || pe > driver->bytes ||
        driver->bytes - pe < 24 + 70) return 0;
    const UINT8 *header = data + pe;
    UINTN optional = header[20] | (header[21] << 8);
    UINTN sections = header[6] | (header[7] << 8);
    /* AArch64 PE32+, EFI boot service driver, complete section directory. */
    return get32(header) == 0x4550 && header[4] == 0x64 && header[5] == 0xaa &&
           optional >= 70 && optional <= driver->bytes - pe - 24 && sections &&
           sections <= (driver->bytes - pe - 24 - optional) / 40 &&
           header[24] == 0x0b && header[25] == 2 && header[92] == 11 && !header[93];
}

static int valid_trust(const struct slot_input *trust) {
    UINTN count = get32(trust->data);
    if (!count || count > 128 || count > (trust->bytes - 4) / 4) return 0;
    UINTN start = get32(trust->data + 4);
    if (start < 4 + count * 4) return 0;
    for (UINTN i = 0; i < count; ++i) {
        UINTN end = i + 1 < count ? get32(trust->data + 8 + i * 4) : trust->bytes;
        if ((start & 3) || end > trust->bytes || end < start + 24) return 0;
        const UINT8 *module = trust->data + start;
        if (get32(module) != 2 || end - start != 24 + (UINTN)get32(module + 20) * 24) return 0;
        start = end;
    }
    return 1;
}

static int valid_runtime(struct slot_view *view) {
    const struct slot_input *files = view->files;
    const UINT8 *kernel = files[QCOM_MACOS_SLOT_KERNEL].data;
    const UINT8 *root = files[QCOM_MACOS_SLOT_VROOT].data;
    const UINT8 *addon = files[QCOM_MACOS_SLOT_ADDON].data;
    UINTN cursor = 0;
    if (!valid_args(view) || !adt_node(view, &cursor, 0, 0) ||
        !view->memory_map || cursor != files[QCOM_MACOS_SLOT_ADT].bytes) return 0;
    UINT32 subtype = get32(kernel + 8) & 0x00ffffff;
    UINT32 commands = get32(kernel + 16), bytes = get32(kernel + 20);
    if (get32(kernel) != 0xfeedfacf || get32(kernel + 4) != 0x0100000c ||
        (subtype != 0 && subtype != 2) || (get32(kernel + 12) != 2 && get32(kernel + 12) != 12) ||
        !commands || commands > bytes / 8 || bytes > files[QCOM_MACOS_SLOT_KERNEL].bytes - 32) return 0;
    if (!boot_log_equal(root, "VROOTB01", 8) || get64(root + 8) != 1 ||
        !get64(root + 16) || get64(root + 16) > 16 || get64(root + 24) != files[QCOM_MACOS_SLOT_VROOT].bytes ||
        !boot_log_equal(addon, "NGPUADD2", 8) || get64(addon + 16) != files[QCOM_MACOS_SLOT_ADDON].bytes) return 0;
    return valid_trust(&files[QCOM_MACOS_SLOT_TRUST]) && valid_driver(&files[QCOM_MACOS_SLOT_DARWIN]);
}

static EFI_STATUS inspect(const UINT8 *data, UINTN bytes, struct slot_view *view) {
    static const struct { UINTN min, max; } limits[] = {
        [QCOM_MACOS_SLOT_KERNEL] = {32, FB_KERNEL_LIMIT}, [QCOM_MACOS_SLOT_ADT] = {8, 16 * MIB - HANDOFF_BYTES},
        [QCOM_MACOS_SLOT_VROOT] = {32, 128 * MIB}, [QCOM_MACOS_SLOT_TRUST] = {8, 16 * MIB},
        [QCOM_MACOS_SLOT_ADDON] = {24, 64 * MIB}, [QCOM_MACOS_SLOT_ARGS] = {1, STATIC_ARGS_LIMIT},
        [QCOM_MACOS_SLOT_DARWIN] = {64, 16 * MIB}
    };
    const UINTN padding = offsetof(struct qcom_macos_slot_header, padding);
    if (!data || bytes != QCOM_MACOS_SLOT_BYTES || !boot_log_equal(data, QCOM_MACOS_SLOT_MAGIC, 8) ||
        get32(data + 8) != 1 || get32(data + 12) != QCOM_MACOS_SLOT_HEADER_BYTES || !get64(data + 16) ||
        !boot_log_equal(data + 24, qcom_macos_slot_build, 32) || get32(data + 56) != QCOM_MACOS_SLOT_COUNT ||
        get32(data + 60) || !zeroes(data + padding, QCOM_MACOS_SLOT_HEADER_BYTES - padding))
        return EFI_INVALID_PARAMETER;

    struct qcom_macos_slot_entry entries[QCOM_MACOS_SLOT_COUNT];
    __builtin_memcpy(entries, data + offsetof(struct qcom_macos_slot_header, entries), sizeof entries);
    UINTN next = QCOM_MACOS_SLOT_HEADER_BYTES;
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_COUNT; ++i) {
        UINTN length = entries[i].bytes;
        if (entries[i].offset != next || length < limits[i].min || length > limits[i].max ||
            length > bytes - next) return EFI_INVALID_PARAMETER;
        view->files[i] = (struct slot_input){data + next, length};
        UINTN end = next + length;
        next = (end + 4095) & ~(UINTN)4095;
        if (!zeroes(data + end, next - end)) return EFI_INVALID_PARAMETER;
    }
    if (!valid_runtime(view) || !zeroes(data + next, bytes - next)) return EFI_INVALID_PARAMETER;
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_COUNT; ++i) {
        UINT8 digest[32];
        nvme_digest(view->files[i].data, view->files[i].bytes, digest);
        if (!boot_log_equal(digest, entries[i].sha256, sizeof digest)) return EFI_DEVICE_ERROR;
    }
    view->payload.release = get64(data + 16);
    __builtin_memcpy(view->payload.build, qcom_macos_slot_build, sizeof qcom_macos_slot_build);
    nvme_digest(data, bytes, view->payload.sha256);
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_inspect(const void *data, UINTN bytes, struct qcom_macos_slot_payload *out) {
    if (!out) return EFI_INVALID_PARAMETER;
    struct slot_view view = {0};
    EFI_STATUS status = inspect(data, bytes, &view);
    if (!status) *out = view.payload;
    return status;
}

static EFI_STATUS slot_file(EFI_FILE_PROTOCOL *file, unsigned slot) {
    if (!file->GetInfo || !file->Read || !file->SetPosition) return EFI_UNSUPPORTED;
    union { EFI_FILE_INFO info; UINT8 bytes[256]; } details = {0};
    UINTN size = sizeof details;
    EFI_STATUS status = file->GetInfo(file, (EFI_GUID *)&gEfiFileInfoGuid, &size, &details);
    if (status) return status;
    static const CHAR16 names[][10] = {u"SLOT0.BIN", u"SLOT1.BIN"};
    const EFI_FILE_INFO *info = &details.info;
    if (size > sizeof details || info->Size > size ||
        info->Size < offsetof(EFI_FILE_INFO, FileName) + sizeof names[0] ||
        info->FileSize != QCOM_MACOS_SLOT_BYTES || info->PhysicalSize != QCOM_MACOS_SLOT_BYTES ||
        (info->Attribute & EFI_FILE_DIRECTORY)) return EFI_INVALID_PARAMETER;
    const CHAR16 *name = (const CHAR16 *)(details.bytes + offsetof(EFI_FILE_INFO, FileName));
    for (UINTN i = 0; i < sizeof names[0] / sizeof(CHAR16); ++i) {
        CHAR16 c = name[i];
        if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
        if (c != names[slot][i]) return EFI_INVALID_PARAMETER;
    }
    return file->SetPosition(file, 0);
}

static EFI_STATUS allocate(EFI_BOOT_SERVICES *bs, UINTN bytes, void **out) {
    void *pool = NULL;
    EFI_STATUS status = bs->AllocatePool(EfiLoaderData, bytes, &pool);
    if (status) return status;
    if (!pool) return EFI_OUT_OF_RESOURCES;
    *out = pool;
    return EFI_SUCCESS;
}

/* All FAT handles are closed before returning to a QBS1 disk probe or
 * calling any code from the slot. The caller owns the single pool on success. */
static EFI_STATUS read_slot(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                            unsigned slot, struct slot_view *view, void **pool) {
    static const CHAR16 *const paths[] = {QCOM_MACOS_SLOT0_PATH, QCOM_MACOS_SLOT1_PATH};
    if (!bs || !fs || slot > QCOM_MACOS_SLOT_B) return EFI_INVALID_PARAMETER;
    if (!bs->AllocatePool || !bs->FreePool || !fs->OpenVolume) return EFI_UNSUPPORTED;
    EFI_FILE_PROTOCOL *root = NULL, *file = NULL;
    EFI_STATUS status = fs->OpenVolume(fs, &root);
    if (!root || !root->Close) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    if (!status && !root->Open) status = EFI_UNSUPPORTED;
    if (!status) status = root->Open(root, &file, (CHAR16 *)paths[slot], EFI_FILE_MODE_READ, 0);
    if (!status && (!file || !file->Close)) status = EFI_DEVICE_ERROR;
    if (!status) status = slot_file(file, slot);
    void *data = NULL;
    if (!status) status = allocate(bs, QCOM_MACOS_SLOT_BYTES, &data);
    for (UINTN offset = 0; !status && offset < QCOM_MACOS_SLOT_BYTES; offset += MIB) {
        UINTN count = MIB;
        status = file->Read(file, &count, (UINT8 *)data + offset);
        if (!status && count != MIB) status = EFI_DEVICE_ERROR;
    }
    if (file && file->Close) {
        EFI_STATUS closed = file->Close(file);
        if (!status) status = closed;
    }
    EFI_STATUS closed = root->Close(root);
    if (!status) status = closed;
    if (!status) status = inspect(data, QCOM_MACOS_SLOT_BYTES, view);
    if (status) {
        if (data) bs->FreePool(data);
        return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    }
    *pool = data;
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_read(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                         unsigned slot, struct qcom_macos_slot_payload *out) {
    if (!out) return EFI_INVALID_PARAMETER;
    struct slot_view view = {0};
    void *pool = NULL;
    EFI_STATUS status = read_slot(bs, fs, slot, &view, &pool);
    if (status) return status;
    bs->FreePool(pool);
    *out = view.payload;
    return EFI_SUCCESS;
}

EFI_STATUS qcom_macos_slot_verify(EFI_BOOT_SERVICES *bs, EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                           unsigned slot, const struct qcom_macos_slot_payload *expected) {
    if (!expected) return EFI_INVALID_PARAMETER;
    struct qcom_macos_slot_payload actual;
    EFI_STATUS status = qcom_macos_slot_read(bs, fs, slot, &actual);
    if (status) return status;
    return boot_log_equal(&actual, expected, sizeof actual) ? EFI_SUCCESS : EFI_DEVICE_ERROR;
}

/* Confirm the manager was loaded from this exact FS and transport. The
 * manager's bound() owns the live GPT, extent and installation checks. */
static EFI_STATUS check_source(EFI_BOOT_SERVICES *bs, EFI_HANDLE image,
                               EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs, UINT32 nsid) {
    EFI_LOADED_IMAGE_PROTOCOL *loaded = NULL;
    EFI_STATUS status = bs->HandleProtocol(image, (EFI_GUID *)&gEfiLoadedImageProtocolGuid,
                                           (void **)&loaded);
    if (status) return status;
    if (!loaded || !loaded->DeviceHandle) return EFI_NOT_FOUND;
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *source = NULL;
    status = bs->HandleProtocol(loaded->DeviceHandle, (EFI_GUID *)&gEfiSimpleFileSystemProtocolGuid,
                                (void **)&source);
    if (status) return status;
    struct boot_log_partition esp;
    struct boot_log_media media = {.automatic = 1};
    if (source != fs || !boot_log_path(bs, loaded->DeviceHandle, &esp) ||
        !boot_log_namespace(&esp, &media) || media.nsid != nsid ||
        esp.hd->PartitionNumber != 1 ||
        !boot_log_equal(esp.hd->Signature, &qcom_macos_full[QCOM_MACOS_EFI].unique, sizeof(EFI_GUID)))
        return EFI_UNSUPPORTED;
    return EFI_SUCCESS;
}

static UINT64 counter_seconds(void) {
#if defined(__aarch64__) && !__STDC_HOSTED__
    UINT64 ticks, frequency;
    __asm__ volatile("mrs %0, CNTFRQ_EL0" : "=r"(frequency));
    __asm__ volatile("isb\n\tmrs %0, CNTPCT_EL0" : "=r"(ticks) :: "memory");
    if (!frequency || frequency > UINT32_MAX) return UINT64_MAX;
    return ticks / frequency;
#elif defined(QCOM_MACOS_SLOT_TEST_SECONDS) && __STDC_HOSTED__
    return QCOM_MACOS_SLOT_TEST_SECONDS;
#else
    return UINT64_MAX;
#endif
}

/* Same UTC and physical counter convention as Q8BStart and BootLog.c. */
static UINT64 board_rtc(EFI_RUNTIME_SERVICES *rt) {
    EFI_TIME time = {0};
    if (!rt || !rt->GetTime || rt->GetTime(&time, NULL) != EFI_SUCCESS ||
        time.Year < 2025 || time.Year > 2099 || time.Month < 1 || time.Month > 12 ||
        !time.Day || time.Hour > 23 || time.Minute > 59 || time.Second > 59 ||
        time.Nanosecond >= 1000000000 || (time.Daylight & ~EFI_TIME_ADJUST_DAYLIGHT) ||
        (time.TimeZone && time.TimeZone != EFI_UNSPECIFIED_TIMEZONE)) return 0;
    UINT64 seconds = counter_seconds();
    if (seconds > UINT32_MAX) return 0;
    UINT8 month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (time.Year % 4 == 0) ++month_days[1];
    if (time.Day > month_days[time.Month - 1]) return 0;
    UINT32 days = (time.Year - 1970u) * 365 + (time.Year - 1u) / 4 - 1969u / 4 + time.Day - 1;
    for (UINTN i = 1; i < time.Month; ++i) days += month_days[i - 1];
    UINT32 utc = days * 86400u + time.Hour * 3600u + time.Minute * 60u + time.Second;
    return ((UINT64)utc << 32) | seconds;
}

static CHAR16 *append_hex(CHAR16 *cursor, const char *prefix, UINT64 value, unsigned digits) {
    while (*prefix) *cursor++ = (UINT8)*prefix++;
    for (unsigned shift = digits * 4; shift; shift -= 4)
        *cursor++ = u"0123456789abcdef"[(value >> (shift - 4)) & 15];
    return cursor;
}

static void boot_args(CHAR16 *args, const struct slot_view *view, UINT32 nsid,
                      UINT64 attempt, EFI_RUNTIME_SERVICES *rt) {
    const struct slot_input *input = &view->files[QCOM_MACOS_SLOT_ARGS];
    UINTN prefix = view->selector;
    UINTN tail = prefix + sizeof(AUTO_DISK) - 1;
    if (!nsid) {
        if (prefix) --prefix;
        else ++tail;
    }
    CHAR16 *cursor = args;
    for (UINTN i = 0; i < prefix; ++i) *cursor++ = input->data[i];
    if (nsid) {
        for (UINTN i = 0; i < sizeof(NVME_DISK) - 1; ++i) *cursor++ = NVME_DISK[i];
    }
    for (UINTN i = tail; i < view->args_length; ++i) *cursor++ = input->data[i];
    if (nsid) {
        UINT64 rtc = board_rtc(rt);
        if (rtc) cursor = append_hex(cursor, RTC_ARG, rtc, 16);
        cursor = append_hex(cursor, NSID_ARG, nsid, 8);
    }
    cursor = append_hex(cursor, BOOT_ARG, attempt, 16);
    *cursor = 0;
}

/* kernel_volume frees each file separately on Close. Insert the property
 * while copying the tree, so the verified slot itself is never edited. */
static EFI_STATUS copy_files(struct kernel_volume *volume, const struct slot_view *view,
                             const struct qcom_macos_slot_handoff *handoff) {
    struct kernel_file *files[] = {
        &volume->kernel, &volume->adt, &volume->vroot, &volume->trust, &volume->addon
    };
    EFI_BOOT_SERVICES *bs = volume->bs;
    for (unsigned i = 0; i < QCOM_MACOS_SLOT_ARGS; ++i) {
        const struct slot_input *input = &view->files[i];
        struct kernel_file *file = files[i];
        file->length = input->bytes + (i == QCOM_MACOS_SLOT_ADT ? HANDOFF_BYTES : 0);
        void *buffer = NULL;
        EFI_STATUS status = allocate(bs, file->length, &buffer);
        if (status) return status;
        file->data = buffer;
        if (i != QCOM_MACOS_SLOT_ADT) {
            bs->CopyMem(buffer, input->data, input->bytes);
            continue;
        }
        UINT8 *property = file->data + view->insert;
        UINT32 count = get32(input->data + view->chosen) + 1;
        UINT32 length = sizeof *handoff;
        bs->CopyMem(buffer, input->data, view->insert);
        bs->CopyMem(file->data + view->chosen, &count, sizeof count);
        bs->SetMem(property, 32, 0);
        bs->CopyMem(property, QCOM_MACOS_SLOT_PROPERTY, sizeof QCOM_MACOS_SLOT_PROPERTY);
        bs->CopyMem(property + 32, &length, sizeof length);
        bs->CopyMem(property + ADT_PROPERTY, handoff, length);
        bs->CopyMem(property + HANDOFF_BYTES, input->data + view->insert, input->bytes - view->insert);
    }
    return EFI_SUCCESS;
}

struct slot_runtime {
    struct kernel_volume volume;
    EFI_HANDLE driver;
    CHAR16 args[BOOT_ARGS_CAP];
};

static EFI_STATUS start_driver(struct slot_runtime *run) {
    EFI_BOOT_SERVICES *bs = run->volume.bs;
    UINTN exit_size = 0;
    CHAR16 *exit_data = NULL;
    EFI_STATUS status = bs->StartImage(run->driver, &exit_size, &exit_data);
    if (exit_data) bs->FreePool(exit_data);
    if (status) return status;
    UNIXNU_LOADER_PROTOCOL *loader = NULL;
    status = bs->HandleProtocol(run->driver, (EFI_GUID *)&gUniXNULoaderProtocolGuid, (void **)&loader);
    if (status) return status;
    if (!loader || loader->Revision != DARWIN_BOOT_REVISION || !loader->Boot) return EFI_UNSUPPORTED;
    status = kernel_volume_install(&run->volume);
    if (status) return status;
    if (!run->volume.handle) return EFI_DEVICE_ERROR;
    UNIXNU_LOADER_BOOT_REQUEST request = {
        .Volume = run->volume.handle, .KernelPath = QCOM_MACOS_KERNEL_PATH, .BootArgs = run->args
    };
    status = loader->Boot(loader, &request);
    return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
}

EFI_STATUS qcom_macos_slot_boot(EFI_SYSTEM_TABLE *system, EFI_HANDLE image,
                         EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs,
                         const struct qcom_macos_slot_binding *binding,
                         const struct qcom_macos_slot_choice *choice, UINT32 nsid, UINT64 boot_attempt) {
    if (!system || !system->BootServices || !image || !fs || !binding || !choice ||
        choice->slot > QCOM_MACOS_SLOT_B || nsid == UINT32_MAX || !boot_attempt ||
        (choice->attempt && choice->attempt != boot_attempt) ||
        !binding->installation || !binding->log_first_4k || zeroes(binding->device, 32) ||
        zeroes(binding->disk, 32) || !boot_log_equal(binding->build, qcom_macos_slot_build, 32))
        return EFI_INVALID_PARAMETER;
    EFI_BOOT_SERVICES *bs = system->BootServices;
    if (!bs->HandleProtocol || !bs->AllocatePool || !bs->FreePool || !bs->CopyMem || !bs->SetMem ||
        !bs->LoadImage || !bs->StartImage || !bs->UnloadImage ||
        !bs->InstallProtocolInterface || !bs->UninstallProtocolInterface) return EFI_UNSUPPORTED;
    const struct qcom_macos_slot_handoff handoff = {.binding = *binding, .boot = *choice};
    EFI_STATUS status = check_source(bs, image, fs, nsid);
    if (status) return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    struct slot_view view = {0};
    void *pool = NULL;
    status = read_slot(bs, fs, (unsigned)handoff.boot.slot, &view, &pool);
    if (status) return status;
    if (!boot_log_equal(&view.payload, &handoff.boot.payload, sizeof view.payload)) {
        bs->FreePool(pool);
        return EFI_DEVICE_ERROR;
    }
    void *buffer = NULL;
    status = allocate(bs, sizeof(struct slot_runtime), &buffer);
    if (status) {
        bs->FreePool(pool);
        return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
    }
    struct slot_runtime *run = buffer;
    bs->SetMem(run, sizeof *run, 0);
    run->volume.bs = bs;
    status = copy_files(&run->volume, &view, &handoff);
    if (!status) {
        boot_args(run->args, &view, nsid, boot_attempt, system->RuntimeServices);
        const struct slot_input *driver = &view.files[QCOM_MACOS_SLOT_DARWIN];
        status = bs->LoadImage(FALSE, image, NULL, (void *)driver->data, driver->bytes, &run->driver);
        if (!status && !run->driver) status = EFI_DEVICE_ERROR;
    }
    bs->FreePool(pool);
    if (!status) status = start_driver(run);
    kernel_volume_close(&run->volume);
    if (run->driver) bs->UnloadImage(run->driver);
    bs->FreePool(run);
    return EFI_ERROR(status) ? status : EFI_DEVICE_ERROR;
}
