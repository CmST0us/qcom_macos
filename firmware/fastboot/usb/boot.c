#define _GNU_SOURCE
#include "usb.h"
#include "../boot_image.h"
#include "../boot_payload.h"
#include "lz4.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include <zlib.h>

#define DIRECTORY ESP_MOUNT "/EFI/Q8B/"
#define TEMPORARY DIRECTORY "FBBOOT.TMP"
#define REQUEST DIRECTORY "FBBOOT.LZ4"
#define EFI_VAR(name) EFIVARS "/" name "-8be4df61-93ca-11d2-aa0d-00e098032b8c"
#define NEXT EFI_VAR("BootNext")

/* efivarfs prefixes the variable with NV | BOOTSERVICE_ACCESS | RUNTIME_ACCESS. */
static const uint8_t boot_next[] = {7, 0, 0, 0, 10, 0};

static int read_exact(const char *path, const void *expected, size_t size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    const uint8_t *p = expected;
    uint8_t buffer[65536];
    size_t done = 0;
    int result = -1;
    while (done < size) {
        size_t count = size - done;
        ssize_t n = read(fd, buffer, count < sizeof(buffer) ? count : sizeof(buffer));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) goto out;
        if (!n || memcmp(buffer, p + done, n)) {
            errno = EIO;
            goto out;
        }
        done += n;
    }
    if (read(fd, buffer, 1) == 0) result = 0;
    else errno = EIO;
out:
    close(fd);
    return result;
}

static int qcom_macos_boot_entry(void) {
    /* The dual-boot entry created by the board provisioning tools has one
     * HD node, one File node and End. Validate both the GPT GUID and path. */
    static const struct __attribute__((packed)) {
        uint32_t variable_attrs, option_attrs;
        uint16_t path_size;
        uint16_t label[9];
        uint8_t hd[4];
        uint32_t partition;
        uint64_t start, blocks;
        uint8_t guid[16], mbr_type, signature_type;
        uint8_t file[4];
        uint16_t filename[22];
        uint8_t end[4];
    } expected = {
        .variable_attrs = 7, .option_attrs = 1, .path_size = 94,
        .label = u"Q8BStart", .hd = {4, 1, 42, 0},
        .partition = 1, .start = 256, .blocks = 65536,
        .guid = {0xc3, 0x1c, 0xa2, 0xb8, 0x53, 0xff, 0xf4, 0x4a,
                 0xad, 0xb3, 0x67, 0x24, 0x15, 0xb8, 0xdb, 0xda},
        .mbr_type = 2, .signature_type = 2, .file = {4, 4, 48, 0},
        .filename = u"\\EFI\\Q8B\\Q8BStart.efi", .end = {0x7f, 0xff, 4, 0},
    };
    _Static_assert(sizeof(expected) == 122, "Boot000A efivarfs layout");
    return read_exact(EFI_VAR("Boot000A"), &expected, sizeof(expected));
}

enum route { UNAVAILABLE, STANDALONE, DUALBOOT };

static enum route select_route(void) {
    if (access(DIRECTORY "AUTO_BOOT.FLAG", F_OK) == 0) return STANDALONE;
    if (errno != ENOENT || qcom_macos_boot_entry() != 0) return UNAVAILABLE;
    if (access(NEXT, F_OK) == 0 || errno != ENOENT) return UNAVAILABLE;
    return DUALBOOT;
}

const char *boot_route(void) {
    switch (select_route()) {
    case STANDALONE: return "boot=standalone";
    case DUALBOOT: return "boot=BootNext-000A";
    default: return "boot=unavailable";
    }
}

// A failed automatic boot stays in rescue across the USB idle timeout.
// Re-arm it only on an explicit request on a standalone ESP.
int clear_bootfail(void) {
    if (select_route() != STANDALONE) {
        errno = EPERM;
        return -1;
    }
    int dir = open(DIRECTORY, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return -1;
    int rc = unlinkat(dir, "BOOT_FAIL.CNT", 0);
    if (!rc || errno == ENOENT) rc = fsync(dir);
    if (close(dir)) return -1;
    return rc;
}

static int arm_boot_next(void) {
    int fd = open(NEXT, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    ssize_t count = write(fd, boot_next, sizeof(boot_next));
    int rc = close(fd);
    if (count == sizeof(boot_next) && !rc && !read_exact(NEXT, boot_next, sizeof(boot_next)))
        return 0;
    /* PID 1 is the only writer. Remove only our exclusively created entry. */
    if (unlink(NEXT) && errno != ENOENT) perror("rollback BootNext");
    errno = EIO;
    return -1;
}

static int write_verified(const struct fb_payload *payload) {
    size_t size = sizeof(*payload) + payload->packed_size;
    struct statvfs space;
    /* Only TEMPORARY can survive an interrupted write. Never replace a pending request. */
    if (unlink(TEMPORARY) && errno != ENOENT) return -1;
    if (statvfs(DIRECTORY, &space)) return -1;
    if (space.f_bavail * space.f_frsize < size + 65536) {
        errno = ENOSPC;
        return -1;
    }
    int fd = open(TEMPORARY, O_CREAT | O_EXCL | O_CLOEXEC | O_WRONLY, 0600);
    if (fd < 0) return -1;
    size_t done = 0;
    while (done < size) {
        ssize_t n = write(fd, (const uint8_t *)payload + done, size - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        done += n;
    }
    int ok = done == size && !fsync(fd);
    if (ok) posix_fadvise(fd, 0, size, POSIX_FADV_DONTNEED);
    if (close(fd) < 0 || !ok) return -1;
    return read_exact(TEMPORARY, payload, size);
}

static int publish(const struct fb_payload *payload, enum route route, char *error, size_t cap) {
    if (write_verified(payload)) {
        snprintf(error, cap, "ESP stage: %s", strerror(errno));
        goto fail;
    }
    if (route == DUALBOOT && arm_boot_next()) {
        snprintf(error, cap, "BootNext: %s", strerror(errno));
        goto fail;
    }
    /* Publication is the commit point. Even a lost final OKAY must lead to
     * the same one-shot handoff. A .TMP file alone is never executable. */
    if (renameat2(AT_FDCWD, TEMPORARY, AT_FDCWD, REQUEST, RENAME_NOREPLACE)) {
        snprintf(error, cap, "ESP publish: %s", strerror(errno));
        if (route == DUALBOOT && unlink(NEXT)) perror("rollback BootNext");
        goto fail;
    }
    sync();
    return 0;
fail:
    if (unlink(TEMPORARY) && errno != ENOENT) perror("remove staged kernel");
    return -1;
}

int prepare_boot(void *user, const uint8_t *data, size_t size, fb_info_fn info,
                 void *info_ctx, char *error, size_t capacity) {
    (void)user;
    const uint8_t *kernel;
    size_t length;
    if (fb_boot_image(data, size, &kernel, &length, error, capacity)) return -1;
    if (length > FB_KERNEL_LIMIT) {
        snprintf(error, capacity, "DarwinBoot kernel limit is 256 MiB");
        return -1;
    }
    enum route route = select_route();
    if (route == UNAVAILABLE) {
        snprintf(error, capacity, "check Boot000A and existing BootNext");
        return -1;
    }
    if (!access(REQUEST, F_OK) || errno != ENOENT) {
        snprintf(error, capacity, "outstanding ESP boot request");
        return -1;
    }
    info(info_ctx, "Preparing one-shot XNU boot");
    int bound = LZ4_compressBound((int)length);
    struct fb_payload *payload = malloc(sizeof(*payload) + bound);
    if (!payload) {
        snprintf(error, capacity, "no compression buffer");
        return -1;
    }
    int result = -1;
    payload->magic = FB_PAYLOAD_MAGIC;
    payload->kernel_size = length;
    payload->kernel_crc32 = crc32_z(0, kernel, length);
    if (getrandom(&payload->request_id, sizeof(payload->request_id), GRND_NONBLOCK) !=
        sizeof(payload->request_id)) {
        snprintf(error, capacity, "no boot request ID");
        goto out;
    }
    int packed = LZ4_compress_default((const char *)kernel, (char *)payload->packed, length, bound);
    if (packed <= 0 || packed > (int)FB_KERNEL_LIMIT) {
        snprintf(error, capacity, "cannot compress within boot limit");
        goto out;
    }
    payload->packed_size = packed;
    char status[96];
    snprintf(status, sizeof(status), "id=%08x kernel=%u crc32=%08x lz4=%u",
             payload->request_id, payload->kernel_size, payload->kernel_crc32, payload->packed_size);
    fprintf(stderr, "boot download=%zu %s\n", size, status);
    info(info_ctx, status);
    result = publish(payload, route, error, capacity);
    fprintf(stderr, "boot id=%08x %s\n", payload->request_id, result ? error : "published");
out:
    free(payload);
    return result;
}
