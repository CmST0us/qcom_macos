#define _GNU_SOURCE
#include "usb.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/loop.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <unistd.h>

/* The Q8B ESP uses 512-byte FAT sectors on a 4096-byte UFS device. */
int mount_esp(void) {
    for (int retry = 0; retry < 100 && access("/dev/sda1", F_OK); retry++)
        usleep(100000);

    FILE *info = fopen("/sys/class/block/sda1/uevent", "r");
    if (!info) return -1;
    char line[128];
    int found = 0;
    while (fgets(line, sizeof(line), info)) {
        if (!strcmp(line, "PARTUUID=b8a21cc3-ff53-4af4-adb3-672415b8dbda\n"))
            found = 1;
    }
    fclose(info);
    if (!found) {
        errno = ENODEV;
        return -1;
    }

    int block = open("/dev/sda1", O_RDWR | O_CLOEXEC);
    if (block < 0) return -1;
    int loop = open("/dev/loop0", O_RDWR | O_CLOEXEC);
    int result = -1;
    if (loop >= 0) {
        struct loop_config config = {
            .fd = block,
            .block_size = 512,
            .info.lo_flags = LO_FLAGS_AUTOCLEAR,
        };
        if (ioctl(loop, LOOP_CONFIGURE, &config) == 0)
            result = mount("/dev/loop0", ESP_MOUNT, "vfat",
                           MS_NODEV | MS_NOEXEC | MS_NOSUID, "utf8=1");
        close(loop);
    }
    close(block);
    return result;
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
