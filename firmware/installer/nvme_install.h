#ifndef QCOM_MACOS_NVME_INSTALL_H
#define QCOM_MACOS_NVME_INSTALL_H

#include "nvme_probe.h"
#include "nvme_plan.h"

/* The same container checks as scripts/lib/apfs_partition.py::validate_superblock.
 * APFS selects its own checkpoint; we preserve an existing live NXSB verbatim. */
static inline int nvme_nxsb_valid(const UINT8 *block, UINT64 pages) {
    UINT32 words[22];
    __builtin_memcpy(words, block, sizeof(words));
    if (words[2] != 1 || words[3] || !(words[4] | words[5]) ||
        words[6] != 0x80000001U || words[7] || !boot_log_equal(block + 32, "NXSB", 4) ||
        words[9] != NVME_PLAN_BLOCK || words[10] != pages || words[11] ||
        !(words[18] | words[19] | words[20] | words[21])) return 0;
    UINT64 low = 0, high = 0;
    for (UINTN i = 2; i < NVME_PLAN_BLOCK / 4; ++i) {
        UINT32 word;
        __builtin_memcpy(&word, block + 4 * i, sizeof(word));
        low += word;
        high += low;
    }
    UINT64 first = UINT32_MAX - (low + high) % UINT32_MAX;
    return words[0] == first && words[1] == UINT32_MAX - (low + first) % UINT32_MAX;
}

static inline int nvme_address(const CHAR16 *text, EFI_IPv4_ADDRESS *ip) {
    for (unsigned i = 0; i < 4; ++i) {
        if (*text < '0' || *text > '9') return 0;
        unsigned value = 0;
        const CHAR16 *begin = text;
        do {
            value = value * 10 + *text++ - '0';
            if (value > 255 || (text - begin > 1 && *begin == '0')) return 0;
        } while (*text >= '0' && *text <= '9');
        ip->Addr[i] = (UINT8)value;
        if (i < 3 && *text++ != '.') return 0;
    }
    return !*text && ip->Addr[0] && ip->Addr[0] != 127 && ip->Addr[0] < 224;
}

static inline int nvme_parse_hash(const CHAR16 *text, UINT8 digest[32]) {
    for (unsigned i = 0; i < 64; ++i) {
        unsigned value = text[i];
        if (value >= '0' && value <= '9') value -= '0';
        else if ((value | 32) >= 'a' && (value | 32) <= 'f') value = (value | 32) - 'a' + 10;
        else return 0;
        if (i & 1) digest[i / 2] |= (UINT8)value;
        else digest[i / 2] = (UINT8)(value << 4);
    }
    return text[64] == 0;
}

struct nvme_shell_request {
    int ufs, legacy;
    UINT32 mode;  /* Zero is read-only discovery. */
    const CHAR16 *board, *host, *digest;
};

static inline int nvme_argument(const CHAR16 *text, const CHAR16 *lowercase) {
    while (*text) {
        CHAR16 ch = *text++;
        if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
        if (ch != *lowercase++) return 0;
    }
    return !*lowercase;
}

/* Only the original, explicitly J3-named command has an implicit target.
 * UEFI shells can include a mapping, directory and/or extension in argv[0]. */
static inline int nvme_shell_parse(UINTN argc, CHAR16 *const *argv, struct nvme_shell_request *request) {
    if (!request || !argv || (argc != 1 && argc != 2 && argc != 5 && argc != 6)) return 0;
    for (UINTN i = 0; i < argc; ++i) if (!argv[i]) return 0;
    *request = (struct nvme_shell_request){0};
    UINTN action = 2;
    if (argc == 1 || argc == 5) {
        const CHAR16 *name = argv[0];
        for (const CHAR16 *p = name; *p; ++p)
            if (*p == '\\' || *p == '/' || *p == ':') name = p + 1;
        if (!nvme_argument(name, u"q8bnvmeinstall.efi") && !nvme_argument(name, u"q8bnvmeinstall"))
            return 0;
        request->legacy = 1;
        action = 1;
    } else if (nvme_argument(argv[1], u"ufs")) {
        request->ufs = 1;
    } else if (!nvme_argument(argv[1], u"nvme")) return 0;
    if (argc == action) return 1;
    if (nvme_argument(argv[action], u"install")) request->mode = NVME_PLAN_INSTALL;
    else if (nvme_argument(argv[action], u"update")) request->mode = NVME_PLAN_UPDATE;
    else if (!request->legacy && nvme_argument(argv[action], u"repair")) request->mode = NVME_PLAN_REPAIR;
    else if (!request->legacy && nvme_argument(argv[action], u"reset")) request->mode = NVME_PLAN_RESET;
    else return 0;
    request->board = argv[action + 1];
    request->host = argv[action + 2];
    request->digest = argv[action + 3];
    return 1;
}

static inline int nvme_j3_namespace(const struct boot_log_partition *disk, UINT32 *nsid) {
    UINTN prefix = nvme_probe_prefix(disk);
    if (!prefix) return 0;
    const EFI_DEVICE_PATH_PROTOCOL *ns = (const void *)((const UINT8 *)disk->path + prefix);
#ifndef QCOM_MACOS_NVME_EMULATION
    /* Only the Q8B vendor path, ACPI UID 2, and the direct or ASM1182 route. */
    if (disk->path->Type != 1 || disk->path->SubType != 4 || !boot_log_j3(disk->path, ns)) return 0;
#endif
    __builtin_memcpy(nsid, ns + 1, sizeof(*nsid));
    return 1;
}

#endif
