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
static int reject_disk;
static EFI_STATUS fixture_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, void *block, UINT64 *first,
                              struct boot_log_media *media) {
    if (device) return read_boot_log(bs, device, block, first, media);
    if (media->nvme) {
        media->nvme_path = 1;
        media->nsid = 7;
        media->block_size = 512;
        media->last_lba = (log_first + 33 * 256) * 8;
        media->stage = reject_disk ? "backup" : "log";
        if (reject_disk) return EFI_UNSUPPORTED;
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
#include "q8b_start.c"
#undef memcpy
#undef memset
#undef memmove
#undef read_boot_log

enum fault { NONE, SHORT_WRITE, SHORT_READ, FLUSH_ERROR, CORRUPT, NO_ESP };
static enum fault error;
static struct boot_attempt saved;
static UINTN length;

static EFI_STATUS allocate(EFI_MEMORY_TYPE type, UINTN size, void **buf) {
    assert(type == EfiLoaderData);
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
    info->FileSize = length;
    info->Attribute = 0;
    return EFI_SUCCESS;
}

static EFI_STATUS read_file(EFI_FILE_PROTOCOL *file, UINTN *size, void *buffer) {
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
    assert(root && !attrs && boot_log_equal(path, counter_path, sizeof counter_path));
    if (error == NO_ESP) return EFI_DEVICE_ERROR;
    if (!length && !(mode & EFI_FILE_MODE_CREATE)) return EFI_NOT_FOUND;
    *out = root;
    return EFI_SUCCESS;
}

static char console[192];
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
    *time = (EFI_TIME){.Year = 2026, .Month = 12, .Day = 31, .TimeZone = EFI_UNSPECIFIED_TIMEZONE};
    return EFI_SUCCESS;
}

static void boot_args(CHAR16 *args, const char *expected, int count) {
    EFI_FILE_PROTOCOL root = {
        .Open = open_file, .GetInfo = file_info, .Read = read_file, .Write = write_file,
        .Flush = flush, .Close = close_file
    };
    EFI_BOOT_SERVICES bs = {.AllocatePool = allocate, .FreePool = release};
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL out = {.OutputString = output_string};
    EFI_RUNTIME_SERVICES rt = {.GetTime = test_time};
    EFI_SYSTEM_TABLE system = {.BootServices = &bs, .ConOut = &out, .RuntimeServices = &rt};
    size_t original = 0;
    while (original < BOOT_ARGS_CAP && args[original]) ++original;
    char log[512];
    LOGBUF lb = {log, sizeof log, 0};
    console[0] = 0;
    const char *reason = begin_auto_boot(&bs, NULL, &root, args, test_counter, &lb, &system);
    log[lb.len] = 0;
    if (console[0]) assert(strstr(log, console));
    if (expected) {
        assert(reason && !strcmp(reason, expected));
        return;
    }
    assert(!reason && saved.count == '0' + count && saved.required == Q8BHealthAll);
    assert(native_apfs(args));
    char actual[BOOT_ARGS_CAP], suffix[64];
    unsigned i = 0;
    do { actual[i] = (char)args[i]; } while (args[i++]);
    snprintf(suffix, sizeof suffix, " q8b-boot=0x%016llx", (unsigned long long)saved.id);
    assert(strstr(actual, suffix));
    assert((strstr(actual, " q8b-nsid=0x00000007 q8b-boot=") != NULL) == (nvme_boot_mode(args) == 1));
    const int sampled = nvme_boot_mode(args) == 1 && original + RTC_ARG_LENGTH + 48 < BOOT_ARGS_CAP;
    assert((strstr(actual, " q8b-rtc=0x6b359b000000000e q8b-nsid=") != NULL) == sampled);
    assert((strstr(log, "Q8B RTC: utc=1798675200 counter=14 zone=2047") != NULL) == sampled);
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
    struct q8b_health health = {.attempt = id, .required = required};
    for (unsigned i = 1; i <= 2; ++i)
        q8b_health_sample(&health, i, required, 2, 107, 108);
    q8b_health_sample(&health, 3, required & ~Q8BHealthUsb, 2, 107, 108);
    q8b_health_sample(&health, 4, required, 2, 107, 108);
    q8b_health_sample(&health, 5, required, 2, 109, 110);
    q8b_health_sample(&health, 6, required, 2, 109, 110);
    if (required == Q8BHealthAll) assert(!health.ready_round);
    q8b_health_sample(&health, 7, required, 2, 109, 110);
    q8b_health_sample(&health, 8, Q8BHealthData, 2, 0, 0); // orderly UI exit
    assert(health.ready_round);
    q8b_health_encode(log_block, &h, &health);
    q8b_health_sample(&health, 9, 0, 7, 0, 0);
    if (required & Q8BHealthData) assert(!health.ready_round);
}

static void check_limits(void) {
    for (unsigned i = 0; i < 11; ++i) {
        boot(NULL, 1);
        receipt(saved.id, Q8BHealthAll);
    }
    boot(NULL, 1);
    boot(NULL, 2); // stale receipt, same counter ticks
    boot(NULL, 3);
    boot("FASTBOOT_FAILSAFE", 0);
    boot("FASTBOOT_FAILSAFE", 0);
    assert(saved.count == '3');
    receipt(saved.id, Q8BHealthAll);
    boot(NULL, 1); // healthy third attempt beats the threshold
    receipt(saved.id, Q8BHealthAll);
    struct q8b_health_block fresh;
    memcpy(&fresh, log_block, sizeof fresh);
    fresh.data_state = 3; // A legacy initialization receipt cannot acknowledge native APFS.
    fresh.crc = q8b_health_crc(&fresh, sizeof fresh - sizeof fresh.crc);
    memcpy(log_block, &fresh, sizeof fresh);
    boot(NULL, 2);
    receipt(saved.id, Q8BHealthAll);
    boot(NULL, 1);
    receipt(0, Q8BHealthAll);
    boot(NULL, 2); // RAM or USB boot
    receipt(saved.id, Q8BHealthInit);
    boot(NULL, 3); // weaker policy
    receipt(saved.id, Q8BHealthAll);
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
    assert(required_health(args) == (Q8BHealthInit | Q8BHealthData));
    assert(required_health(u"q8b-apfs=1") == (Q8BHealthInit | Q8BHealthData));
    assert(required_health(u"q8b-apfs=10 other=q8b-apfs=1") == Q8BHealthInit);
    assert(!native_apfs(u"q8b-ram=1 data-persist=0"));
    assert(!native_apfs(u"data-init-empty=1 data-persist=2"));
    assert(!copy_boot_args(args, NULL, 0, u"-v"));
    assert(!memcmp(args, u"-v", sizeof(u"-v")) && !native_apfs(args));
}

static void check_nvme(void) {
    assert(nvme_boot_mode(u"other=q8b-nvme=1 q8b-nvme-extra=1") == 0);
    assert(nvme_boot_mode(u"q8b-nvme=0") == 0);
    assert(nvme_boot_mode(u"native-ufs-root=1 q8b-apfs=1 q8b-nvme=10") < 0);
    assert(nvme_boot_mode(u"q8b-nvme=0 q8b-nvme=1 native-ufs-root=1 q8b-apfs=1") < 0);
    assert(nvme_boot_mode(u"q8b-nvme=1 native-ufs-root=1 q8b-apfs=1 q8b-apfs=0") < 0);
    assert(nvme_boot_mode(u"q8b-nvme=1 q8b-apfs=1") < 0);
    assert(nvme_boot_mode(u"native-ufs-root=1 q8b-nvme=1") < 0);
    length = 0;
    log_first = 67100416;
    reject_disk = 1;
    boot_nvme("FASTBOOT_NVME_MEDIA", 0);
    assert(!length && strstr(console, "stage=backup"));
    reject_disk = 0;
    boot_nvme(NULL, 1);
    for (unsigned i = 0; i < 10; i++) {
        receipt(saved.id, Q8BHealthAll);
        boot_nvme(NULL, 1);
        assert(strstr(console, "log4k=67100416") && strstr(console, "ack=1"));
    }
    /* A valid receipt from the fixed UFS offset must fail on a larger
     * namespace, even if its attempt and health mask match the ESP. */
    log_first = 31237888;
    receipt(saved.id, Q8BHealthAll);
    log_first = 67100416;
    boot_nvme(NULL, 2);
    assert(strstr(console, "ack=0"));
    boot_nvme(NULL, 3);
    boot_nvme("FASTBOOT_FAILSAFE", 0);
    receipt(saved.id, Q8BHealthAll);
    boot_nvme(NULL, 1);
    receipt(saved.id, Q8BHealthAll);
    boot(NULL, 2); /* A UFS boot must keep its fixed APFS offset check. */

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
    assert(required_health(u"log=1") == Q8BHealthInit);
    assert(required_health(u"data-persist=2") == (Q8BHealthInit | Q8BHealthData));
    assert(!required_health(u"q8b-boot=0x1 log=1"));
    assert(!required_health(u"q8b-nsid=1 log=1"));
    assert(!required_health(u"q8b-rtc=1 log=1"));
    assert(q8b_store_ready(2, 0, 0, 0, 0, 4430080, 26807808, 0));
    assert(q8b_store_ready(3, 1, 1, 0, 0, 1, 1, 0));
    assert(!q8b_store_ready(3, 1, 0, 0, 0, 1, 1, 0));
    assert(!q8b_store_ready(2, 0, 0, 0, 1, 1, 1, 0));
    assert(!q8b_store_ready(2, 0, 0, 0, 0, 1, 1, 1));
    for (unsigned state = 0; state < 8; ++state) {
        if (state != 2 && state != 3) assert(!q8b_store_ready(state, 0, 1, 0, 0, 1, 1, 0));
    }
    receipt(19, Q8BHealthAll);
    struct q8b_health_block record;
    memcpy(&record, log_block, sizeof record);
    assert(q8b_health_matches(&record, 31237888, 19, Q8BHealthAll));
    assert(!q8b_health_matches(&record, 31237889, 19, Q8BHealthAll));
    record.log.state = 5;
    record.crc = q8b_health_crc(&record, sizeof record - 4);
    assert(!q8b_health_matches(&record, 31237888, 19, Q8BHealthAll));
}

int main(void) {
    check_data_args();
    check_limits();
    check_failures();
    check_nvme();
    puts("PASS: NVMe and UFS APFS boot acknowledgements, argument limits, stale/failed trials and rescue");
    return 0;
}
