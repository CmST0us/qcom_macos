#include "boot_image.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "test_boot_image line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

enum { PAGE = 2048, SEGMENT = 32, SECTION = SEGMENT + 72, THREAD = SECTION + 80,
       CODE = THREAD + 288, KERNEL_SIZE = CODE + 8 };

static void put32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) p[i] = (uint8_t)(value >> (8 * i));
}

static void make_kernel(uint8_t *p) {
    memset(p, 0, KERNEL_SIZE);
    put32(p, 0xfeedfacf);
    put32(p + 4, 0x0100000c);
    put32(p + 8, 0xc0000002); /* arm64e with capability bits */
    put32(p + 12, 2);
    put32(p + 16, 2);
    put32(p + 20, CODE - 32);
    put32(p + SEGMENT, 0x19);
    put32(p + SEGMENT + 4, 72 + 80);
    put32(p + SEGMENT + 24, 0x4000);
    put32(p + SEGMENT + 32, 0x4000);
    put32(p + SEGMENT + 48, KERNEL_SIZE);
    put32(p + SEGMENT + 60, 5);
    put32(p + SEGMENT + 64, 1);
    put32(p + SECTION + 32, 0x4000 + CODE);
    put32(p + SECTION + 40, 8);
    put32(p + SECTION + 48, CODE);
    put32(p + THREAD, 5);
    put32(p + THREAD + 4, 288);
    put32(p + THREAD + 8, 6);
    put32(p + THREAD + 12, 68);
    put32(p + THREAD + 272, 0x4000 + CODE);
    put32(p + CODE, 0x14000000);
}

static void boot_header(uint8_t *p, uint32_t version, uint32_t size) {
    memcpy(p, "ANDROID!", 8);
    put32(p + 8, size);
    put32(p + 40, version);
    if (version <= 2) {
        /* Fastboot 33.0.2 initializes addresses even for absent payloads. */
        put32(p + 12, 0x10008000);
        put32(p + 20, 0x11000000);
        put32(p + 28, 0x10f00000);
        put32(p + 32, 0x10000100);
        put32(p + 36, PAGE);
        put32(p + 1652, version == 2 ? 0x11100000 : 0x01100000);
        if (version) put32(p + 1644, version == 1 ? 1648 : 1660);
    } else {
        put32(p + 20, 1580);
    }
}

static void accept(const uint8_t *data, size_t length, size_t offset, size_t size) {
    char error[64] = "stale";
    const uint8_t *kernel = NULL;
    size_t bytes = 0;
    if (fb_boot_image(data, length, &kernel, &bytes, error, sizeof(error))) {
        fprintf(stderr, "unexpected rejection (%zu bytes): %s\n", length, error);
        exit(1);
    }
    CHECK(kernel == data + offset && bytes == size && !error[0]);
}

static void reject(const uint8_t *data, size_t length) {
    char error[64] = "";
    const uint8_t *kernel = data;
    size_t size = length;
    CHECK(fb_boot_image(data, length, &kernel, &size, error, sizeof(error)) != 0);
    CHECK(!kernel && !size && error[0] && memchr(error, 0, sizeof(error)));
}

static void test_macho(void) {
    uint8_t raw[KERNEL_SIZE];
    make_kernel(raw);
    accept(raw, sizeof(raw), 0, sizeof(raw));
    put32(raw + 8, 0); /* plain arm64 */
    accept(raw, sizeof(raw), 0, sizeof(raw));
    for (size_t i = 0; i < sizeof(raw); ++i) reject(raw, i);
    static const struct { size_t offset; uint32_t value; } invalid[] = {
        {0, 0}, {4, 0x01000007}, {8, 3}, {12, 6}, {12, 12},
        {16, 1}, {20, UINT32_MAX}, {SEGMENT + 4, 0}, {SEGMENT + 4, 73},
        {SEGMENT + 32, KERNEL_SIZE - 1}, {SEGMENT + 44, UINT32_MAX},
        {SEGMENT + 48, KERNEL_SIZE + 1}, {SEGMENT + 60, 1},
        {SEGMENT + 64, UINT32_MAX}, {SECTION + 48, CODE + 1},
        {THREAD + 4, 296}, {THREAD + 272, 0x4000 + KERNEL_SIZE},
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        make_kernel(raw);
        put32(raw + invalid[i].offset, invalid[i].value);
        reject(raw, sizeof(raw));
    }
    const uint8_t *kernel;
    size_t size;
    char tiny[3] = "XX";
    CHECK(fb_boot_image(NULL, 0, &kernel, &size, tiny, 1) != 0);
    CHECK(!tiny[0] && tiny[1] == 'X');
    CHECK(fb_boot_image(raw, 0, NULL, NULL, NULL, 0) != 0);
}

static void test_android(void) {
    uint8_t buffer[8192 + 2];
    uint8_t *image = buffer + 1; /* deliberately unaligned */
    for (uint32_t version = 0; version <= 4; ++version) {
        size_t page = version < 3 ? PAGE : 4096;
        memset(buffer, 0, sizeof(buffer));
        boot_header(image, version, KERNEL_SIZE);
        make_kernel(image + page);
        accept(image, page + KERNEL_SIZE, page, KERNEL_SIZE);
        accept(image, 2 * page, page, KERNEL_SIZE);
        reject(image, 43);
        reject(image, page - 1);
        reject(image, page + KERNEL_SIZE - 1);
        reject(image, 2 * page - 1);
        reject(image, 2 * page + 1);
        image[2 * page - 1] = 1;
        reject(image, 2 * page);
        image[2 * page - 1] = 0;
        if (version == 4) {
            put32(image + 20, 1584);
            accept(image, 2 * page, page, KERNEL_SIZE);
        }
        put32(image + (version < 3 ? 16 : 12), 1);
        reject(image, 2 * page);
    }
    static const struct { uint32_t version, offset, value; } invalid[] = {
        {0, 8, 0}, {0, 8, UINT32_MAX}, {0, 8, KERNEL_SIZE - 1}, {0, 24, 1},
        {0, 36, 0}, {0, 36, 3072}, {0, 40, 5}, {1, 1632, 1}, {2, 1644, 1648},
        {2, 1648, 1}, {3, 20, 1584}, {3, 24, 1}, {4, 1580, 1},
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        size_t page = invalid[i].version < 3 ? PAGE : 4096;
        memset(buffer, 0, sizeof(buffer));
        boot_header(image, invalid[i].version, KERNEL_SIZE);
        make_kernel(image + page);
        put32(image + invalid[i].offset, invalid[i].value);
        reject(image, 2 * page);
    }
}

static void test_file(const char *path) {
    FILE *file = fopen(path, "rb");
    CHECK(file && fseek(file, 0, SEEK_END) == 0);
    long end = ftell(file);
    CHECK(end > 0 && (uint64_t)end <= UINT32_MAX && (uint64_t)end <= SIZE_MAX - 2 * PAGE);
    size_t size = (size_t)end;
    size_t length = PAGE + size + (PAGE - size % PAGE) % PAGE;
    uint8_t *image = calloc(1, length);
    CHECK(image && fseek(file, 0, SEEK_SET) == 0);
    CHECK(fread(image + PAGE, 1, size, file) == size);
    CHECK(fclose(file) == 0);
    accept(image + PAGE, size, 0, size);
    boot_header(image, 0, (uint32_t)size);
    accept(image, length, PAGE, size);
    reject(image, PAGE + size - 1);
    printf("[test_boot_image] raw %zu bytes, Fastboot v0 %zu bytes\n", size, length);
    free(image);
}

int main(int argc, char **argv) {
    test_macho();
    test_android();
    if (argc > 1) test_file(argv[1]);
    puts("[test_boot_image] PASS");
    return 0;
}
