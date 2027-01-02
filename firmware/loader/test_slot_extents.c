// SPDX-License-Identifier: MIT
#include "slot_extents.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum {
    SECTOR = 512, BLOCK = 4096, FAT_SECTORS = 1024, FAT_START = 32,
    DATA = (FAT_START + 2 * FAT_SECTORS) * SECTOR,
    LIMIT = 2 + (QCOM_MACOS_SLOT_ESP_BYTES - DATA) / BLOCK,
    SLOT_CLUSTERS = QCOM_MACOS_SLOT_BYTES / BLOCK, EOC = 0x0fffffff,
    ROOT = 2, EFI = 3, Q8B = 4, BOOT = 5, EXTRA = 6,
    STATE0 = 8, STATE1 = 65536, SLOT0 = LIMIT - SLOT_CLUSTERS, SLOT1 = 4094
};

static struct qcom_macos_slot_extent_work work;
static struct qcom_macos_slot_extents out;

/* Only the reserved sectors, two FATs and five directory blocks exist. */
static struct medium {
    uint8_t metadata[DATA + 5 * BLOCK];
    unsigned reads, bytes, fail_at;
    int redirect_after_walk;
} disk;

static void put16(uint8_t *p, uint32_t n) {
    p[0] = n;
    p[1] = n >> 8;
}

static void put32(uint8_t *p, uint32_t n) {
    put16(p, n);
    put16(p + 2, n >> 16);
}

static uint32_t offset(uint32_t cluster) {
    return DATA + (cluster - 2) * BLOCK;
}

static uint8_t *entry(unsigned dir, unsigned pos) {
    assert(dir >= ROOT && dir <= EXTRA && pos < BLOCK / 32);
    return disk.metadata + offset(dir) + pos * 32;
}

static void record(uint8_t *e, const char *short_name, unsigned attr, uint32_t first, uint32_t bytes) {
    assert(strlen(short_name) == 11);
    memset(e, 0, 32);
    memcpy(e, short_name, 11);
    e[11] = attr;
    put16(e + 20, first >> 16);
    put16(e + 26, first);
    put32(e + 28, bytes);
}

static void link_fat(uint32_t cluster, uint32_t next) {
    for (unsigned i = 0; i < 2; ++i)
        put32(disk.metadata + (FAT_START + i * FAT_SECTORS) * SECTOR + cluster * 4, next);
}

static void directory(unsigned dir, unsigned parent) {
    link_fat(dir, EOC);
    record(entry(dir, 0), ".          ", 16, dir, 0);
    record(entry(dir, 1), "..         ", 16, parent, 0);
}

static void setup(void) {
    memset(&disk, 0, sizeof disk);
    uint8_t *boot = disk.metadata;
    put16(boot + 11, SECTOR);
    boot[13] = 8;
    put16(boot + 14, FAT_START);
    boot[16] = 2;
    boot[21] = 0xf8;
    put32(boot + 32, QCOM_MACOS_SLOT_ESP_BYTES / SECTOR);
    put32(boot + 36, FAT_SECTORS);
    put32(boot + 44, ROOT);
    put16(boot + 48, 1);
    put16(boot + 50, 6);
    memcpy(boot + 82, "FAT32   ", 8);
    put16(boot + 510, 0xaa55);
    memcpy(boot + 6 * SECTOR, boot, SECTOR);
    link_fat(0, 0x0ffffff8);
    link_fat(1, 0xffffffff);
    link_fat(ROOT, EOC);
    record(entry(ROOT, 0), "Q8BESP     ", 8, 0, 0);
    record(entry(ROOT, 1), "EFI        ", 16, EFI, 0);
    directory(EFI, 0);
    record(entry(EFI, 2), "Q8B        ", 16, Q8B, 0);
    record(entry(EFI, 3), "BOOT       ", 16, BOOT, 0);
    directory(BOOT, EFI);
    record(entry(BOOT, 2), "BOOTAA64EFI", 32, 7, BLOCK + 1);
    link_fat(7, 57000);
    link_fat(57000, EOC);
    directory(Q8B, EFI);
    record(entry(Q8B, 2), "SLOT0   BIN", 32, SLOT0, QCOM_MACOS_SLOT_BYTES);
    record(entry(Q8B, 3), "STATE1  BIN", 32, STATE1, BLOCK);
    record(entry(Q8B, 4), "STATE0  BIN", 32, STATE0, BLOCK);
    record(entry(Q8B, 5), "SLOT1   BIN", 32, SLOT1, QCOM_MACOS_SLOT_BYTES);
    link_fat(STATE0, EOC);
    link_fat(STATE1, 0x0ffffff8);
    for (unsigned i = 0; i < SLOT_CLUSTERS; ++i) {
        link_fat(SLOT0 + i, i + 1 == SLOT_CLUSTERS ? EOC : SLOT0 + i + 1);
        link_fat(SLOT1 + i, i + 1 == SLOT_CLUSTERS ? EOC : SLOT1 + i + 1);
    }
}

static int read_sectors(void *ctx, uint32_t sector, uint32_t count, void *buffer) {
    struct medium *m = ctx;
    assert(sector % 8 == 0 && (count == 8 || count == 32));
    assert(sector <= QCOM_MACOS_SLOT_ESP_BYTES / SECTOR - count);
    ++m->reads;
    assert(m->reads <= 321);
    m->bytes += count * SECTOR;
    if (m->reads == m->fail_at) return -1;
    if ((sector + count) * SECTOR > sizeof m->metadata) return 0;
    memcpy(buffer, m->metadata + sector * SECTOR, count * SECTOR);
    if (m->redirect_after_walk && m->reads > 2 &&
        (sector == FAT_START || sector == FAT_START + FAT_SECTORS))
        put32((uint8_t *)buffer + 7 * 4, SLOT1 + 321);
    return 1;
}

static void probe(int success) {
    disk.reads = disk.bytes = 0;
    memset(&out, 0xff, sizeof out);
    assert(qcom_macos_slot_extents_probe(read_sectors, &disk, QCOM_MACOS_SLOT_ESP_BYTES, &work, &out) == success);
    if (success) {
        assert(out.state[0] == offset(STATE0) && out.state[1] == offset(STATE1));
        assert(out.payload[0] == offset(SLOT0) && out.payload[1] == offset(SLOT1));
        assert(out.payload[0] + QCOM_MACOS_SLOT_BYTES == QCOM_MACOS_SLOT_ESP_BYTES);
        assert(disk.reads < 80 && disk.bytes < 1200 * 1024);
    } else {
        assert(!out.state[0] && !out.state[1] && !out.payload[0] && !out.payload[1]);
    }
}

static void inputs_and_io(void) {
    setup();
    memset(&work, 0xa5, sizeof work);
    probe(1);
    unsigned reads = disk.reads;
    for (disk.fail_at = 1; disk.fail_at <= reads; ++disk.fail_at) {
        probe(0);
        assert(disk.reads == disk.fail_at);
    }
    disk.fail_at = 0;
    probe(1);
    disk.reads = 0;
    assert(!qcom_macos_slot_extents_probe(NULL, &disk, QCOM_MACOS_SLOT_ESP_BYTES, &work, &out));
    assert(!qcom_macos_slot_extents_probe(read_sectors, &disk, QCOM_MACOS_SLOT_ESP_BYTES, NULL, &out));
    assert(!qcom_macos_slot_extents_probe(read_sectors, &disk, QCOM_MACOS_SLOT_ESP_BYTES, &work, NULL));
    assert(!qcom_macos_slot_extents_probe(read_sectors, &disk, QCOM_MACOS_SLOT_ESP_BYTES - BLOCK, &work, &out));
    assert(!qcom_macos_slot_extents_probe(read_sectors, &disk, QCOM_MACOS_SLOT_ESP_BYTES + BLOCK, &work, &out));
    assert(!qcom_macos_slot_extents_probe(read_sectors, &disk, UINT64_MAX, &work, &out));
    assert(!disk.reads);
}

static void geometry(void) {
    setup();
    const unsigned fields[] = {11, 13, 14, 16, 17, 19, 21, 22, 32, 36, 40, 42, 44, 48, 50, 82, 510};
    for (unsigned i = 0; i < sizeof fields / sizeof fields[0]; ++i) {
        unsigned pos = fields[i];
        disk.metadata[pos] ^= 0x80;
        disk.metadata[6 * SECTOR + pos] ^= 0x80;
        probe(0);
        disk.metadata[pos] ^= 0x80;
        disk.metadata[6 * SECTOR + pos] ^= 0x80;
    }
    disk.metadata[6 * SECTOR + 36] ^= 1;
    probe(0);
    setup();
    disk.metadata[(FAT_START + FAT_SECTORS) * SECTOR + SLOT0 * 4] ^= 1;
    probe(0);
    setup();
    disk.metadata[DATA - 1] ^= 0x80;
    probe(0);
}

static void bad_record(unsigned dir, unsigned pos, const char *name, unsigned attr,
                       uint32_t first, uint32_t bytes) {
    setup();
    record(entry(dir, pos), name, attr, first, bytes);
    probe(0);
}

static void ownership(void) {
    const struct { uint32_t cluster, next; } faults[] = {
        {0, 0}, {1, 0}, {ROOT, ROOT}, {EFI, LIMIT}, {Q8B, EFI}, {BOOT, Q8B},
        {STATE0, STATE1}, {STATE1, 0}, {STATE1, 0x0ffffff7}, {SLOT0, EOC},
        {SLOT1 + 1, SLOT1}, {SLOT0 + 12345, SLOT0 + 12347}, {SLOT1 + 32768, 0},
        {SLOT1 + SLOT_CLUSTERS - 1, STATE0}, {LIMIT - 1, LIMIT},
        {9, SLOT1 + 128}, {9, STATE1}, {9, EOC}, {LIMIT, SLOT0},
        {7, STATE1}, {57000, 7}
    };
    for (unsigned i = 0; i < sizeof faults / sizeof faults[0]; ++i) {
        setup();
        link_fat(faults[i].cluster, faults[i].next);
        probe(0);
    }
    setup();
    disk.redirect_after_walk = 1;
    probe(0);
    bad_record(Q8B, 4, "STATE0  BIN", 32, STATE1, BLOCK);
    bad_record(Q8B, 3, "STATE1  BIN", 32, LIMIT, BLOCK);
    bad_record(Q8B, 3, "STATE1  BIN", 32, STATE1, BLOCK - 1);
    bad_record(Q8B, 3, "STATE1  BIN", 33, STATE1, BLOCK);
    bad_record(Q8B, 2, "SLOT0   BIN", 32, SLOT1, QCOM_MACOS_SLOT_BYTES);
    bad_record(Q8B, 2, "SLOT0   BIN", 32, SLOT0 + 1, QCOM_MACOS_SLOT_BYTES);
    bad_record(Q8B, 2, "SLOT0   BIN", 32, UINT32_MAX, QCOM_MACOS_SLOT_BYTES);
    bad_record(Q8B, 5, "SLOT1   BIN", 32, SLOT1, QCOM_MACOS_SLOT_BYTES + 1);
    bad_record(Q8B, 5, "SLOT1   BIN", 16, SLOT1, 0);
    bad_record(BOOT, 3, "OTHER   BIN", 32, STATE1, 1);
    bad_record(BOOT, 3, "OTHER   BIN", 32, SLOT0 + SLOT_CLUSTERS - 2, 2 * BLOCK);
    bad_record(BOOT, 3, "EMPTY   BIN", 32, STATE1, 0);
    bad_record(BOOT, 3, "BIG     BIN", 32, 9, UINT32_MAX);
    bad_record(BOOT, 1, "..         ", 16, STATE0, 0);
    bad_record(EFI, 4, "COPY       ", 16, Q8B, 0);
}

/* Insert a VFAT chain immediately before an existing short entry. */
static void long_name(unsigned dir, unsigned pos, const char *text) {
    unsigned n = (unsigned)strlen(text), count = (n + 12) / 13;
    assert(n && n <= 255 && pos + count < BLOCK / 32);
    uint8_t *start = entry(dir, pos);
    uint8_t *short_entry = entry(dir, pos + count);
    memmove(short_entry, start, BLOCK - 32 * (pos + count));
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; ++i)
        sum = (sum & 1 ? 128 : 0) + (sum >> 1) + short_entry[i];
    for (unsigned part = 1; part <= count; ++part) {
        uint8_t *e = short_entry - 32 * part;
        memset(e, 0, 32);
        e[0] = part | (part == count ? 0x40 : 0);
        e[11] = 15;
        e[13] = sum;
        for (unsigned i = 0; i < 13; ++i) {
            unsigned index = 13 * (part - 1) + i;
            unsigned at = i < 5 ? 1 + i * 2 : i < 11 ? 14 + (i - 5) * 2 : 28 + (i - 11) * 2;
            put16(e + at, index <= n ? (uint8_t)text[index] : 0xffff);
        }
    }
}

static void name_checks(void) {
    bad_record(ROOT, 2, "efi        ", 32, 0, 0);
    bad_record(EFI, 4, "q8b        ", 32, 0, 0);
    bad_record(Q8B, 6, "state0  bin", 32, 0, 0);
    bad_record(Q8B, 6, "SLOT1   BIN", 32, 0, 0);
    bad_record(Q8B, 7, "LATE    BIN", 32, 0, 0);
    bad_record(Q8B, 2, "ABSENT  BIN", 32, SLOT0, QCOM_MACOS_SLOT_BYTES);
    const struct { unsigned dir, pos; const char *name; } protected[] = {
        {ROOT, 1, "efi"}, {EFI, 2, "Q8B"}, {Q8B, 2, "slot0.bin"}, {Q8B, 4, "other.bin"},
        {BOOT, 2, "EFI"}, {BOOT, 2, "q8b"}, {BOOT, 2, "State0.Bin"}, {BOOT, 2, "SLOT1.BIN"},
        {BOOT, 2, "STATE1.BIN."}, {BOOT, 2, "SLOT0.BIN "}, {BOOT, 2, " STATE0.BIN"},
        {BOOT, 2, "a/b"}, {BOOT, 2, "a\\b"}
    };
    for (unsigned i = 0; i < sizeof protected / sizeof protected[0]; ++i) {
        setup();
        long_name(protected[i].dir, protected[i].pos, protected[i].name);
        probe(0);
    }
    setup();
    char longest[256];
    memset(longest, 'x', sizeof longest - 1);
    longest[255] = 0;
    long_name(BOOT, 2, longest);
    probe(1);
    /* An extra UTF-16 character would exceed the 255-unit VFAT limit. */
    put16(entry(BOOT, 2) + 20, 'y');
    probe(0);
    setup();
    long_name(BOOT, 2, "A + B [1].txt");
    probe(1);
    put16(entry(BOOT, 2) + 1, 0x6062);
    put16(entry(BOOT, 2) + 3, 0x590d);
    probe(1);
    put16(entry(BOOT, 2) + 1, 0xd83d);
    probe(0);
    put16(entry(BOOT, 2) + 3, 0xdcc1);
    probe(1);
    put16(entry(BOOT, 2) + 1, 'A');
    probe(0);
    setup();
    long_name(BOOT, 2, "xTATE0.BIN");
    put16(entry(BOOT, 2) + 1, 0x017f);
    probe(0);
    setup();
    record(entry(Q8B, 6), "Q8BSTARTEFI", 32, 0, 0);
    long_name(Q8B, 6, "Q8BStart.efi");
    record(entry(Q8B, 8), "AUTO_B~1FLA", 33, 0, 0);
    long_name(Q8B, 8, "AUTO_BOOT.FLAG");
    record(entry(Q8B, 11), "USBCPI~1GZ ", 32, 0, 0);
    long_name(Q8B, 11, "usb.cpio.gz");
    probe(1);
    const unsigned invalid[] = {0, 3, 5, 12, 13, 26, 32, 32 + 13};
    for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
        uint8_t *byte = entry(Q8B, 8) + invalid[i];
        *byte ^= 1;
        probe(0);
        *byte ^= 1;
    }
    record(entry(Q8B, 13), "ANOTHER BIN", 32, 0, 0);
    long_name(Q8B, 13, "USB.CPIO.GZ");
    probe(0);
    setup();
    record(entry(Q8B, 6), "OTHER   BIN", 32, 0, 0);
    long_name(Q8B, 6, "NVME-LICENSE.TXT");
    /* The two LFN fragments span a directory cluster boundary. */
    memcpy(entry(Q8B, 127), entry(Q8B, 6), 32);
    memcpy(entry(EXTRA, 0), entry(Q8B, 7), 64);
    for (unsigned i = 6; i < 127; ++i) entry(Q8B, i)[0] = 0xe5;
    link_fat(Q8B, EXTRA);
    link_fat(EXTRA, EOC);
    probe(1);
    record(entry(EXTRA, 2), "sLoT0   bIn", 32, 0, 0);
    probe(0);
}

static int image_read(void *ctx, uint32_t sector, uint32_t count, void *buffer) {
    FILE *image = ctx;
    return !fseek(image, (long)sector * SECTOR, SEEK_SET) &&
           fread(buffer, SECTOR, count, image) == count;
}

/* Optional integration with scripts/lib/boot_slot_media.py's mtools ESP. */
static void check_image(const char *path) {
    FILE *image = fopen(path, "rb");
    assert(image && !fseek(image, 0, SEEK_END));
    assert(qcom_macos_slot_extents_probe(image_read, image, ftell(image), &work, &out));
    assert(!fclose(image));
    assert(out.payload[0] == 1081344 && out.payload[1] == 202407936);
    assert(out.state[0] == 403734528 && out.state[1] == 403738624);
    puts("mtools ESP: all four offsets match boot_slot_media");
}

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 2);
    inputs_and_io();
    geometry();
    ownership();
    name_checks();
    if (argc == 2) check_image(argv[1]);
    puts("slot extents: PASS");
    return 0;
}
