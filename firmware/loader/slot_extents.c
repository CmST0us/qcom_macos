// SPDX-License-Identifier: MIT
#include "slot_extents.h"

enum {
    SECTOR = 512, CLUSTER_SECTORS = 8, CLUSTER_BYTES = SECTOR * CLUSTER_SECTORS,
    RESERVED = 32, FAT_SECTORS = 1024, DATA_SECTOR = RESERVED + 2 * FAT_SECTORS,
    SECTORS = QCOM_MACOS_SLOT_ESP_BYTES / SECTOR,
    CLUSTER_LIMIT = 2 + (SECTORS - DATA_SECTOR) / CLUSTER_SECTORS,
    FAT_WINDOW = 32, WINDOW_ENTRIES = FAT_WINDOW * SECTOR / 4,
    FAT_MASK = 0x0fffffff, EOC = 0x0ffffff8,
    DIRECTORY = 0x10, LABEL = 0x08, READ_ONLY = 0x01,
    MAX_DIRS = 128, WALK_READS = 256
};

_Static_assert((unsigned)QCOM_MACOS_SLOT_PAGE_BYTES == CLUSTER_BYTES, "one cluster per state page");
_Static_assert(QCOM_MACOS_SLOT_PAYLOAD_BYTES % CLUSTER_BYTES == 0, "whole payload clusters");
_Static_assert(DATA_SECTOR % CLUSTER_SECTORS == 0, "aligned data area");
_Static_assert(sizeof(((struct qcom_macos_slot_extent_work *)0)->fat) == FAT_WINDOW * SECTOR,
               "FAT read window");
_Static_assert(sizeof(((struct qcom_macos_slot_extent_work *)0)->claimed) * 8 >= CLUSTER_LIMIT,
               "one bit per data cluster");

struct directory {
    uint32_t first, parent;
};

struct scan {
    qcom_macos_slot_read_sectors read;
    void *ctx;
    struct qcom_macos_slot_extent_work *work;
    uint32_t cached_sector, reads_left;
    struct directory dirs[MAX_DIRS];
    unsigned dir_count;
    uint32_t efi, q8b;
    uint32_t first[4];
};

static const uint16_t names[4][11] = {u"STATE0.BIN", u"STATE1.BIN", u"SLOT0.BIN", u"SLOT1.BIN"};

static uint32_t le16(const uint8_t *p) {
    return p[0] | (uint32_t)p[1] << 8;
}

static uint32_t le32(const uint8_t *p) {
    return le16(p) | le16(p + 2) << 16;
}

static int equal(const void *left, const void *right, unsigned bytes) {
    const uint8_t *a = left, *b = right;
    for (unsigned i = 0; i < bytes; ++i)
        if (a[i] != b[i]) return 0;
    return 1;
}

static int valid_cluster(uint32_t cluster) {
    return cluster >= 2 && cluster < CLUSTER_LIMIT;
}

static uint32_t sector_of(uint32_t cluster) {
    return DATA_SECTOR + (cluster - 2) * CLUSTER_SECTORS;
}

static int boot_sector(struct scan *s) {
    uint8_t *boot = s->work->buffer;
    if (s->read(s->ctx, 0, CLUSTER_SECTORS, boot) != 1 ||
        le16(boot + 11) != SECTOR || boot[13] != CLUSTER_SECTORS ||
        le16(boot + 14) != RESERVED || boot[16] != 2 || le16(boot + 17) ||
        le16(boot + 19) || boot[21] != 0xf8 || le16(boot + 22) ||
        le32(boot + 32) != SECTORS || le32(boot + 36) != FAT_SECTORS ||
        le16(boot + 40) || le16(boot + 42) || !valid_cluster(le32(boot + 44)) ||
        le16(boot + 48) != 1 || le16(boot + 50) != 6 ||
        !equal(boot + 82, "FAT32   ", 8) || le16(boot + 510) != 0xaa55 ||
        !equal(boot, boot + 6 * SECTOR, SECTOR)) return 0;
    s->dirs[0].first = le32(boot + 44);
    s->dir_count = 1;
    return 1;
}

/* Bound random I/O even on a corrupt tree. Only directories and non-slot
 * chains use this cache. Both full tables are checked in order afterwards. */
static int walk_read(struct scan *s, uint32_t sector, uint32_t count, void *buffer) {
    if (!s->reads_left) return 0;
    --s->reads_left;
    return s->read(s->ctx, sector, count, buffer) == 1;
}

static int claim(struct scan *s, uint32_t cluster, uint32_t *next) {
    if (!valid_cluster(cluster)) return 0;
    uint8_t *bits = &s->work->claimed[cluster / 8];
    uint8_t mask = 1u << (cluster % 8);
    if (*bits & mask) return 0;
    *bits |= mask;
    uint32_t sector = RESERVED + cluster / WINDOW_ENTRIES * FAT_WINDOW;
    if (s->cached_sector != sector) {
        if (!walk_read(s, sector, FAT_WINDOW, s->work->fat)) return 0;
        s->cached_sector = sector;
    }
    *next = le32(s->work->fat + 4 * (cluster % WINDOW_ENTRIES)) & FAT_MASK;
    return valid_cluster(*next) || *next >= EOC;
}

static int ordinary_file(struct scan *s, uint32_t cluster, uint32_t bytes) {
    if (!bytes) return !cluster;
    uint32_t count = (bytes - 1) / CLUSTER_BYTES + 1;
    if (count > CLUSTER_LIMIT - 2) return 0;
    while (count--)
        if (!claim(s, cluster, &cluster)) return 0;
    return cluster >= EOC;
}

/* mtools emits long names for rescue files. Keep the UTF-16 long name
 * and the displayed 8.3 alias in the same per-directory namespace. */
struct directory_names {
    unsigned used, remaining, length;
    uint8_t checksum;
    uint16_t text[255];
};

static uint16_t folded_char(uint32_t c, int long_name) {
    if (c < 0x20 || c == 0x7f || c >= 0xfffe || (!long_name && c > 0x7e)) return 0;
    /* Fold the release's ASCII and Latin-1 names. Treat dotless i and
     * long s as possible aliases of I and S in the protected names. */
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    if ((c >= 0xe0 && c <= 0xf6) || (c >= 0xf8 && c <= 0xfe)) return c - 0x20;
    if (c == 0x131) return 'I';
    if (c == 0x17f) return 'S';
    const char *forbidden = long_name ? "\"*/:<>?\\|" : "\"*/:<>?\\| +,.;=[]";
    for (; *forbidden; ++forbidden)
        if (c == (uint8_t)*forbidden) return 0;
    return c;
}

static int protected_name(const uint16_t *name, unsigned n) {
    if (n == 3) return equal(name, u"EFI", 6) || equal(name, u"Q8B", 6);
    return n >= 8 && equal(name + n - 4, u".BIN", 8) &&
           (equal(name, u"STATE", 10) || equal(name, u"SLOT", 8));
}

static int valid_long_name(const struct directory_names *list) {
    if (list->text[0] == ' ' || protected_name(list->text, list->length)) return 0;
    for (unsigned i = 0; i < list->length; ++i) {
        uint16_t c = list->text[i];
        if (c < 0xd800 || c > 0xdfff) continue;
        if (c >= 0xdc00 || i + 1 == list->length) return 0;
        uint16_t low = list->text[++i];
        if (low < 0xdc00 || low > 0xdfff) return 0;
    }
    return 1;
}

static int long_part(struct directory_names *list, const uint8_t *e) {
    static const uint8_t offsets[] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    unsigned ordinal = e[0] & ~0x40u;
    int last = e[0] & 0x40;
    if (!ordinal || ordinal > 20 || e[12] || le16(e + 26)) return 0;
    if (last) {
        if (list->length) return 0;
        list->remaining = ordinal;
        list->checksum = e[13];
    }
    if (ordinal != list->remaining || e[13] != list->checksum) return 0;
    --list->remaining;
    unsigned start = list->remaining * 13;
    int ended = 0;
    for (unsigned i = 0; i < 13; ++i) {
        uint32_t c = le16(e + offsets[i]);
        if (ended) {
            if (c != 0xffff) return 0;
        } else if (!c) {
            if (!last || !i) return 0;
            ended = 1;
        } else {
            uint16_t folded = folded_char(c, 1);
            if (!folded || start + i >= sizeof list->text / sizeof list->text[0]) return 0;
            list->text[start + i] = folded;
            if (last) list->length = start + i + 1;
        }
    }
    return list->length && list->text[list->length - 1] != '.' &&
           list->text[list->length - 1] != ' ';
}

/* The first 4 KiB hold the current directory cluster. Pack length-prefixed
 * aliases into the rest, retaining earlier clusters until the directory ends. */
static int remember(struct scan *s, struct directory_names *list, const uint16_t *name, unsigned n) {
    uint8_t *buf = s->work->buffer;
    unsigned bytes = n * sizeof *name;
    if (list->used + bytes + 1 > sizeof s->work->buffer) return 0;
    for (unsigned i = CLUSTER_BYTES; i < list->used; i += buf[i] * sizeof *name + 1)
        if (buf[i] == n && equal(buf + i + 1, name, bytes)) return 0;
    buf[list->used++] = n;
    __builtin_memcpy(buf + list->used, name, bytes);
    list->used += bytes;
    return 1;
}

static int entry_name(struct scan *s, struct directory_names *list, const uint8_t *entry,
                      uint16_t name[13]) {
    if (list->remaining || entry[0] == ' ' || (entry[12] & ~0x18)) return 0;
    unsigned n = 0;
    uint8_t checksum = 0;
    for (unsigned i = 0; i < 11; ++i) {
        uint8_t c = entry[i];
        checksum = ((checksum >> 1) | (checksum << 7)) + c;
        if (c == ' ') continue;
        if (i && i != 8 && entry[i - 1] == ' ') return 0;
        if (i == 8) name[n++] = '.';
        uint16_t folded = folded_char(c, 0);
        if (!folded) return 0;
        name[n++] = folded;
    }
    if (!remember(s, list, name, n)) return 0;
    if (list->length) {
        /* Even an identical LFN on a critical short entry is ambiguous. */
        if (list->checksum != checksum || protected_name(name, n) || !valid_long_name(list)) return 0;
        if ((list->length != n || !equal(list->text, name, n * sizeof *name)) &&
            !remember(s, list, list->text, list->length)) return 0;
        list->length = 0;
    }
    return 1;
}

static int add_entry(struct scan *s, uint32_t dir, const uint16_t *name, unsigned attr,
                     uint32_t first, uint32_t bytes) {
    if (dir == s->dirs[0].first && equal(name, u"EFI", sizeof u"EFI")) {
        if (!(attr & DIRECTORY)) return 0;
        s->efi = first;
    } else if (dir == s->efi && equal(name, u"Q8B", sizeof u"Q8B")) {
        if (!(attr & DIRECTORY)) return 0;
        s->q8b = first;
    } else if (dir == s->q8b) {
        for (unsigned i = 0; i < 4; ++i) {
            if (!equal(name, names[i], sizeof names[i])) continue;
            uint32_t size = i < 2 ? QCOM_MACOS_SLOT_PAGE_BYTES : QCOM_MACOS_SLOT_PAYLOAD_BYTES;
            if ((attr & (DIRECTORY | READ_ONLY)) || bytes != size || !valid_cluster(first) ||
                size / CLUSTER_BYTES > CLUSTER_LIMIT - first) return 0;
            s->first[i] = first;
            return 1;
        }
    }
    if (!(attr & DIRECTORY)) return ordinary_file(s, first, bytes);
    if (bytes || !valid_cluster(first) || s->dir_count == MAX_DIRS) return 0;
    s->dirs[s->dir_count++] = (struct directory){first, dir == s->dirs[0].first ? 0 : dir};
    return 1;
}

static int directory(struct scan *s, const struct directory *dir) {
    uint8_t *block = s->work->buffer;
    struct directory_names list = {.used = CLUSTER_BYTES};
    uint32_t cluster = dir->first;
    int ended = 0, label = 0;
    do {
        uint32_t next;
        if (!claim(s, cluster, &next) ||
            !walk_read(s, sector_of(cluster), CLUSTER_SECTORS, block)) return 0;
        for (unsigned pos = 0; pos < CLUSTER_BYTES; pos += 32) {
            const uint8_t *e = block + pos;
            if (!e[0]) ended = 1;
            if (!e[0] || e[0] == 0xe5) {
                if (list.length) return 0;
                continue;
            }
            if (ended) return 0;
            unsigned attr = e[11];
            if (attr == 0x0f) {
                if (!long_part(&list, e)) return 0;
                continue;
            }
            uint32_t first = le16(e + 20) << 16 | le16(e + 26), bytes = le32(e + 28);
            if (attr & 0xc0) return 0;
            if (attr & LABEL) {
                if (list.length || attr != LABEL || dir != &s->dirs[0] || label || first || bytes)
                    return 0;
                label = 1;
                continue;
            }
            if (e[0] == '.') {
                if (list.length || dir == &s->dirs[0] || cluster != dir->first || attr != DIRECTORY || bytes)
                    return 0;
                if (!pos && equal(e, ".          ", 11) && first == dir->first) continue;
                if (pos == 32 && equal(e, "..         ", 11) && first == dir->parent) continue;
                return 0;
            }
            uint16_t name[13] = {0};
            if (!entry_name(s, &list, e, name) ||
                !add_entry(s, dir->first, name, attr, first, bytes)) return 0;
        }
        cluster = next;
    } while (cluster < EOC);
    return !list.length;
}

/* Each cluster has exactly one owner if allocated, none if free. This
 * also excludes orphan predecessors linking into the middle of a slot. */
static int allocation(const struct scan *s, uint32_t cluster, uint32_t next) {
    int owned = (s->work->claimed[cluster / 8] >> (cluster % 8)) & 1;
    for (unsigned i = 0; i < 4; ++i) {
        uint32_t count = i < 2 ? 1 : QCOM_MACOS_SLOT_PAYLOAD_BYTES / CLUSTER_BYTES;
        uint32_t end = s->first[i] + count;
        if (cluster < s->first[i] || cluster >= end) {
            /* Check incoming edges against the mirrored snapshot itself. */
            if (next >= s->first[i] && next < end) return 0;
            continue;
        }
        if (owned || (cluster + 1 == end ? next < EOC : next != cluster + 1)) return 0;
        owned = 1;
    }
    return owned == (next != 0);
}

static int verify_fats(struct scan *s) {
    uint8_t *fat = s->work->fat, *mirror = s->work->buffer;
    for (uint32_t offset = 0; offset < FAT_SECTORS; offset += FAT_WINDOW) {
        uint32_t sector = RESERVED + offset;
        if (s->read(s->ctx, sector, FAT_WINDOW, fat) != 1 ||
            s->read(s->ctx, sector + FAT_SECTORS, FAT_WINDOW, mirror) != 1 ||
            !equal(fat, mirror, FAT_WINDOW * SECTOR)) return 0;
        if (!offset && ((le32(fat) & FAT_MASK) != EOC || (le32(fat + 4) & FAT_MASK) != FAT_MASK))
            return 0;
        for (unsigned i = offset ? 0 : 2; i < WINDOW_ENTRIES; ++i) {
            uint32_t cluster = offset * SECTOR / 4 + i;
            uint32_t next = le32(fat + i * 4) & FAT_MASK;
            if (cluster >= CLUSTER_LIMIT ? next != 0 : !allocation(s, cluster, next)) return 0;
        }
    }
    return 1;
}

int qcom_macos_slot_extents_probe(qcom_macos_slot_read_sectors read, void *ctx, uint64_t esp_bytes,
                           struct qcom_macos_slot_extent_work *work, struct qcom_macos_slot_extents *out) {
    if (!out) return 0;
    *out = (struct qcom_macos_slot_extents){0};
    if (!read || !work || esp_bytes != QCOM_MACOS_SLOT_ESP_BYTES) return 0;
    struct scan s = {.read = read, .ctx = ctx, .work = work, .reads_left = WALK_READS};
    if (!boot_sector(&s)) return 0;
    __builtin_memset(work->claimed, 0, sizeof work->claimed);
    for (unsigned i = 0; i < s.dir_count; ++i)
        if (!directory(&s, &s.dirs[i])) return 0;
    for (unsigned i = 0; i < 4; ++i)
        if (!s.first[i]) return 0;
    if (!verify_fats(&s)) return 0;
    for (unsigned i = 0; i < 2; ++i) {
        out->state[i] = (uint64_t)sector_of(s.first[i]) * SECTOR;
        out->payload[i] = (uint64_t)sector_of(s.first[i + 2]) * SECTOR;
    }
    return 1;
}
