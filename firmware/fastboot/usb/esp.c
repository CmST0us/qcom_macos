#define _GNU_SOURCE
#include "media.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/fs.h>
#include <linux/loop.h>
#include <linux/nvme_ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#define DIR_FLAGS (O_RDONLY | O_DIRECTORY | O_CLOEXEC)

static int open_ufs_esp(void) {
    for (int retry = 0; retry < 100 && access("/dev/sda1", F_OK); retry++)
        usleep(100000);

    int dir = open("/sys/class/block/sda1", DIR_FLAGS);
    if (dir < 0) return -1;
    int valid = esp_identity(dir, ESP_UFS);
    close(dir);
    if (!valid) {
        errno = ENODEV;
        return -1;
    }
    return open("/dev/sda1", O_RDWR | O_CLOEXEC | O_NOFOLLOW);
}

static int number_is(int dir, const char *key, uint64_t value) {
    char expected[32];
    snprintf(expected, sizeof(expected), "%" PRIu64, value);
    return attr_is(dir, key, expected);
}

/* Match the opened block special file to its sysfs object, including the
 * generation shared by a partition and its parent (Linux BLKGETDISKSEQ). */
static int block_matches(int fd, int dir, uint64_t sequence, unsigned sector, uint64_t bytes) {
    struct stat st;
    uint64_t current, size;
    unsigned logical;
    if (fstat(fd, &st) || !S_ISBLK(st.st_mode)) return 0;
    char dev[32];
    snprintf(dev, sizeof(dev), "%u:%u", major(st.st_rdev), minor(st.st_rdev));
    return attr_is(dir, "dev", dev) && !ioctl(fd, BLKGETDISKSEQ, &current) && current == sequence &&
           !ioctl(fd, BLKSSZGET, &logical) && logical == sector &&
           !ioctl(fd, BLKGETSIZE64, &size) && size == bytes && number_is(dir, "size", bytes / 512);
}

/* Linux v7.0 include/uapi/linux/nvme_ioctl.h (GPL-2.0 WITH Linux-syscall-note).
 * Only Identify is issued, on the read-only namespace fd. CNS 02 sees other
 * active namespaces even before Linux has created their block devices. */
static int identify(int disk, unsigned cns, unsigned nsid, void *page) {
    struct nvme_admin_cmd cmd = {
        .opcode = 0x06, .nsid = nsid, .addr = (uintptr_t)page, .data_len = 4096,
        .cdw10 = cns, .timeout_ms = 3000,
    };
    return ioctl(disk, NVME_IOCTL_ADMIN_CMD, &cmd) == 0;
}

static int single_namespace(int disk, unsigned nsid) {
    uint32_t ids[1024] = {0};
    if (!identify(disk, 2, 0, ids) || ids[0] != nsid) return 0;
    for (size_t i = 1; i < 1024; i++)
        if (ids[i]) return 0;
    return 1;
}

static int namespace_matches(int disk, unsigned nsid, unsigned sector, uint64_t bytes) {
    uint8_t page[4096] = {0};
    if (!single_namespace(disk, nsid) || !identify(disk, 0, nsid, page)) return 0;
    uint64_t size, capacity;
    memcpy(&size, page, sizeof(size));
    memcpy(&capacity, page + 8, sizeof(capacity));
    unsigned format = (page[26] & 15) | ((page[26] & 0x60) >> 1);
    const uint8_t *lbaf = page + 128 + 4 * format;
    return format <= page[25] && !lbaf[0] && !lbaf[1] && !(page[29] & 7) &&
           ((lbaf[2] == 9 && sector == 512) || (lbaf[2] == 12 && sector == 4096)) &&
           capacity && capacity <= size && size == bytes / sector;
}

static int open_nvme_esp(void) {
    struct nvme_target target = {0};
    int sys = open("/sys", DIR_FLAGS), dev = open("/dev", DIR_FLAGS);
    int disk_dir = -1, part_dir = -1, disk = -1, part = -1;
    const char *stage = "enumeration";
    if (sys < 0 || dev < 0) goto out;

    /* Observe the entire cold-start window, not just the first usable ESP.
     * The boot selector does not carry a serial number to resolve two SSDs. */
    for (int retry = 0; retry < 100; retry++) {
        if (observe_nvme(sys, &target) < 0) goto out;
        usleep(100000);
    }
    if (observe_nvme(sys, &target) != 1) goto out;

    stage = "J3 parent";
    char path[64];
    snprintf(path, sizeof(path), "block/%s", target.disk);
    disk_dir = openat(sys, path, DIR_FLAGS);
    if (disk_dir < 0 || !nvme_parent(sys, disk_dir, &target)) goto out;
    part_dir = openat(disk_dir, target.partition, DIR_FLAGS | O_NOFOLLOW);
    stage = "ESP partition";
    if (part_dir < 0 || !esp_identity(part_dir, ESP_NVME)) goto out;

    stage = "namespace";
    disk = openat(dev, target.disk, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (disk < 0) goto out;
    uint64_t sequence, bytes;
    unsigned sector;
    int nsid = ioctl(disk, NVME_IOCTL_ID);
    /* The v7.0 sysfs nsid attribute prints the 32-bit ID as signed decimal. */
    char id[16];
    snprintf(id, sizeof(id), "%d", nsid);
    if (!nsid || nsid == -1 || !attr_is(disk_dir, "nsid", id) ||
        ioctl(disk, BLKGETDISKSEQ, &sequence) || !sequence || !number_is(disk_dir, "diskseq", sequence) ||
        ioctl(disk, BLKSSZGET, &sector) || ioctl(disk, BLKGETSIZE64, &bytes) ||
        !block_matches(disk, disk_dir, sequence, sector, bytes) ||
        !namespace_matches(disk, nsid, sector, bytes)) goto out;
    stage = "GPT";
    if (!nvme_gpt(disk, sector, bytes)) goto out;

    /* This same fd backs the 512-byte loop. Never reopen by name after validation. */
    stage = "ESP binding";
    part = openat(dev, target.partition, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
    if (part < 0 || !block_matches(part, part_dir, sequence, sector, NVME_ESP_BYTES) ||
        ioctl(part, NVME_IOCTL_ID) != nsid || !nvme_fat32(part)) goto out;
    stage = "final identity";
    if (observe_nvme(sys, &target) != 1 || !nvme_parent(sys, disk_dir, &target) ||
        !block_matches(disk, disk_dir, sequence, sector, bytes) || !single_namespace(disk, nsid))
        goto out;
    stage = NULL;
    fprintf(stderr, "Q8B USB J3 %s nsid=%u sector=%u bytes=%" PRIu64 "\n",
            target.partition, (unsigned)nsid, sector, bytes);
out:
    if (disk >= 0) close(disk);
    if (part_dir >= 0) close(part_dir);
    if (disk_dir >= 0) close(disk_dir);
    if (dev >= 0) close(dev);
    if (sys >= 0) close(sys);
    if (stage) {
        if (part >= 0) close(part);
        fprintf(stderr, "Q8B USB NVMe rejected at %s\n", stage);
        errno = ENODEV;
        return -1;
    }
    return part;
}

/* Both media use 512-byte FAT sectors, including on 4 KiB devices. */
enum esp_source mount_esp(void) {
    enum esp_source source = esp_selector("/proc/cmdline");
    if (source == ESP_UNAVAILABLE) {
        errno = EINVAL;
        return ESP_UNAVAILABLE;
    }
    int block = source == ESP_NVME ? open_nvme_esp() : open_ufs_esp();
    if (block < 0) return ESP_UNAVAILABLE;
    int loop = open("/dev/loop0", O_RDWR | O_CLOEXEC);
    int result = -1;
    if (loop >= 0) {
        struct loop_config config = {
            .fd = block,
            .block_size = 512,
            .info.lo_flags = LO_FLAGS_AUTOCLEAR,
            .info.lo_sizelimit = source == ESP_NVME ? NVME_ESP_BYTES : 0,
        };
        if (ioctl(loop, LOOP_CONFIGURE, &config) == 0)
            result = mount("/dev/loop0", ESP_MOUNT, "vfat",
                           MS_NODEV | MS_NOEXEC | MS_NOSUID, "utf8=1");
        close(loop);
    }
    close(block);
    return result == 0 ? source : ESP_UNAVAILABLE;
}

static int replace_file(const char *path, const uint8_t *data, size_t size) {
    char temp[160];
    if (snprintf(temp, sizeof(temp), "%s.XXXXXX", path) >= (int)sizeof(temp)) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = mkstemp(temp);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, data + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += n;
    }

    int ok = done == size && fsync(fd) == 0;
    int saved = errno;
    if (close(fd) < 0 && ok) {
        ok = 0;
        saved = errno;
    }
    if (ok && rename(temp, path) == 0) {
        sync();
        return 0;
    }
    if (ok) saved = errno;
    unlink(temp);
    errno = saved;
    return -1;
}

int flash_esp(void *user, const char *name, const uint8_t *data, size_t size,
              char *error, size_t capacity) {
    (void)user;
    const char *relative = fb_esp_path(name);
    if (!relative) {
        snprintf(error, capacity, "unknown file target");
        return -1;
    }
    char path[128];
    if (snprintf(path, sizeof(path), ESP_MOUNT "/%s", relative) >= (int)sizeof(path)) {
        snprintf(error, capacity, "ESP path too long");
        return -1;
    }
    int rc = replace_file(path, data, size);
    if (rc == 0 && !strcmp(name, "start") &&
        access(ESP_MOUNT "/EFI/Q8B/AUTO_BOOT.FLAG", F_OK) == 0)
        rc = replace_file(ESP_MOUNT "/EFI/BOOT/BOOTAA64.EFI", data, size);
    if (rc < 0) snprintf(error, capacity, "ESP update: %s", strerror(errno));
    fprintf(stderr, "flash %s bytes=%zu rc=%d\n", name, size, rc);
    return rc;
}
