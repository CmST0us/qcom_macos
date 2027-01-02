#include "nvme_plan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "test_nvme_plan line %d: %s\n", __LINE__, #expr); \
        exit(1); \
    } \
} while (0)

enum { MIB = 1 << 20, PAGE = 4096, ROOT_PARTS = 2099, EFI_PARTS = 64, RAW = ROOT_PARTS + 3 };

static struct nvme_plan_header header;
static struct nvme_part parts[NVME_PART_MAX + 1]; /* Also build a complete oversized plan. */

static int valid(void) {
    return nvme_plan_valid(&header, parts, header.sector_size, header.sector_count);
}

static void append(uint64_t lba, uint32_t size, uint32_t op) {
    CHECK(header.count < sizeof(parts) / sizeof(parts[0]));
    parts[header.count++] = (struct nvme_part){.lba = lba, .size = size, .op = op};
}

/* Use the native GPT lengths and image offsets independently of the validator.
 * log_page is the expected NvmeLayout.log_first in 4 KiB pages. */
static void build_records(uint32_t mode, uint32_t sector, uint64_t sectors, uint64_t log_page,
                          uint32_t raw_count, int onboard) {
    header = (struct nvme_plan_header){
        .magic = {'Q', '8', 'B', 'N', 'V', 'I', '0', '1'},
        .mode = mode, .sector_size = sector, .sector_count = sectors
    };
    const uint32_t scale = PAGE / sector;
    const uint32_t backup_sectors = 1 + 16384 / sector;
    const uint64_t backup = sectors - backup_sectors;
    if (mode != 1) {
        append(0, (backup_sectors + 1) * sector, 2);
        append(backup, backup_sectors * sector, 2);
    }
    for (uint32_t i = 0; i < ROOT_PARTS; ++i) {
        uint64_t offset = (513ull + 8ull * i) * MIB;
        append(offset / sector, i == ROOT_PARTS - 1 ? 4 * MIB : 8 * MIB, mode != 1 ? 2 : 3 + i % 2);
    }
    if (mode == 1 && onboard) {
        append(4430079 * scale, PAGE, 4);
    } else if (mode == 1) {
        append(65536 / sector, PAGE, 4);
        append(log_page * scale, PAGE, 4);
        append(4430080 * scale, PAGE, 4);
        for (uint32_t i = 0; i < raw_count; ++i) {
            if (i == raw_count - 1) append((log_page - 1) * scale, PAGE, 3);
            else append((4430081 + 2 * i) * scale, 2 * PAGE, 3 + i % 2);
        }
        append(4430080 * scale, PAGE, 3);
    }
    header.commit = header.count;
    for (uint32_t i = 0; i < EFI_PARTS; ++i)
        append((1 + 8 * i) * (MIB / sector), 8 * MIB, 3 + i % 2);
    if (mode == 1) {
        append(backup, backup_sectors * sector, 3);
        append(0, (backup_sectors + 1) * sector, 3);
    }
}

static void build(uint32_t mode, uint32_t sector, uint64_t sectors, uint64_t log_page,
                  uint32_t raw_count) {
    build_records(mode, sector, sectors, log_page, raw_count, 0);
}

#define REJECT_PART(index, field, value) do { \
    struct nvme_part saved = parts[index]; \
    parts[index].field = (value); \
    CHECK(valid() == 0); \
    parts[index] = saved; \
} while (0)

static void reject_swap(uint32_t a, uint32_t b) {
    struct nvme_part saved = parts[a];
    parts[a] = parts[b];
    parts[b] = saved;
    CHECK(valid() == 0);
    parts[b] = parts[a];
    parts[a] = saved;
}

/* Keep a well-formed header and EFI index after removing a required record. */
static void reject_omission(uint32_t index) {
    struct nvme_part saved = parts[index];
    size_t bytes = (header.count - index - 1) * sizeof(saved);
    memmove(parts + index, parts + index + 1, bytes);
    --header.count;
    --header.commit;
    CHECK(!valid());
    ++header.commit;
    ++header.count;
    memmove(parts + index + 1, parts + index, bytes);
    parts[index] = saved;
}

static void test_common(void) {
    const struct nvme_plan_header original = header;
    const uint32_t root = header.mode == 2 ? 2 : 0;
    const uint32_t efi = header.commit;
    CHECK(valid() == 1);
    CHECK(!nvme_plan_valid(NULL, parts, header.sector_size, header.sector_count));
    CHECK(!nvme_plan_valid(&header, NULL, header.sector_size, header.sector_count));
    CHECK(!nvme_plan_valid(&header, parts, header.sector_size, header.sector_count + 1));
    CHECK(!nvme_plan_valid(&header, parts, header.sector_size == 512 ? 4096 : 512, header.sector_count));
    for (size_t i = 0; i < sizeof(header.magic); ++i) {
        header.magic[i] ^= 1;
        CHECK(!valid());
        header = original;
    }
    header.mode = 0;
    CHECK(!valid());
    header.mode = 3;
    CHECK(!valid());
    header.mode = 4;
    CHECK(!valid());
    header = original;
    header.count = 0;
    CHECK(!valid());
    header.count = original.count - 1;
    CHECK(!valid());
    header.count = original.count + 1;
    CHECK(!valid());
    header = original;
    header.commit = efi - 1;
    CHECK(!valid());
    header.commit = efi + 1;
    CHECK(!valid());
    header.commit = UINT32_MAX;
    CHECK(!valid());
    header.commit = 0;
    header.count = original.count - efi;
    CHECK(!valid());
    header = original;

    REJECT_PART(root, lba, parts[root].lba + 1);
    REJECT_PART(root + 1, size, 4 * MIB);
    REJECT_PART(root + ROOT_PARTS - 1, size, 8 * MIB); /* Would consume the guard. */
    REJECT_PART(root + ROOT_PARTS - 1, size, 4 * MIB - PAGE);
    reject_swap(root + 1, root + 2);
    reject_omission(root + 1);
    REJECT_PART(efi, op, 2);
    REJECT_PART(efi + 1, op, 5);
    REJECT_PART(efi + 7, lba, parts[efi + 6].lba);
    REJECT_PART(efi + EFI_PARTS - 1, size, 8 * MIB - PAGE);
    reject_swap(efi, efi + 1);
}

static void test_install(uint32_t sector, uint64_t sectors, uint64_t log_page) {
    const uint32_t scale = PAGE / sector;
    build(1, sector, sectors, log_page, 3);
    test_common();
    const uint32_t nxsb = header.commit - 1;
    const uint32_t backup = header.count - 2;
    const uint64_t data = parts[nxsb].lba;
    const uint64_t log = log_page * scale;
    REJECT_PART(0, op, 2);
    REJECT_PART(ROOT_PARTS - 1, op, 1);
    reject_swap(ROOT_PARTS, ROOT_PARTS + 1);
    for (uint32_t i = ROOT_PARTS; i < RAW; ++i) {
        reject_omission(i);
        REJECT_PART(i, op, 3);
        REJECT_PART(i, lba, parts[i].lba + scale);
        REJECT_PART(i, size, PAGE * 2);
    }
    REJECT_PART(RAW, lba, data);
    REJECT_PART(RAW, op, 2);
    REJECT_PART(RAW, size, 0);
    REJECT_PART(RAW, size, PAGE - 512);
    REJECT_PART(RAW + 1, lba, data + 2 * scale); /* Partial overlap. */
    if (sector == 512) REJECT_PART(RAW + 1, lba, parts[RAW + 1].lba + 1);
    REJECT_PART(RAW + 1, size, NVME_CHUNK + PAGE);
    reject_swap(RAW, RAW + 1);
    REJECT_PART(RAW + 2, lba, log);
    REJECT_PART(RAW + 2, lba, UINT64_MAX - (scale - 1));
    REJECT_PART(RAW + 2, size, 2 * PAGE);
    reject_omission(nxsb);
    REJECT_PART(nxsb, lba, data + scale);
    REJECT_PART(nxsb, op, 4);
    REJECT_PART(nxsb, size, 2 * PAGE);
    reject_swap(nxsb, RAW + 2);
    REJECT_PART(backup, op, 4);
    REJECT_PART(backup, lba, parts[backup].lba - 1);
    REJECT_PART(backup, size, parts[backup].size - sector);
    REJECT_PART(backup + 1, op, 4);
    REJECT_PART(backup + 1, size, parts[backup + 1].size - sector);
    reject_swap(backup, backup + 1);
    if (log > UINT32_MAX) {
        REJECT_PART(ROOT_PARTS + 1, lba, (uint32_t)log);
        REJECT_PART(backup, lba, (uint32_t)parts[backup].lba);
    }
    parts[RAW + 1].size = NVME_CHUNK;
    CHECK(valid());
    build(1, sector, sectors, log_page, 1); /* Leading sparse hole. */
    CHECK(valid());
    build(1, sector, sectors, log_page, 0);
    CHECK(!valid());
}

static void test_update(uint32_t sector, uint64_t sectors) {
    build(2, sector, sectors, 0, 0);
    test_common();
    CHECK(header.commit == 2101 && header.count == 2165);
    reject_swap(0, 1);
    reject_omission(1);
    REJECT_PART(0, size, parts[0].size - sector);
    REJECT_PART(1, size, parts[1].size + sector);
    REJECT_PART(1, lba, parts[1].lba - 1);
    REJECT_PART(0, op, 3);
    REJECT_PART(1, op, 4);
    REJECT_PART(2, op, 3);
    REJECT_PART(header.commit - 1, op, 4);
    REJECT_PART(header.commit, lba, 4430080 * (PAGE / sector));
    ++header.commit;
    ++header.count;
    CHECK(!valid());
}

static void test_limits(uint32_t sector) {
    const uint64_t minimum = 17339ull * MIB / sector;
    const uint64_t maximum = UINT64_MAX / sector;
    build(1, sector, minimum, 4430336, 1);
    CHECK(valid());
    build(2, sector, minimum - 1, 0, 0);
    CHECK(!valid());
    build(1, sector, maximum, 4503599627361792ull, 1);
    CHECK(valid());
    build(2, sector, maximum + 1, 0, 0);
    CHECK(!valid());
    header.sector_count = 0;
    CHECK(!valid());
    const uint32_t fixed = ROOT_PARTS + 4 + EFI_PARTS + 2;
    build(1, sector, 512110190592ull / sector, 125018368, NVME_PART_MAX - fixed);
    CHECK(header.count == 8192 && valid());
    build(1, sector, 512110190592ull / sector, 125018368, NVME_PART_MAX + 1 - fixed);
    CHECK(header.count == 8193 && !valid());
}

static void test_v2(uint32_t medium, uint32_t sector, uint64_t sectors) {
    const uint32_t scale = PAGE / sector;
    CHECK(NVME_PLAN_RESET == 4);
    for (uint32_t mode = 1; mode <= 4; ++mode) {
        build_records(mode, sector, sectors, 0, 0, 1);
        struct nvme_plan_header_v2 h = {
            .magic = {'Q', '8', 'B', 'I', 'N', 'S', '0', '2'},
            .mode = mode, .count = header.count, .commit = header.commit,
            .sector_size = sector, .sector_count = sectors, .medium = medium, .layout_version = 3
        };
        const uint32_t size = 72 + h.count * 48;
        CHECK(nvme_plan_length(size, sizeof(h), h.count));
        CHECK(!nvme_plan_length(size - 8, sizeof(h), h.count));
        CHECK(!nvme_plan_length(size + 1, sizeof(h), h.count));
        CHECK(!nvme_plan_length(size, sizeof(h), UINT32_MAX));
        CHECK(nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        CHECK(!nvme_plan_v2_valid(&h, parts, 3 - medium, sector, sectors));
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors + 1));
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector == PAGE ? 512 : PAGE, sectors));
        h.magic[7] = '1';
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        h.magic[7] = '2';
        h.layout_version = 2;
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        h.layout_version = 3;
        h.mode = 5;
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        h.mode = mode;
        --h.commit;
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        ++h.commit;
        --h.count;
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        ++h.count;
        const uint64_t first_efi = parts[h.commit].lba;
        parts[h.commit].lba = 4430080 * scale;
        CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        parts[h.commit].lba = first_efi;
        CHECK(nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        if (mode == 1) {
            CHECK(h.commit == 2100 && h.count == 2166 && !valid());
            h.mode = NVME_PLAN_RESET;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
            h.mode = mode;
            const struct nvme_part transaction = parts[ROOT_PARTS];
            parts[ROOT_PARTS].lba += scale;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
            parts[ROOT_PARTS] = transaction;
            parts[ROOT_PARTS].op = 3;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
            parts[ROOT_PARTS] = transaction;
            parts[ROOT_PARTS].size = 2 * PAGE;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
            parts[ROOT_PARTS] = transaction;
            --parts[h.count - 2].lba;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
            build(1, sector, sectors, sectors / scale / 256 * 256 - 8448, 1);
            h.count = header.count;
            h.commit = header.commit;
            CHECK(valid() && !nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        } else {
            CHECK(h.commit == 2101 && h.count == 2165);
            for (uint32_t i = 0; i < 3; ++i) {
                parts[i].op = 3;
                CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
                parts[i].op = 2;
            }
            parts[h.commit - 1].op = 4;
            CHECK(!nvme_plan_v2_valid(&h, parts, medium, sector, sectors));
        }
    }
}

int main(void) {
    build(2, 1024, 512110190592ull / 1024, 0, 0);
    CHECK(!valid());
    header.sector_size = 0;
    CHECK(!valid());
    const uint32_t sizes[] = {512, 4096};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        uint32_t sector = sizes[i];
        test_install(sector, 512110190592ull / sector, 125018368); /* Q8B SN530 */
        test_update(sector, 512110190592ull / sector);
        test_install(sector, 4000787030016ull / sector, 976745984); /* 4 TB */
        test_update(sector, 4000787030016ull / sector);
        test_limits(sector);
        test_v2(2, sector, 4000787030016ull / sector);
    }
    test_v2(1, PAGE, 16777219);
    test_v2(1, PAGE, UINT64_C(1) << 32);
    struct nvme_plan_header_v2 h = {
        .magic = {'Q', '8', 'B', 'I', 'N', 'S', '0', '2'},
        .mode = 2, .count = 2165, .commit = 2101,
        .sector_size = 512, .sector_count = 134217728, .medium = 1, .layout_version = 3
    };
    build(2, h.sector_size, h.sector_count, 0, 0);
    CHECK(!nvme_plan_v2_valid(&h, parts, 1, h.sector_size, h.sector_count));
    h.sector_size = PAGE;
    h.sector_count = (UINT64_C(1) << 32) + 1;
    build(2, h.sector_size, h.sector_count, 0, 0);
    CHECK(!nvme_plan_v2_valid(&h, parts, 1, h.sector_size, h.sector_count));
    puts("J3 V1 and storage V2: install, update, repair, reset and native LBA limits passed");
    return 0;
}
