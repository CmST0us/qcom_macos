#define _GNU_SOURCE
#include "media.h"
#include "../../loader/boot_log_reader.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

/* Only a complete command line can authorize the legacy UFS default. */
enum esp_source esp_selector(const char *path) {
    FILE *file = fopen(path, "r");
    if (!file) return ESP_UNAVAILABLE;
    char *line = NULL;
    size_t size = 0;
    ssize_t length = getline(&line, &size, file);
    int complete = length > 1 && line[length - 1] == '\n' &&
                   !memchr(line, 0, length) && fgetc(file) == EOF && !ferror(file);
    fclose(file);
    enum esp_source source = ESP_UFS;
    int seen = 0;
    char *save = NULL;
    const char *space = " \t\r\n";
    for (char *arg = complete ? strtok_r(line, space, &save) : NULL; arg;
         arg = strtok_r(NULL, space, &save)) {
        if (!strncmp(arg, "\"q8b-nvme", 9)) {
            source = ESP_UNAVAILABLE;
            break;
        }
        if (strncmp(arg, "q8b-nvme", 8) || (arg[8] && arg[8] != '=')) continue;
        if (seen || (strcmp(arg, "q8b-nvme=1") && strcmp(arg, "q8b-nvme=0"))) {
            source = ESP_UNAVAILABLE;
            break;
        }
        seen = 1;
        if (!strcmp(arg, "q8b-nvme=1")) source = ESP_NVME;
    }
    free(line);
    return complete ? source : ESP_UNAVAILABLE;
}

int attr_is(int dir, const char *name, const char *expected) {
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char text[128];
    ssize_t n = read(fd, text, sizeof(text));
    close(fd);
    size_t len = strlen(expected);
    return len < sizeof(text) && n == (ssize_t)len + 1 && text[len] == '\n' &&
           !memcmp(text, expected, len);
}

/* Linux v7.0 block/partitions/core.c (GPL-2.0) and efi.c (GPL-2.0-or-later).
 * Sysfs offsets and sizes use 512-byte units even for 4096-byte LBAs. */
int esp_identity(int dir, enum esp_source source) {
    int fd = openat(dir, "uevent", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    FILE *info = fdopen(fd, "r");
    if (!info) {
        close(fd);
        return 0;
    }
    char line[256];
    int uuid = 0, name = 0, number = 0, valid = 1;
    while (fgets(line, sizeof(line), info)) {
        if (!strncmp(line, "PARTUUID=", 9)) {
            if (uuid || strcmp(line, "PARTUUID=" ESP_UUID "\n")) valid = 0;
            uuid = 1;
        }
        if (source == ESP_UFS) continue;
        if (!strncmp(line, "PARTNAME=", 9)) {
            if (name || strcmp(line, "PARTNAME=efi\n")) valid = 0;
            name = 1;
        }
        if (!strncmp(line, "PARTN=", 6)) {
            if (number || strcmp(line, "PARTN=1\n")) valid = 0;
            number = 1;
        }
    }
    valid = valid && !ferror(info) && uuid;
    fclose(info);
    if (source == ESP_UFS) return valid;
    return valid && source == ESP_NVME && name && number &&
           attr_is(dir, "partition", "1") && attr_is(dir, "start", "2048") &&
           attr_is(dir, "size", "1048576");
}

/* A second controller can be visible before it publishes a namespace.
 * Remember each object from its first appearance, including across renames
 * or removal followed by re-use of the same Linux device number. */
static int observe_one(int sys, const char *path, char name[32], ino_t *inode) {
    int fd = openat(sys, path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT && !*inode ? 0 : -1;
    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        return -1;
    }
    int found = 0;
    for (;;) {
        errno = 0;
        struct dirent *item = readdir(dir);
        if (!item) {
            if (errno || (!found && *inode)) found = -1;
            break;
        }
        const char *entry = item->d_name;
        if (strncmp(entry, "nvme", 4)) continue;
        struct stat st;
        if (found || strlen(entry) >= 32 || fstatat(fd, entry, &st, 0) || !S_ISDIR(st.st_mode) ||
            (*inode && (*inode != st.st_ino || strcmp(name, entry)))) {
            found = -1;
            break;
        }
        strcpy(name, entry);
        *inode = st.st_ino;
        found = 1;
    }
    closedir(dir);
    return found;
}

/* Cold enumeration: 0 pending, 1 unique, -1 ambiguous or changed. */
int observe_nvme(int sys, struct nvme_target *target) {
    int controller = observe_one(sys, "class/nvme", target->controller, &target->controller_inode);
    int disk = observe_one(sys, "block", target->disk, &target->disk_inode);
    if (controller < 0 || disk < 0) return -1;
    if (!disk || !controller) return 0;
    const char *digits = "0123456789";
    const char *ctrl = target->controller + 4, *ns = target->disk + 4;
    size_t prefix = strspn(ns, digits);
    if (!*ctrl || ctrl[strspn(ctrl, digits)] || !prefix || ns[prefix] != 'n') return -1;
    ns += prefix + 1;
    if (!*ns || ns[strspn(ns, digits)]) return -1;
    snprintf(target->partition, sizeof(target->partition), "%sp1", target->disk);
    return 1;
}

static int same_object(int parent, const char *child, int sys, const char *expected) {
    struct stat actual, wanted;
    return !fstatat(parent, child, &actual, 0) && !fstatat(sys, expected, &wanted, 0) &&
           actual.st_dev == wanted.st_dev && actual.st_ino == wanted.st_ino;
}

static int pci_header_is(int dir, uint8_t type) {
    /* PCI_HEADER_TYPE bit 7 marks a multifunction device. */
    int fd = openat(dir, "config", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    uint8_t header;
    ssize_t n = pread(fd, &header, 1, 0x0e);
    close(fd);
    return n == 1 && (header & 0x7f) == type;
}

static int j3_bridge(int dir, int root) {
    return attr_is(dir, "class", "0x060400") && attr_is(dir, "vendor", root ? "0x17cb" : "0x1b21") &&
           attr_is(dir, "device", root ? "0x010e" : "0x1182") && pci_header_is(dir, 1);
}

/* Radxa kernel d054b30afa13, arch/arm64/boot/dts/qcom/sc8280xp.dtsi and
 * sc8280xp-radxa-dragon-q8b.dts (BSD-3-Clause), pcie2a / J3.
 * The observed switch route uses device 03. Walk physical children
 * and cross-check each against Linux's PCI index. */
#define J3_ROOT "0002:00:00.0"
static int j3_pci(int sys, int disk) {
    static const char *const bdf[] = {J3_ROOT, "0002:01:00.0", "0002:02:03.0", "0002:03:00.0"};
    enum { DIRECT = 1, SWITCHED = 3 };
    int endpoint;
    if (attr_is(disk, "device/address", bdf[DIRECT])) endpoint = DIRECT;
    else if (attr_is(disk, "device/address", bdf[SWITCHED])) endpoint = SWITCHED;
    else return 0;

    const int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
    int pci = openat(sys, "bus/pci/devices", flags);
    if (pci < 0) return 0;
    /* Use the root alias to locate the platform device, then descend
     * through real directories from its domain-2 bus. */
    int dir = openat(pci, J3_ROOT "/../../pci0002:00", flags | O_NOFOLLOW);
    int valid = 0;
    if (dir < 0 || !same_object(dir, "../of_node", sys, "firmware/devicetree/base/soc@0/pcie@1c20000"))
        goto out;
    for (int i = 0; i <= endpoint; i++) {
        int child = openat(dir, bdf[i], flags | O_NOFOLLOW);
        if (child < 0) goto out;
        close(dir);
        dir = child;
        if (!same_object(dir, ".", pci, bdf[i])) goto out;
        if (i < endpoint && !j3_bridge(dir, i == 0)) goto out;
    }
    /* Both the controller link and <endpoint>/nvme/<ctrl>/<disk> must agree. */
    valid = same_object(disk, "device/device", dir, ".") &&
            same_object(disk, "../../..", dir, ".") &&
            attr_is(dir, "class", "0x010802") && pci_header_is(dir, 0) &&
            same_object(dir, "driver", sys, "bus/pci/drivers/nvme");
out:
    if (dir >= 0) close(dir);
    close(pci);
    return valid;
}

/* Linux v7.0 drivers/nvme/host/{core,pci,sysfs}.c (GPL-2.0): controller
 * and disk indices can differ. */
int nvme_parent(int sys, int disk, const struct nvme_target *target) {
    struct stat ns, ctrl;
    return !fstat(disk, &ns) && ns.st_ino == target->disk_inode &&
           !fstatat(disk, "..", &ctrl, 0) && ctrl.st_ino == target->controller_inode &&
           same_object(disk, "device", disk, "..") &&
           attr_is(disk, "device/transport", "pcie") && attr_is(disk, "device/state", "live") &&
           j3_pci(sys, disk);
}

static EFI_STATUS gpt_crc(const void *data, UINTN size, UINT32 *crc) {
    *crc = crc32_z(0, data, size);
    return EFI_SUCCESS;
}

/* Match NvmeLayout.gpt() byte for byte. Only the namespace geometry
 * determines the read addresses. boot_log_check_gpt checks all 128 slots,
 * the disk GUID, both CRCs and the reciprocal native LBAs. */
int nvme_gpt(int disk, unsigned sector, uint64_t bytes) {
    const uint64_t mib = 1 << 20;
    if ((sector != 512 && sector != 4096) || bytes > INT64_MAX || bytes % sector) return 0;
    const uint64_t scale = 4096 / sector;
    const uint64_t aligned = bytes / mib * mib / sector;
    const uint64_t log_size = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k * scale;
    if (aligned <= qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale + log_size + mib / sector) return 0;
    const uint64_t end = aligned - mib / sector;
    const UINT64 edges[] = {
        qcom_macos_full[QCOM_MACOS_EFI].first_4k * scale, qcom_macos_full[QCOM_MACOS_SYSTEM].first_4k * scale,
        qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale, end - log_size, end
    };
    const uint64_t last = bytes / sector - 1, backup = last - BOOT_GPT_BYTES / sector;
    uint8_t main[8192 + BOOT_GPT_BYTES], mirror[4096 + BOOT_GPT_BYTES];
    size_t main_bytes = 2 * sector + BOOT_GPT_BYTES, mirror_bytes = sector + BOOT_GPT_BYTES;
    if (pread(disk, main, main_bytes, 0) != (ssize_t)main_bytes ||
        pread(disk, mirror, mirror_bytes, bytes - mirror_bytes) != (ssize_t)mirror_bytes)
        return 0;

    uint8_t mbr[4096] = {
        [448] = 2, [450] = 0xee, [451] = 0xff, [452] = 0xff, [453] = 0xff,
        [454] = 1, [510] = 0x55, [511] = 0xaa
    };
    uint32_t limit = last > UINT32_MAX ? UINT32_MAX : (uint32_t)last;
    memcpy(mbr + 458, &limit, sizeof(limit));
    if (memcmp(main, mbr, sector) || memcmp(main + 2 * sector, mirror, BOOT_GPT_BYTES)) return 0;
    for (size_t i = sizeof(struct boot_gpt_header); i < sector; i++)
        if (main[sector + i] || mirror[BOOT_GPT_BYTES + i]) return 0;

    EFI_BOOT_SERVICES checks = { .CalculateCrc32 = gpt_crc };
    return boot_log_check_gpt(&checks, (void *)(main + sector), main + 2 * sector, 1, last, 2, edges) &&
           boot_log_check_gpt(&checks, (void *)(mirror + BOOT_GPT_BYTES), mirror, last, 1, backup, edges);
}

int nvme_fat32(int partition) {
    uint8_t bpb[512];
    if (pread(partition, bpb, sizeof(bpb), 0) != sizeof(bpb)) return 0;
    uint32_t count;
    memcpy(&count, bpb + 32, sizeof(count));
    /* FAT32 uses the 32-bit total, with zero legacy count and FAT size. */
    return bpb[11] == 0 && bpb[12] == 2 && !bpb[19] && !bpb[20] &&
           !bpb[22] && !bpb[23] && count == NVME_ESP_BYTES / 512 &&
           !memcmp(bpb + 82, "FAT32   ", 8) && bpb[510] == 0x55 && bpb[511] == 0xaa;
}
