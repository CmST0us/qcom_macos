/* File-backed semantics in memory. Test the production counter and the same
 * sample/encode/validate functions used by XNU, including interrupted boots. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "boot_log_reader.h"

static unsigned char log_block[4096];
static EFI_STATUS read_result;
static UINT64 log_first = 31237888;
static int reject_disk, auto_nvme, recovery_pending;
static unsigned log_reads;
static EFI_STATUS fixture_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, void *block, UINT64 *first,
                              struct boot_log_media *media) {
    if (device) return read_boot_log(bs, device, block, first, media);
    ++log_reads;
    media->valid_esp = 1;
    if (media->automatic) media->nvme = auto_nvme;
    if (media->automatic || media->nvme || media->apfs) {
        media->nvme_path = media->nvme;
        media->nsid = media->nvme ? 7 : 0;
        media->block_size = media->nvme ? 512 : 4096;
        media->last_lba = (log_first + 33 * 256) * (4096 / media->block_size) - 1;
        media->stage = reject_disk ? "backup" : "log";
        if (reject_disk) return EFI_UNSUPPORTED;
        if (recovery_pending) {
            media->stage = "recovery";
            media->recovery_pending = 1;
            return EFI_NOT_READY;
        }
        media->verified = 1;
    }
    if (read_result != EFI_SUCCESS) return read_result;
    *first = log_first;
    memcpy(block, log_block, sizeof log_block);
    return EFI_SUCCESS;
}

#define read_boot_log fixture_log
#undef memcpy
#undef memset
#undef memmove
#define memcpy loader_memcpy
#define memset loader_memset
#define memmove loader_memmove
#include "qcom_macos_start.c"
#undef memcpy
#undef memset
#undef memmove
#undef read_boot_log

enum fault { NONE, SHORT_WRITE, SHORT_READ, FLUSH_ERROR, CORRUPT, NO_ESP };
static enum fault error;
static struct boot_attempt saved;
static UINTN length;
static EFI_FILE_PROTOCOL args_file;
static const char *file_args;
static int no_log_buffer;
static unsigned usb_opens, tcp_opens;
static EFI_LOADED_IMAGE_PROTOCOL usb_child;
static unsigned usb_starts, usb_unloads;
static int usb_assets;

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **buf) {
    assert(type == EfiLoaderData);
    if (no_log_buffer && size == 4096) return EFI_OUT_OF_RESOURCES;
    *buf = malloc(size);
    return *buf ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}

static EFI_STATUS release(void *buf) {
    free(buf);
    return EFI_SUCCESS;
}

static EFI_STATUS file_info(EFI_FILE_PROTOCOL *file, EFI_GUID *guid, UINTN *size, void *buffer) {
    assert(file && guid_eq(guid, &gEfiFileInfoGuid) && *size >= sizeof(EFI_FILE_INFO));
    *size = sizeof(EFI_FILE_INFO);
    EFI_FILE_INFO *info = buffer;
    info->FileSize = file == &args_file ? strlen(file_args) : length;
    info->Attribute = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *buffer) {
    if (file == &args_file) {
        assert(*size == strlen(file_args));
        if (error == SHORT_READ) --*size;
        memcpy(buffer, file_args, *size);
        return EFI_SUCCESS;
    }
    assert(file && *size == length && length <= sizeof saved);
    if (error == SHORT_READ) --*size;
    memcpy(buffer, &saved, *size);
    return EFI_SUCCESS;
}

static EFI_STATUS write_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *buffer) {
    assert(file && *size == sizeof saved);
    if (error == SHORT_WRITE) --*size;
    memcpy(&saved, buffer, *size);
    if (error == CORRUPT) ++saved.id;
    length = *size;
    return EFI_SUCCESS;
}

static EFI_STATUS close_file(EFI_FILE_PROTOCOL *file) {
    assert(file);
    return EFI_SUCCESS;
}

static EFI_STATUS flush(EFI_FILE_PROTOCOL *file) {
    assert(file);
    return error == FLUSH_ERROR ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS open_file(EFI_FILE_PROTOCOL *root, EFI_FILE_PROTOCOL **out, CHAR16 *path,
                            UINT64 mode, UINT64 attrs) {
    assert(root && !attrs);
    if (boot_log_equal(path, usb_image_path, sizeof usb_image_path)) {
        ++usb_opens;
        if (!usb_assets) return EFI_NOT_FOUND;
    }
    if (boot_log_equal(path, tcp_image_path, sizeof tcp_image_path)) {
        ++tcp_opens;
        return EFI_NOT_FOUND;
    }
    if (boot_log_equal(path, usb_log_path, sizeof usb_log_path) ||
        boot_log_equal(path, preboot_log, sizeof preboot_log)) return EFI_NOT_FOUND;
    static const CHAR16 args_path[] = u"\\EFI\\Q8B\\BOOT_ARGS.TXT";
    static const CHAR16 usb_prefix[] = u"\\EFI\\Q8B\\usb.";
    if (boot_log_equal(path, args_path, sizeof args_path) ||
        (usb_assets && boot_log_equal(path, usb_prefix, sizeof usb_prefix - sizeof(CHAR16)))) {
        if (!file_args) return EFI_NOT_FOUND;
        args_file = (EFI_FILE_PROTOCOL){.GetInfo = file_info, .Read = read_file, .Close = close_file};
        *out = &args_file;
        return EFI_SUCCESS;
    }
    assert(boot_log_equal(path, counter_path, sizeof counter_path));
    if (error == NO_ESP) return EFI_DEVICE_ERROR;
    if (!length && !(mode & EFI_FILE_MODE_CREATE)) return EFI_NOT_FOUND;
    *out = root;
    return EFI_SUCCESS;
}

static char console[256];
static char log_text[2048];
static int clock_unavailable;
static EFI_STATUS output_string(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out, CHAR16 *value) {
    assert(out);
    UINTN n = 0;
    while (*value) {
        assert(n + 1 < sizeof(console));
        console[n++] = (char)*value++;
    }
    console[n] = 0;
    return EFI_SUCCESS;
}

static struct physical_counter test_counter(void) {
    return (struct physical_counter){.ticks = 42, .frequency = 3};
}

static EFI_STATUS test_time(EFI_TIME *time, EFI_TIME_CAPABILITIES *capabilities) {
    assert(!capabilities);
    if (clock_unavailable) return EFI_DEVICE_ERROR;
    *time = (EFI_TIME){.Year = 2026, .Month = 12, .Day = 31, .TimeZone = EFI_UNSPECIFIED_TIMEZONE};
    return EFI_SUCCESS;
}

/* The old smoke image has just one small partition with its own GUID.
 * Its ESP has a full path but cannot supply a Q8B health receipt. */
static EFI_STATUS mini_protocol(EFI_HANDLE handle, EFI_GUID *guid, void **out) {
    if (handle == &usb_child) assert(guid_eq(guid, &gEfiLoadedImageProtocolGuid));
    else assert(guid_eq(guid, &gEfiDevicePathProtocolGuid));
    *out = handle;
    return EFI_SUCCESS;
}

static EFI_STATUS no_siblings(EFI_LOCATE_SEARCH_TYPE type, EFI_GUID *guid, void *key,
                              UINTN *count, EFI_HANDLE **handles) {
    (void)type; (void)guid; (void)key; (void)count; (void)handles;
    return EFI_NOT_FOUND;
}

static EFI_FILE_PROTOCOL root = {
    .Open = open_file, .GetInfo = file_info, .Read = read_file, .Write = write_file,
    .Flush = flush, .Close = close_file
};

static EFI_STATUS reopen_volume(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs, EFI_FILE_PROTOCOL **volume) {
    assert(sfs);
    *volume = &root;
    return EFI_SUCCESS;
}

static EFI_STATUS load_usb(BOOLEAN policy, EFI_HANDLE parent, void *path, void *data,
                           UINTN bytes, EFI_HANDLE *image) {
    assert(!policy && !parent && !data && !bytes && path);
    const EFI_DEVICE_PATH_PROTOCOL *file = path;
    while (file->Type != MEDIA_DEVICE_PATH) file = dp_next_node(file);
    assert(file->SubType == MEDIA_HARDDRIVE_DP);
    file = dp_next_node(file);
    assert(file->SubType == MEDIA_FILEPATH_DP && dp_node_len(file) == sizeof(*file) + sizeof usb_image_path);
    assert(!memcmp(file + 1, usb_image_path, sizeof usb_image_path));
    assert(dp_next_node(file)->Type == END_DEVICE_PATH_TYPE);
    *image = &usb_child;
    return EFI_SUCCESS;
}

static EFI_STATUS start_usb(EFI_HANDLE image, UINTN *size, CHAR16 **data) {
    assert(image == &usb_child && !size && !data);
    static const CHAR16 suffix[] = u" q8b-nvme=1";
    assert(usb_child.LoadOptionsSize > sizeof suffix);
    const UINT8 *end = (const UINT8 *)usb_child.LoadOptions + usb_child.LoadOptionsSize;
    assert(!memcmp(end - sizeof suffix, suffix, sizeof suffix));
    ++usb_starts;
    return EFI_DEVICE_ERROR; /* The Linux handoff returned. */
}

static EFI_STATUS unload_usb(EFI_HANDLE image) {
    assert(image == &usb_child);
    ++usb_unloads;
    return EFI_SUCCESS;
}

static EFI_BOOT_SERVICES bs = {
    .AllocatePool = allocate, .FreePool = release, .HandleProtocol = mini_protocol,
    .LocateHandleBuffer = no_siblings, .LoadImage = load_usb, .StartImage = start_usb, .UnloadImage = unload_usb
};

static const char *prepare(CHAR16 *args, int resident, EFI_HANDLE device) {
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL out = {.OutputString = output_string};
    EFI_RUNTIME_SERVICES rt = {.GetTime = test_time};
    EFI_SYSTEM_TABLE system = {.BootServices = &bs, .ConOut = &out, .RuntimeServices = &rt};
    LOGBUF lb = {log_text, sizeof log_text, 0};
    console[0] = 0;
    const char *reason = begin_auto_boot(&bs, device, &root, args, test_counter, &lb, &system, resident);
    log_text[lb.len] = 0;
    if (console[0]) assert(strstr(log_text, console));
    return reason;
}

static void expect_suffix(const CHAR16 *args, size_t offset, int nvme, int resident) {
    const char *nsid = nvme ? " q8b-nsid=0x00000007" : "";
    char attempt[32] = {0}, suffix[80];
    if (resident)
        snprintf(attempt, sizeof attempt, " q8b-boot=0x%016llx", (unsigned long long)saved.id);
    const int fits = offset + RTC_ARG_LENGTH + strlen(nsid) + strlen(attempt) < BOOT_ARGS_CAP;
    const int sampled = fits && !clock_unavailable;
    int n = snprintf(suffix, sizeof suffix, "%s%s%s",
                     sampled ? " q8b-rtc=0x6b359b000000000e" : "", nsid, attempt);
    assert(n >= 0 && (size_t)n < sizeof suffix && offset + n < BOOT_ARGS_CAP);
    for (int i = 0; i <= n; ++i) assert(args[offset + i] == (UINT8)suffix[i]);
    assert((strstr(log_text, "Q8B RTC: utc=1798675200 counter=14 zone=2047") != NULL) == sampled);
    assert((strstr(log_text, "Q8B RTC: unavailable") != NULL) == (fits && clock_unavailable));
}

static void boot_args(CHAR16 *args, const char *expected, int count) {
    size_t original = 0;
    while (original < BOOT_ARGS_CAP && args[original]) ++original;
    UINTN offset = 0;
    enum boot_disk mode = original <= STATIC_ARGS_LIMIT ? boot_disk_mode(args, &offset) : DISK_INVALID;
    const char *reason = prepare(args, 1, NULL);
    if (mode == DISK_AUTO) {
        assert(strstr(log_text, "[Q8BStart] storage=auto\r\n"));
        if (auto_nvme) {
            char field[48];
            snprintf(field, sizeof field, " args=%zu stage=", original);
            assert(strstr(console, field));
        } else {
            assert(!console[0]);
        }
    }
    if (expected) {
        assert(reason && !strcmp(reason, expected));
        return;
    }
    assert(!reason && saved.count == '0' + count && saved.required == QcomMacosHealthAll);
    assert(native_apfs(args));
    const int nvme = mode == DISK_NVME || (mode == DISK_AUTO && auto_nvme);
    size_t resolved = original;
    if (mode == DISK_AUTO) {
        resolved -= strlen(" q8b-disk=auto");
        if (nvme) resolved += strlen(" q8b-nvme=1");
    }
    expect_suffix(args, resolved, nvme, 1);
    assert(!required_health(args)); // no static or duplicate attempt
}

static void boot(const char *expected, int count) {
    CHAR16 args[BOOT_ARGS_CAP] = u"log=1 log-display=1 q8b-apfs=1 data-persist=2 log-reserve=32 q8b-usb=1";
    boot_args(args, expected, count);
    assert(!console[0]);
}

static void boot_nvme(const char *expected, int count) {
    CHAR16 args[BOOT_ARGS_CAP] = u"native-ufs-root=1 native-ufs-coherent=0 q8b-nvme=1 q8b-apfs=1 "
                                  u"log=1 log-display=1 data-persist=2 log-reserve=32 q8b-usb=1";
    boot_args(args, expected, count);
    assert(strstr(console, "[Q8BStart] NVMe nsid=7 bps=512"));
}

static void receipt(UINT64 id, unsigned required) {
    struct boot_log_header h = {
        .version = 5, .header_bytes = sizeof h, .boot_id = 41,
        .first_lba = log_first, .window_blocks = 8192, .state = 2, .rounds = 8, .slots_written = 8
    };
    memcpy(h.magic, "SHLOG001", sizeof h.magic);
    struct qcom_macos_health health = {.attempt = id, .required = required};
    for (unsigned i = 1; i <= 2; ++i)
        qcom_macos_health_sample(&health, i, required, 2, 107, 108);
    qcom_macos_health_sample(&health, 3, required & ~QcomMacosHealthUsb, 2, 107, 108);
    qcom_macos_health_sample(&health, 4, required, 2, 107, 108);
    qcom_macos_health_sample(&health, 5, required, 2, 109, 110);
    qcom_macos_health_sample(&health, 6, required, 2, 109, 110);
    if (required == QcomMacosHealthAll) assert(!health.ready_round);
    qcom_macos_health_sample(&health, 7, required, 2, 109, 110);
    qcom_macos_health_sample(&health, 8, QcomMacosHealthData, 2, 0, 0); // orderly UI exit
    assert(health.ready_round);
    qcom_macos_health_encode(log_block, &h, &health);
    qcom_macos_health_sample(&health, 9, 0, 7, 0, 0);
    if (required & QcomMacosHealthData) assert(!health.ready_round);
}

static void check_limits(void) {
    for (unsigned i = 0; i < 11; ++i) {
        boot(NULL, 1);
        receipt(saved.id, QcomMacosHealthAll);
    }
    boot(NULL, 1);
    boot(NULL, 2); // stale receipt, same counter ticks
    boot(NULL, 3);
    boot("FASTBOOT_FAILSAFE", 0);
    boot("FASTBOOT_FAILSAFE", 0);
    assert(saved.count == '3');
    receipt(saved.id, QcomMacosHealthAll);
    boot(NULL, 1); // healthy third attempt beats the threshold
    receipt(saved.id, QcomMacosHealthAll);
    struct qcom_macos_health_block fresh;
    memcpy(&fresh, log_block, sizeof fresh);
    fresh.data_state = 3; // A legacy initialization receipt cannot acknowledge native APFS.
    fresh.crc = qcom_macos_health_crc(&fresh, sizeof fresh - sizeof fresh.crc);
    memcpy(log_block, &fresh, sizeof fresh);
    boot(NULL, 2);
    receipt(saved.id, QcomMacosHealthAll);
    boot(NULL, 1);
    receipt(0, QcomMacosHealthAll);
    boot(NULL, 2); // RAM or USB boot
    receipt(saved.id, QcomMacosHealthInit);
    boot(NULL, 3); // weaker policy
    receipt(saved.id, QcomMacosHealthAll);
    read_result = EFI_DEVICE_ERROR;
    boot("FASTBOOT_FAILSAFE", 0);
    read_result = EFI_SUCCESS;
    log_block[262] ^= 1;
    boot("FASTBOOT_FAILSAFE", 0);
    length = 0; // explicit recovery
    boot(NULL, 1);
}

static void check_data_args(void) {
    CHAR16 args[BOOT_ARGS_CAP];
    static const UINT8 native[] = "data-persist=2\tq8b-apfs=1 log-reserve=32\r\n";
    static const CHAR16 expected[] = u"data-persist=2 q8b-apfs=1 log-reserve=32";
    assert(copy_boot_args(args, native, sizeof native, u"") == sizeof native - 3);
    assert(!memcmp(args, expected, sizeof expected) && native_apfs(args));
    assert(required_health(args) == (QcomMacosHealthInit | QcomMacosHealthData));
    assert(required_health(u"q8b-apfs=1") == (QcomMacosHealthInit | QcomMacosHealthData));
    assert(required_health(u"q8b-apfs=10 other=q8b-apfs=1") == QcomMacosHealthInit);
    assert(!native_apfs(u"q8b-ram=1 data-persist=0"));
    assert(!native_apfs(u"data-init-empty=1 data-persist=2"));
    assert(!copy_boot_args(args, NULL, 0, u"-v"));
    assert(!memcmp(args, u"-v", sizeof(u"-v")) && !native_apfs(args));
}

static void check_nvme(void) {
    UINTN offset = 0;
    assert(boot_disk_mode(u"other=q8b-nvme=1 q8b-nvme-extra=1", &offset) == DISK_UFS);
    assert(boot_disk_mode(u"q8b-nvme=0", &offset) == DISK_UFS);
    assert(boot_disk_mode(u"native-ufs-root=1 q8b-apfs=1 q8b-nvme=10", &offset) == DISK_INVALID);
    assert(boot_disk_mode(u"q8b-nvme=0 q8b-nvme=1 native-ufs-root=1 q8b-apfs=1", &offset) == DISK_INVALID);
    assert(boot_disk_mode(u"q8b-nvme=1 native-ufs-root=1 q8b-apfs=1 q8b-apfs=0", &offset) == DISK_INVALID);
    assert(boot_disk_mode(u"q8b-nvme=1 q8b-apfs=1", &offset) == DISK_INVALID);
    assert(boot_disk_mode(u"native-ufs-root=1 q8b-nvme=1", &offset) == DISK_INVALID);
    length = 0;
    log_first = 67100416;
    reject_disk = 1;
    boot_nvme("FASTBOOT_NVME_MEDIA", 0);
    assert(!length && strstr(console, "stage=backup"));
    reject_disk = 0;
    recovery_pending = 1;
    boot_nvme("FASTBOOT_RECOVERY_PENDING", 0);
    assert(!length && strstr(console, "Recovery pending"));
    recovery_pending = 0;
    boot_nvme(NULL, 1);
    for (unsigned i = 0; i < 10; i++) {
        receipt(saved.id, QcomMacosHealthAll);
        boot_nvme(NULL, 1);
        assert(strstr(console, "log4k=67100416") && strstr(console, "ack=1"));
    }
    /* A valid receipt from the original UFS offset must fail on a larger
     * namespace, even if its attempt and health mask match the ESP. */
    log_first = 31237888;
    receipt(saved.id, QcomMacosHealthAll);
    log_first = 67100416;
    boot_nvme(NULL, 2);
    assert(strstr(console, "ack=0"));
    boot_nvme(NULL, 3);
    boot_nvme("FASTBOOT_FAILSAFE", 0);
    receipt(saved.id, QcomMacosHealthAll);
    boot_nvme(NULL, 1);
    receipt(saved.id, QcomMacosHealthAll);
    log_first = 31237888;
    boot(NULL, 2); /* The UFS log must reject a receipt from the NVMe offset. */

    /* The loader must reserve room for both the selected namespace and attempt. */
    char input[STATIC_ARGS_LIMIT + 2];
    static const char tail[] = " native-ufs-root=1 q8b-apfs=1 log-display=1 q8b-usb=1 q8b-nvme=1";
    memset(input, 'x', sizeof(input));
    memcpy(input + STATIC_ARGS_LIMIT - (sizeof(tail) - 1), tail, sizeof(tail) - 1);
    input[STATIC_ARGS_LIMIT] = '\r';
    input[STATIC_ARGS_LIMIT + 1] = '\n';
    struct trial_inputs trial = {.args = input, .args_size = sizeof(input)};
    CHAR16 args[BOOT_ARGS_CAP];
    assert(load_boot_args(NULL, NULL, &trial, args) == STATIC_ARGS_LIMIT);
    boot_args(args, "FASTBOOT_COUNTER_ARGS", 0);
    assert(strstr(console, "args=990"));
    const unsigned limit = BOOT_ARGS_CAP - sizeof(" q8b-nsid=0x00000007 q8b-boot=0x0000000000000000");
    memcpy(input + limit - (sizeof(tail) - 1), tail, sizeof(tail) - 1);
    trial.args_size = limit;
    assert(load_boot_args(NULL, NULL, &trial, args) == limit);
    boot_args(args, NULL, 3);
    assert(!args[BOOT_ARGS_CAP - 1]);
    input[STATIC_ARGS_LIMIT] = '0';
    trial.args_size = sizeof input;
    assert(load_boot_args(NULL, NULL, &trial, args) > STATIC_ARGS_LIMIT);
    log_first = 31237888;
}

#define NATIVE "native-ufs-root=1 q8b-apfs=1 log-display=1 q8b-usb=1"
#define AUTO_LINE NATIVE " q8b-disk=auto"

static UINTN set_args(CHAR16 *args, const char *line) {
    size_t bytes = strlen(line);
    assert(bytes <= STATIC_ARGS_LIMIT);
    return copy_boot_args(args, (const UINT8 *)line, bytes, u"");
}

static void expect_handoff(const CHAR16 *args, const char *selected, int nvme, int resident) {
    size_t prefix = strlen(selected);
    for (size_t i = 0; i < prefix; ++i) assert(args[i] == (UINT8)selected[i]);
    expect_suffix(args, prefix, nvme, resident);
}

static void check_auto(int nvme) {
    static const struct { const char *line, *ufs, *nvme; } cases[] = {
        {AUTO_LINE, NATIVE, NATIVE " q8b-nvme=1"},
        {"q8b-disk=auto " NATIVE, NATIVE, "q8b-nvme=1 " NATIVE},
        {"-v  q8b-disk=auto  " NATIVE, "-v   " NATIVE, "-v  q8b-nvme=1  " NATIVE},
        {"other=q8b-disk=auto " AUTO_LINE " x=2", "other=q8b-disk=auto " NATIVE " x=2",
         "other=q8b-disk=auto " NATIVE " q8b-nvme=1 x=2"}
    };
    CHAR16 args[BOOT_ARGS_CAP];
    length = 0;
    auto_nvme = nvme;
    log_first = nvme ? 67100416 : 16768768;
    memset(log_block, 0, sizeof log_block);
    const char *rejected = nvme ? "FASTBOOT_NVME_MEDIA" : "FASTBOOT_STORAGE_MEDIA";
    reject_disk = 1;
    set_args(args, AUTO_LINE);
    boot_args(args, rejected, 0);
    assert(!length && !strcmp(prepare(args, 0, NULL), rejected));
    reject_disk = 0;
    recovery_pending = 1;
    for (int resident = 0; resident <= 1; ++resident) {
        assert(!strcmp(prepare(args, resident, NULL), "FASTBOOT_RECOVERY_PENDING"));
        assert(!length && strstr(console, "Recovery pending"));
    }
    recovery_pending = 0;
    if (!nvme) {
        const char *line = NATIVE " q8b-nvme=0";
        set_args(args, line);
        recovery_pending = 1;
        assert(!strcmp(prepare(args, 0, NULL), "FASTBOOT_RECOVERY_PENDING"));
        assert(!strcmp(prepare(args, 1, NULL), "FASTBOOT_RECOVERY_PENDING") && !length);
        recovery_pending = 0;
        no_log_buffer = 1;
        assert(!strcmp(prepare(args, 1, NULL), rejected) && !length);
        no_log_buffer = 0;
        boot_args(args, NULL, 1);
        expect_handoff(args, line, 0, 1);
        receipt(saved.id, QcomMacosHealthAll);
    }
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        set_args(args, cases[i].line);
        boot_args(args, NULL, 1);
        expect_handoff(args, nvme ? cases[i].nvme : cases[i].ufs, nvme, 1);
        receipt(saved.id, QcomMacosHealthAll);
    }
    /* Log failure alone is not an identity failure. A verified disk can
     * still boot up to the usual limit, without accepting the old receipt. */
    read_result = EFI_DEVICE_ERROR;
    set_args(args, AUTO_LINE);
    boot_args(args, NULL, 2);
    set_args(args, AUTO_LINE);
    boot_args(args, NULL, 3);
    set_args(args, AUTO_LINE);
    boot_args(args, "FASTBOOT_FAILSAFE", 0);
    read_result = EFI_SUCCESS;
    receipt(saved.id, QcomMacosHealthAll);
    set_args(args, AUTO_LINE);
    boot_args(args, NULL, 1);
    assert(strstr(log_text, "BootHealth: accepted"));

    /* FBBOOT.LZ4 is uncounted. The installed retry revalidates the
     * original line and never inherits a namespace or RTC twice. */
    const struct boot_attempt previous = saved;
    CHAR16 retry[BOOT_ARGS_CAP];
    UINTN size = set_args(args, AUTO_LINE);
    memcpy(retry, args, (size + 1) * sizeof(CHAR16));
    unsigned reads = log_reads;
    assert(!prepare(args, 0, NULL) && log_reads == reads + 1);
    assert(!memcmp(&saved, &previous, sizeof saved));
    const char *selected = nvme ? NATIVE " q8b-nvme=1" : NATIVE;
    expect_handoff(args, selected, nvme, 0);
    boot_args(retry, NULL, 2);
    assert(log_reads == reads + 2 && saved.id == previous.id + 1);
    expect_handoff(retry, selected, nvme, 1);
    clock_unavailable = 1;
    set_args(args, AUTO_LINE);
    boot_args(args, NULL, 3);
    expect_handoff(args, selected, nvme, 1);
    clock_unavailable = 0;
    receipt(saved.id, QcomMacosHealthAll);
    set_args(args, AUTO_LINE);
    error = FLUSH_ERROR;
    boot_args(args, "FASTBOOT_COUNTER_WRITE", 0);
    error = NONE;
    length = 0;
    log_first = 31237888;
}

static void check_rejected_args(void) {
    const char *invalid[] = {
        "q8b-disk", "q8b-disk=", "q8b-disk=aut", "q8b-disk=auto0", "q8b-disk=nvme",
        "q8b-disk=auto q8b-disk=auto", "q8b-disk=auto q8b-nvme=0", "q8b-nvme=1 q8b-disk=auto",
        "q8b-disk=auto q8b-nsid=0x07", "q8b-disk=auto q8b-rtc", "q8b-boot=1 q8b-disk=auto",
        "q8b-disk=auto q8b-ufs-lun=1", "q8b-nvme=0 q8b-ufs-lun=1",
        "q8b-disk=auto q8b-apfs=1", "q8b-disk=auto native-ufs-root=0", "data-persist=0 q8b-disk=auto",
        "q8b-disk=auto data-init-empty=1", "q8b-disk=auto q8b-ram=1", "q8b-disk=auto log-reserve=1024",
        "native-ufs-probe=1 q8b-disk=auto", "q8b-disk=auto native-ufs-coherent=1",
        "native-source-storage=0 q8b-disk=auto", "q8b-disk=auto storage-probe=1"
    };
    CHAR16 args[BOOT_ARGS_CAP];
    unsigned reads = log_reads;
    length = 0;
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        char line[256];
        snprintf(line, sizeof line, NATIVE " %s", invalid[i]);
        set_args(args, line);
        assert(!strcmp(prepare(args, 1, NULL), "FASTBOOT_COUNTER_ARGS"));
        assert(!strcmp(prepare(args, 0, NULL), "FASTBOOT_COUNTER_ARGS"));
    }
    set_args(args, "q8b-disk=auto native-ufs-root=1");
    assert(!strcmp(prepare(args, 1, NULL), "FASTBOOT_COUNTER_ARGS"));
    set_args(args, "q8b-apfs=1 q8b-disk=auto");
    assert(!strcmp(prepare(args, 1, NULL), "FASTBOOT_COUNTER_ARGS"));
    for (size_t i = 0; i < BOOT_ARGS_CAP; i++) args[i] = 'x';
    assert(!strcmp(prepare(args, 1, NULL), "FASTBOOT_COUNTER_ARGS"));
    assert(log_reads == reads && !length);
}

static void check_auto_line_limit(int nvme) {
    static const char suffix[] = " q8b-rtc=0x0000000000000000 q8b-boot=0x0000000000000000";
    size_t limit = BOOT_ARGS_CAP - sizeof(suffix) + strlen(" q8b-disk=auto");
    if (nvme) limit -= strlen(" q8b-nvme=1 q8b-nsid=0x00000000");
    CHAR16 args[BOOT_ARGS_CAP];
    char line[STATIC_ARGS_LIMIT + 1];
    auto_nvme = nvme;
    /* Removing one padding byte leaves exactly enough room for the RTC. */
    size_t padding = limit - strlen(AUTO_LINE);
    memset(line, 'x', padding);
    memcpy(line + padding, " " AUTO_LINE, sizeof(" " AUTO_LINE));
    for (int unavailable = 0; unavailable <= 1; ++unavailable) {
        clock_unavailable = unavailable;
        length = 0;
        set_args(args, line);
        boot_args(args, "FASTBOOT_COUNTER_ARGS", 0);
        assert(!length && !strstr(log_text, "Q8B RTC:"));
        set_args(args, line + 1);
        boot_args(args, NULL, 1);
        if (!unavailable) assert(args[BOOT_ARGS_CAP - 2] && !args[BOOT_ARGS_CAP - 1]);
    }
    clock_unavailable = 0;
}

static void check_line_limits(void) {
    check_auto_line_limit(1);
    check_auto_line_limit(0);

    /* A fixed UFS image may use the full static budget and omit the RTC. */
    CHAR16 args[BOOT_ARGS_CAP];
    char line[STATIC_ARGS_LIMIT + 4];
    length = 0;
    memset(line, 'x', sizeof line);
    memcpy(line + STATIC_ARGS_LIMIT - sizeof(NATIVE), " " NATIVE "\r\n", sizeof(NATIVE) + 3);
    struct trial_inputs installed = {0};
    file_args = line;
    assert(load_boot_args(&bs, &root, &installed, args) == STATIC_ARGS_LIMIT);
    boot_args(args, NULL, 1);
    line[STATIC_ARGS_LIMIT] = 'x';
    assert(load_boot_args(&bs, &root, &installed, args) > STATIC_ARGS_LIMIT && !args[0]);
    line[STATIC_ARGS_LIMIT + 2] = 'x';
    line[STATIC_ARGS_LIMIT + 3] = 0;
    assert(load_boot_args(&bs, &root, &installed, args) > STATIC_ARGS_LIMIT && !args[0]);
    file_args = AUTO_LINE;
    error = SHORT_READ;
    assert(load_boot_args(&bs, &root, &installed, args) > STATIC_ARGS_LIMIT && !args[0]);
    error = NONE;
    file_args = NULL;
    static char embedded[] = NATIVE "\0q8b-disk=auto";
    struct trial_inputs trial = {.args = embedded, .args_size = sizeof(embedded) - 1};
    assert(load_boot_args(NULL, NULL, &trial, args) > STATIC_ARGS_LIMIT && !args[0]);
}

static void check_legacy_and_recovery(void) {
    UINT8 path[80] = {1, 1, 6, 0, 0, 4};
    const HARDDRIVE_DEVICE_PATH hd = {
        .Header = {MEDIA_DEVICE_PATH, MEDIA_HARDDRIVE_DP, {42, 0}}, .PartitionNumber = 1,
        .PartitionStart = 2048, .PartitionSize = 458752, .Signature = {0x12, 0x34},
        .MBRType = 2, .SignatureType = SIGNATURE_TYPE_GUID
    };
    const EFI_DEVICE_PATH_PROTOCOL end = {END_DEVICE_PATH_TYPE, 0xff, {4, 0}};
    memcpy(path + 6, &hd, sizeof hd);
    memcpy(path + 6 + sizeof hd, &end, sizeof end);
    CHAR16 args[BOOT_ARGS_CAP];
    length = 0;
    file_args = "-v serial=3";
    set_args(args, file_args);
    assert(!prepare(args, 0, path) && !length); /* One-shot or USB boot */
    assert(!memcmp(args, u"-v serial=3", sizeof(u"-v serial=3")));
    assert(!strstr(log_text, "Q8B RTC:"));
    no_log_buffer = 1;
    assert(!prepare(args, 1, path) && saved.count == '1');
    set_args(args, AUTO_LINE);
    assert(!strcmp(prepare(args, 1, path), "FASTBOOT_STORAGE_MEDIA") && saved.count == '1');
    no_log_buffer = 0;
    length = 0;
    for (int i = 1; i <= 3; i++) {
        set_args(args, file_args);
        assert(!prepare(args, 1, path) && saved.count == '0' + i);
        assert(strstr(log_text, "BootHealth: log unavailable"));
        expect_handoff(args, file_args, 0, 1);
    }
    set_args(args, file_args);
    assert(!strcmp(prepare(args, 1, path), "FASTBOOT_FAILSAFE"));
    assert(recovery_disk(&bs, path, &root) == DISK_UFS);
    EFI_SYSTEM_TABLE system = {.BootServices = &bs};
    EFI_FILE_PROTOCOL *volume = &root;
    char log[1024];
    LOGBUF lb = {log, sizeof log, 0};
    enter_fastboot(&system, NULL, path, NULL, &volume, &lb, "FASTBOOT_FAILSAFE", 1);
    assert(usb_opens == 1 && tcp_opens == 1);

    file_args = AUTO_LINE;
    length = 0;
    set_args(args, file_args);
    assert(!strcmp(prepare(args, 1, path), "FASTBOOT_STORAGE_MEDIA") && !length);
    assert(recovery_disk(&bs, path, &root) == DISK_INVALID);
    const UINT8 ns[16] = {3, 0x17, 16, 0, 7};
    memcpy(path + 6, ns, sizeof ns);
    memcpy(path + 22, &hd, sizeof hd);
    memcpy(path + 22 + sizeof hd, &end, sizeof end);
    assert(!strcmp(prepare(args, 1, path), "FASTBOOT_NVME_MEDIA") && !length);
    assert(recovery_disk(&bs, path, &root) == DISK_NVME);
    volume = &root;
    enter_fastboot(&system, NULL, path, NULL, &volume, &lb, "FASTBOOT_NVME_MEDIA", 1);
    assert(usb_opens == 2 && tcp_opens == 1); /* No TCP fallback to raw auto args */
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL sfs = {.OpenVolume = reopen_volume};
    usb_assets = 1;
    usb_child.DeviceHandle = path;
    volume = &root;
    enter_fastboot(&system, NULL, path, &sfs, &volume, &lb, "FASTBOOT_FAILSAFE", 1);
    assert(usb_starts == 1 && !usb_unloads && tcp_opens == 1);
    usb_child.DeviceHandle = &sfs; /* Firmware loaded the child from another disk. */
    volume = &root;
    enter_fastboot(&system, NULL, path, &sfs, &volume, &lb, "FASTBOOT_KEY", 1);
    assert(usb_starts == 1 && usb_unloads == 1 && tcp_opens == 1);
    usb_assets = 0;
    set_args(args, "-v q8b-nvme=0");
    assert(!strcmp(prepare(args, 1, path), "FASTBOOT_NVME_MEDIA") && !length);
    path[10] = 0; /* A bad namespace must never become a UFS rescue. */
    assert(recovery_disk(&bs, path, &root) == DISK_INVALID);
    volume = &root;
    enter_fastboot(&system, NULL, path, NULL, &volume, &lb, "FASTBOOT_NVME_MEDIA", 1);
    assert(usb_opens == 4 && tcp_opens == 1);
    file_args = NULL;
}

static void check_failures(void) {
    for (enum fault f = SHORT_WRITE; f <= NO_ESP; ++f) {
        error = f;
        length = 0;
        boot(f == NO_ESP ? "FASTBOOT_COUNTER_READ" : "FASTBOOT_COUNTER_WRITE", 0);
    }
    error = NONE;
    length = sizeof saved - 1;
    boot("FASTBOOT_COUNTER_READ", 0);
    length = 1;
    saved.count = '2';
    boot(NULL, 3);
    saved.crc ^= 1;
    boot("FASTBOOT_COUNTER_READ", 0);
    assert(required_health(u"log=1") == QcomMacosHealthInit);
    assert(required_health(u"data-persist=2") == (QcomMacosHealthInit | QcomMacosHealthData));
    assert(!required_health(u"q8b-boot=0x1 log=1"));
    assert(!required_health(u"q8b-nsid=1 log=1"));
    assert(!required_health(u"q8b-rtc=1 log=1"));
    assert(qcom_macos_store_ready(2, 0, 0, 0, 0, 4430080, 26807808, 0));
    assert(qcom_macos_store_ready(3, 1, 1, 0, 0, 1, 1, 0));
    assert(!qcom_macos_store_ready(3, 1, 0, 0, 0, 1, 1, 0));
    assert(!qcom_macos_store_ready(2, 0, 0, 0, 1, 1, 1, 0));
    assert(!qcom_macos_store_ready(2, 0, 0, 0, 0, 1, 1, 1));
    for (unsigned state = 0; state < 8; ++state) {
        if (state != 2 && state != 3) assert(!qcom_macos_store_ready(state, 0, 1, 0, 0, 1, 1, 0));
    }
    receipt(19, QcomMacosHealthAll);
    struct qcom_macos_health_block record;
    memcpy(&record, log_block, sizeof record);
    assert(qcom_macos_health_matches(&record, 31237888, 19, QcomMacosHealthAll));
    assert(!qcom_macos_health_matches(&record, 31237889, 19, QcomMacosHealthAll));
    record.log.state = 5;
    record.crc = qcom_macos_health_crc(&record, sizeof record - 4);
    assert(!qcom_macos_health_matches(&record, 31237888, 19, QcomMacosHealthAll));
}

int main(void) {
    check_data_args();
    check_limits();
    check_failures();
    check_nvme();
    check_auto(0);
    check_auto(1);
    check_rejected_args();
    check_line_limits();
    check_legacy_and_recovery();
    puts("PASS: auto and legacy handoffs, health receipts, argument limits, USB retry and rescue routing");
    return 0;
}
