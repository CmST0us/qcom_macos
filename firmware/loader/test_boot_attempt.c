/* File-backed semantics in memory. Test the production counter and the same
 * sample/encode/validate functions used by XNU, including interrupted boots. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "boot_log_reader.h"

static unsigned char log_block[4096];
static EFI_STATUS read_result;
static EFI_STATUS fixture_log(EFI_BOOT_SERVICES *bs, EFI_HANDLE device, void *block, UINT64 *first) {
    if (device) return read_boot_log(bs, device, block, first);
    *first = 31237888;
    memcpy(block, log_block, sizeof log_block);
    return read_result;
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

static void boot(const char *expected, int count) {
    EFI_FILE_PROTOCOL root = {
        .Open = open_file, .GetInfo = file_info, .Read = read_file, .Write = write_file,
        .Flush = flush, .Close = close_file
    };
    EFI_BOOT_SERVICES bs = {.AllocatePool = allocate, .FreePool = release};
    char log[512];
    LOGBUF lb = {log, sizeof log, 0};
    CHAR16 args[BOOT_ARGS_CAP] = u"log=1 log-display=1 q8b-apfs=1 data-persist=2 log-reserve=32 q8b-usb=1";
    const char *reason = begin_auto_boot(&bs, NULL, &root, args, 42, &lb);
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
    assert(!required_health(args)); // no static or duplicate attempt
}

static void receipt(UINT64 id, unsigned required) {
    struct boot_log_header h = {
        .version = 5, .header_bytes = sizeof h, .boot_id = 41,
        .first_lba = 31237888, .window_blocks = 8192, .state = 2, .rounds = 8, .slots_written = 8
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
    puts("PASS: native APFS boot acknowledgements, stale/failed trials and persistent rescue");
    return 0;
}
