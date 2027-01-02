#define _GNU_SOURCE
#include "usb.h"
#include "../../loader/boot_log_reader.h"

#include <errno.h>
#include <fcntl.h>
#include <openssl/sha.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define INDEX_PATH ESP_MOUNT "/EFI/Q8B/CABLE.IDX"
#define READY_PATH ESP_MOUNT "/EFI/Q8B/CABLE.RDY"
#define SESSION_PATH ESP_MOUNT "/EFI/Q8B/CABLE.ID"
#define ROOT_BYTES (QCOM_MACOS_ROOT_BLOCKS * 4096ULL)
enum {
    CHUNK_BYTES = 8 << 20,
    CHUNK_COUNT = (ROOT_BYTES + CHUNK_BYTES - 1) / CHUNK_BYTES
};
_Static_assert(CHUNK_COUNT <= 10000, "four decimal digits required");

/* Keep progress across USB re-enumeration, never across a cold boot. */
static int system_fd = -1, index_fd = -1;
static unsigned next_chunk;
static enum esp_source selected;
static char session_id[33];
static uint8_t hashes[CHUNK_COUNT][SHA256_DIGEST_LENGTH];

void cable_close(void) {
    if (system_fd >= 0) close(system_fd);
    if (index_fd >= 0) close(index_fd);
    system_fd = index_fd = -1;
}

static int index_present(void) {
    struct stat opened, current;
    return index_fd >= 0 && !fstat(index_fd, &opened) && S_ISREG(opened.st_mode) &&
           opened.st_size == (off_t)sizeof(hashes) && !lstat(INDEX_PATH, &current) &&
           current.st_dev == opened.st_dev && current.st_ino == opened.st_ino;
}

void cable_init(int esp, enum esp_source source) {
    selected = source;
    index_fd = open(INDEX_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (index_fd < 0) return;
    int id = open(SESSION_PATH, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    ssize_t bytes = id < 0 ? -1 : read(id, session_id, sizeof(session_id));
    if (id >= 0) close(id);
    static const uint8_t expected[] = QCOM_MACOS_RECOVERY_SYSTEM_INDEX;
    uint8_t digest[SHA256_DIGEST_LENGTH];
    if (bytes == 32 && strspn(session_id, "0123456789abcdef") == 32 &&
        index_present() && pread(index_fd, hashes, sizeof(hashes), 0) == (ssize_t)sizeof(hashes) &&
        SHA256((const uint8_t *)hashes, sizeof(hashes), digest) && !memcmp(digest, expected, sizeof(digest)))
        system_fd = open_system_partition(esp, source);
    if (system_fd < 0) {
        session_id[0] = 0;
        fprintf(stderr, "Q8B cable rejected index or system partition\n");
        cable_close();
    }
}

int cable_variable(void *user, const char *key, char *value, size_t capacity) {
    (void)user;
    if (!strcmp(key, "Q8B-mode")) {
        snprintf(value, capacity, "%s", session_id[0] ? "cable" : "rescue");
    } else if (!strcmp(key, "Q8B-storage") && selected != ESP_UNAVAILABLE) {
        snprintf(value, capacity, "%s", selected == ESP_NVME ? "nvme" : "ufs");
    } else if (!strcmp(key, "Q8B-session") && session_id[0]) {
        snprintf(value, capacity, "%s", session_id);
    } else if (!strcmp(key, "Q8B-next") && session_id[0]) {
        snprintf(value, capacity, "%u", next_chunk);
    } else return 0;
    return 1;
}

static size_t chunk_size(unsigned chunk) {
    uint64_t remaining = ROOT_BYTES - (uint64_t)chunk * CHUNK_BYTES;
    return remaining < CHUNK_BYTES ? remaining : CHUNK_BYTES;
}

int cable_target(void *user, const char *name, const char **type, uint64_t *size) {
    (void)user;
    if (system_fd < 0 || next_chunk >= CHUNK_COUNT) return 0;
    char expected[16];
    snprintf(expected, sizeof(expected), "q8b-%04u", next_chunk);
    if (strcmp(name, expected) || !index_present()) return 0;
    if (type) *type = "raw";
    if (size) *size = chunk_size(next_chunk);
    return 1;
}

static int write_chunk(const uint8_t *data, size_t size) {
    off_t offset = (off_t)next_chunk * CHUNK_BYTES;
    size_t done = 0;
    while (done < size) {
        ssize_t n = pwrite(system_fd, data + done, size - done, offset + done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return -1;
        done += n;
    }
    return 0;
}

int flash_usb(void *user, const char *name, const uint8_t *data, size_t size,
              char *error, size_t capacity) {
    if (fb_is_esp_file_target(name))
        return flash_esp(user, name, data, size, error, capacity);
    uint64_t expected;
    if (!cable_target(user, name, NULL, &expected) || size != expected) {
        snprintf(error, capacity, "invalid cable block or length");
        return -1;
    }
    uint8_t digest[SHA256_DIGEST_LENGTH];
    if (!SHA256(data, size, digest) || memcmp(digest, hashes[next_chunk], sizeof(digest))) {
        snprintf(error, capacity, "SHA256 mismatch");
        return -1;
    }
    if (write_chunk(data, size)) {
        snprintf(error, capacity, "system write failed");
        return -1;
    }
    if (next_chunk + 1 == CHUNK_COUNT) {
        /* A failed writeback may refer to any earlier buffered chunk. */
        if (fsync(system_fd)) {
            snprintf(error, capacity, "system sync failed, restart from 0000");
            next_chunk = 0;
            return -1;
        }
        if (!index_present() || rename(INDEX_PATH, READY_PATH)) {
            snprintf(error, capacity, "cable rename failed");
            return -1;
        }
        /* The host may reconnect on another bus speed. Retain the receipt
         * in memory until reboot, and retire its on-disk copy with IDX. */
        int rc = unlink(SESSION_PATH);
        if (syncfs(index_fd)) rc = -1;
        cable_close();
        if (rc) {
            snprintf(error, capacity, "ESP sync failed, check CABLE.RDY");
            return -1;
        }
    }
    next_chunk++;
    return 0;
}
