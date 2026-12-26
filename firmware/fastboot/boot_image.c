#include "boot_image.h"

#define MH_MAGIC_64      0xfeedfacfu
#define CPU_TYPE_ARM64   0x0100000cu
#define MH_EXECUTE       2u
#define MH_FILESET       12u
#define LC_UNIXTHREAD    5u
#define LC_SEGMENT_64    0x19u
#define LC_FILESET_ENTRY 0x80000035u
#define VM_PROT_EXECUTE  4u

enum {
    MACH_HEADER_SIZE = 32,
    SEGMENT_SIZE = 72,
    SECTION_SIZE = 80,
    MAX_SEGMENTS = 64, /* DarwinBoot's segment table */
    BOOT_V0_SIZE = 1632,
    BOOT_V1_SIZE = 1648,
    BOOT_V2_SIZE = 1660,
    BOOT_V3_SIZE = 1580,
    BOOT_V4_SIZE = 1584,
};

/* Download buffers and packed boot header fields may be unaligned. */
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
           (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static uint64_t le64(const uint8_t *p) {
    return le32(p) | (uint64_t)le32(p + 4) << 32;
}

static int matches(const uint8_t *p, const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (p[i] != (uint8_t)s[i]) return 0;
    }
    return 1;
}

static const char *android_kernel(const uint8_t *image, size_t length,
                                  const uint8_t **kernel, size_t *size) {
    if (length < 44) return "short boot header";
    uint32_t version = le32(image + 40);
    if (version > 4) return "unsupported boot version";
    size_t page = version <= 2 ? le32(image + 36) : 4096;
    if (page < 2048 || page > 16384 || (page & (page - 1))) return "bad boot page size";
    if (length < page) return "short boot header";

    if (version <= 2) {
        if (le32(image + 16)) return "ramdisk unsupported";
        if (le32(image + 24)) return "second stage unsupported";
        if (version >= 1) {
            uint32_t expected = version == 1 ? BOOT_V1_SIZE : BOOT_V2_SIZE;
            if (le32(image + 1644) != expected) return "bad boot header size";
            if (le32(image + BOOT_V0_SIZE)) return "recovery DTBO unsupported";
        }
        if (version == 2 && le32(image + BOOT_V1_SIZE)) return "DTB unsupported";
    } else {
        if (le32(image + 12)) return "ramdisk unsupported";
        uint32_t header = le32(image + 20);
        /* Fastboot 33.0.2 also writes sizeof(boot_img_hdr_v3) for v4. */
        if (header != BOOT_V3_SIZE && !(version == 4 && header == BOOT_V4_SIZE))
            return "bad boot header size";
        if (le64(image + 24) || le64(image + 32)) return "bad boot reserved fields";
        if (version == 4 && le32(image + BOOT_V3_SIZE)) return "boot signature unsupported";
    }

    size_t bytes = le32(image + 8);
    if (!bytes) return "missing kernel";
    if (bytes > length - page) return "truncated kernel";
    size_t tail = length - page - bytes;
    size_t padding = (page - bytes % page) % page;
    if (tail && tail != padding) return "bad boot image length";
    for (size_t i = length - tail; i < length; ++i) {
        if (image[i]) return "nonzero boot padding";
    }
    *kernel = image + page;
    *size = bytes;
    return NULL;
}

static int contains(uint64_t base, uint64_t span, uint64_t start, uint64_t bytes) {
    return start >= base && bytes <= span && start - base <= span - bytes;
}

static const char *check_segment(const uint8_t *cmd, size_t length, size_t size) {
    if (length < SEGMENT_SIZE || (length - SEGMENT_SIZE) % SECTION_SIZE ||
        le32(cmd + 64) != (length - SEGMENT_SIZE) / SECTION_SIZE)
        return "bad Mach-O section table";

    uint64_t vm = le64(cmd + 24), vmsize = le64(cmd + 32);
    uint64_t file = le64(cmd + 40), filesz = le64(cmd + 48);
    if (vmsize > UINT64_MAX - vm || filesz > vmsize || !contains(0, size, file, filesz))
        return "bad Mach-O segment range";

    for (size_t i = SEGMENT_SIZE; i < length; i += SECTION_SIZE) {
        const uint8_t *section = cmd + i;
        uint64_t bytes = le64(section + 40);
        if (!bytes) continue;
        if (!contains(vm, vmsize, le64(section + 32), bytes))
            return "bad Mach-O section address";
        /* S_ZEROFILL, S_GB_ZEROFILL and S_THREAD_LOCAL_ZEROFILL have no file data. */
        uint8_t type = section[64];
        if (type != 1 && type != 0xc && type != 0x12 &&
            !contains(file, filesz, le32(section + 48), bytes))
            return "bad Mach-O section range";
    }
    return NULL;
}

static const char *fileset_entry(const uint8_t *cmd, size_t length, size_t size,
                                 size_t *member) {
    if (length < 40) return "short fileset entry";
    uint64_t offset = le64(cmd + 16);
    if (!offset || (offset & 7) || !contains(0, size, offset, MACH_HEADER_SIZE))
        return "bad fileset offset";
    size_t name = le32(cmd + 24);
    if (name < 32 || name >= length) return "bad fileset name";
    size_t end = name;
    while (end < length && cmd[end]) ++end;
    if (end == name || end == length) return "bad fileset name";
    static const char id[] = "com.apple.kernel";
    if (end - name == sizeof(id) - 1 && matches(cmd + name, id, sizeof(id) - 1)) {
        if (*member) return "duplicate fileset kernel";
        *member = (size_t)offset;
    }
    return NULL;
}

/* Fileset member offsets, including segment file offsets, are collection-relative. */
static const char *check_macho(const uint8_t *data, size_t size, size_t offset,
                               size_t *member, uint64_t *entry) {
    if (!contains(0, size, offset, MACH_HEADER_SIZE)) return "short Mach-O header";
    const uint8_t *header = data + offset;
    uint32_t subtype = le32(header + 8) & 0x00ffffffu;
    if (le32(header) != MH_MAGIC_64 || le32(header + 4) != CPU_TYPE_ARM64 ||
        (subtype != 0 && subtype != 2)) return "expected arm64 Mach-O";
    if (offset && le32(header + 8) != le32(data + 8)) return "fileset CPU subtype mismatch";
    uint32_t type = le32(header + 12);
    if (type != MH_EXECUTE && (offset || type != MH_FILESET)) return "bad Mach-O type";

    uint32_t count = le32(header + 16);
    size_t remaining = le32(header + 20);
    if (remaining > size - offset - MACH_HEADER_SIZE || count > remaining / 8)
        return "bad Mach-O command table";
    const uint8_t *cmd = header + MACH_HEADER_SIZE;
    const uint8_t *segments[MAX_SEGMENTS];
    size_t nsegments = 0;
    int has_entry = 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (remaining < 8) return "short Mach-O command";
        size_t length = le32(cmd + 4);
        if (length < 8 || (length & 7) || length > remaining) return "bad Mach-O command size";
        switch (le32(cmd)) {
        case LC_SEGMENT_64: {
            const char *reason = check_segment(cmd, length, size);
            if (reason) return reason;
            if (!le64(cmd + 32)) break;
            if (nsegments == MAX_SEGMENTS) return "too many Mach-O segments";
            segments[nsegments++] = cmd;
            break;
        }
        case LC_UNIXTHREAD:
            /* ARM_THREAD_STATE64 has 68 words, with pc at byte 256 of the state. */
            if (has_entry || length != 288 || le32(cmd + 8) != 6 || le32(cmd + 12) != 68)
                return "bad arm64 thread state";
            *entry = le64(cmd + 272);
            has_entry = 1;
            break;
        case LC_FILESET_ENTRY: {
            if (type != MH_FILESET) return "unexpected fileset entry";
            const char *reason = fileset_entry(cmd, length, size, member);
            if (reason) return reason;
            break;
        }
        }
        cmd += length;
        remaining -= length;
    }
    if (remaining) return "inconsistent Mach-O commands";
    if (type == MH_FILESET && !*member) return "missing fileset kernel";
    if (!has_entry || (*entry & 3)) return "bad Mach-O entry point";
    int executable = 0;
    for (size_t i = 0; i < nsegments; ++i) {
        const uint8_t *seg = segments[i];
        uint64_t vm = le64(seg + 24), end = vm + le64(seg + 32);
        if ((le32(seg + 60) & VM_PROT_EXECUTE) && contains(vm, le64(seg + 48), *entry, 4))
            executable = 1;
        for (size_t j = 0; j < i; ++j) {
            uint64_t other = le64(segments[j] + 24);
            if (vm < other + le64(segments[j] + 32) && other < end)
                return "overlapping Mach-O segments";
        }
    }
    return executable ? NULL : "entry outside executable segment";
}

int fb_boot_image(const uint8_t *input, size_t length, const uint8_t **kernel,
                  size_t *kernel_size, char *error, size_t error_cap) {
    if (kernel) *kernel = NULL;
    if (kernel_size) *kernel_size = 0;
    if (error && error_cap) error[0] = '\0';

    const char *reason = NULL;
    if (!input || !kernel || !kernel_size) reason = "invalid boot arguments";
    else if (length >= 8 && matches(input, "ANDROID!", 8))
        reason = android_kernel(input, length, &input, &length);

    size_t member = 0;
    uint64_t entry = 0;
    if (!reason) reason = check_macho(input, length, 0, &member, &entry);
    if (!reason && member) {
        uint64_t child_entry = 0;
        reason = check_macho(input, length, member, &member, &child_entry);
        if (!reason && child_entry != entry) reason = "fileset entry point mismatch";
    }
    if (reason) {
        if (error && error_cap) {
            size_t i = 0;
            while (i < error_cap - 1 && reason[i]) {
                error[i] = reason[i];
                ++i;
            }
            error[i] = '\0';
        }
        return -1;
    }
    *kernel = input;
    *kernel_size = length;
    return 0;
}
