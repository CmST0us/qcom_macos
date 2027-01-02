/* Run under Linux in a new, empty working directory. */
#ifndef QCOM_MACOS_BOOT_FIXTURE
#error "Use the file-backed test ESP and variables"
#endif

#include "usb/usb.h"
#include "boot_payload.h"
#include "lz4.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#define ENTRY EFIVARS "/Boot000A-8be4df61-93ca-11d2-aa0d-00e098032b8c"
#define NEXT EFIVARS "/BootNext-8be4df61-93ca-11d2-aa0d-00e098032b8c"
#define STANDALONE ESP_MOUNT "/EFI/Q8B/AUTO_BOOT.FLAG"
#define COUNTER ESP_MOUNT "/EFI/Q8B/BOOT_FAIL.CNT"
#define REQUEST ESP_MOUNT "/EFI/Q8B/FBBOOT.LZ4"
#define TMP ESP_MOUNT "/EFI/Q8B/FBBOOT.TMP"

static void write_bytes(const char *path, const void *data, size_t length) {
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(data, 1, length, file) == length);
    assert(!fclose(file));
}

static void *read_bytes(const char *path, size_t *length) {
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long end = ftell(file);
    assert(end > 0 && !fseek(file, 0, SEEK_SET));
    *length = end;
    void *buffer = malloc(*length);
    assert(buffer && fread(buffer, 1, *length, file) == *length);
    assert(!fclose(file));
    return buffer;
}

static void report(void *ctx, const char *line) {
    (void)ctx;
    puts(line);
}

static int prepare(const uint8_t *data, size_t size) {
    char err[128] = {0};
    int rc = prepare_boot(NULL, data, size, report, NULL, err, sizeof(err));
    if (rc) fprintf(stderr, "rejected: %s\n", err);
    return rc;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    size_t size;
    uint8_t *kernel = read_bytes(argv[1], &size);
    assert(!mkdir(ESP_MOUNT, 0700) && !mkdir(ESP_MOUNT "/EFI", 0700));
    assert(!mkdir(ESP_MOUNT "/EFI/Q8B", 0700) && !mkdir(EFIVARS, 0700));
    assert(prepare(kernel, 8) < 0 && prepare(kernel, size) < 0);
    assert(access(REQUEST, F_OK) && access(NEXT, F_OK));

    /* UEFI load option captured from the dual-boot Q8B. */
    static const uint8_t entry[] = {
        7,0,0,0, 1,0,0,0, 94,0, 'Q',0,'8',0,'B',0,'S',0,'t',0,'a',0,'r',0,'t',0,0,0,
        4,1,42,0, 1,0,0,0, 0,1,0,0,0,0,0,0, 0,0,1,0,0,0,0,0,
        0xc3,0x1c,0xa2,0xb8,0x53,0xff,0xf4,0x4a,0xad,0xb3,0x67,0x24,0x15,0xb8,0xdb,0xda,
        2,2,4,4,48,0, '\\',0,'E',0,'F',0,'I',0,'\\',0,'Q',0,'8',0,'B',0,'\\',0,
        'Q',0,'8',0,'B',0,'S',0,'t',0,'a',0,'r',0,'t',0,'.',0,'e',0,'f',0,'i',0,0,0, 127,255,4,0
    };
    write_bytes(ENTRY, entry, sizeof(entry) - 1);
    assert(prepare(kernel, size) < 0);
    write_bytes(ENTRY, entry, sizeof(entry));
    assert(!strcmp(boot_route(), "boot=BootNext-000A"));
    write_bytes(COUNTER, "3", 1);
    assert(clear_bootfail() < 0 && !access(COUNTER, F_OK));
    write_bytes(NEXT, "busy", 4);
    assert(prepare(kernel, size) < 0 && access(REQUEST, F_OK));
    size_t length;
    uint8_t *next = read_bytes(NEXT, &length);
    assert(length == 4 && !memcmp(next, "busy", 4));
    free(next);
    assert(!unlink(NEXT));
    write_bytes(TMP, "interrupted", 11);
    assert(!prepare(kernel, size) && access(TMP, F_OK));
    next = read_bytes(NEXT, &length);
    assert(length == 6 && !memcmp(next, "\x07\0\0\0\x0a\0", 6));
    free(next);
    assert(!unlink(NEXT) && prepare(kernel, size) < 0);
    assert(!unlink(REQUEST) && !unlink(ENTRY));

    write_bytes(STANDALONE, "1", 1);
    assert(!strcmp(boot_route(), "boot=standalone"));
    assert(!clear_bootfail() && access(COUNTER, F_OK));
    assert(!clear_bootfail() && !access(STANDALONE, F_OK));
    assert(!prepare(kernel, size) && access(NEXT, F_OK));
    struct fb_payload *p = read_bytes(REQUEST, &length);
    assert(fb_payload_valid(p, length) && !fb_payload_valid(p, length - 1));
    assert(p->kernel_size == size && p->kernel_crc32 == crc32_z(0, kernel, size));
    uint8_t *decoded = malloc(size);
    assert(decoded && LZ4_decompress_safe((char *)p->packed, (char *)decoded,
                                         p->packed_size, size) == (int)size);
    assert(!memcmp(decoded, kernel, size));
    free(decoded);
    free(kernel);
    free(p);
    puts("[test_usb_boot] PASS dual boot, standalone, interrupted staging, exact LZ4 round trip");
    return 0;
}
