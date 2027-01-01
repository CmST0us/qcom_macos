// SPDX-License-Identifier: BSD-2-Clause-Patent
// First installation only. The file lab publishes a new raw image after a clean
// read-only pass. A failed device run revokes this boot's initialization grant.
#define _DARWIN_C_SOURCE 1
#include "q8b_recovery_data.h"
#include "../package/Q8BRecoveryProgress.h"

#include <CommonCrypto/CommonDigest.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOBSD.h>
#include <IOKit/IOKitLib.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <fts.h>
#include <inttypes.h>
#include <limits.h>
#include <paths.h>
#include <removefile.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/acl.h>
#include <sys/disk.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <sys/xattr.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#define TEMPLATE "/System/Library/Templates/Data"
#define RAM_DATA "/System/Volumes/Data"
#define LOCAL_USERS "private/var/db/dslocal/nodes/Default/users/"
#define NEWFS "/sbin/newfs_apfs"
#define FSCK "/sbin/fsck_apfs"
#define MOUNT "/sbin/mount_apfs"
#define HDIUTIL "/usr/bin/hdiutil"
#define SHUTDOWN "/sbin/shutdown"

static volatile sig_atomic_t interrupted;
static io_service_t progress_transport;

// /dev/console goes to the display. The Recovery kernel also exposes a
// bounded TX-only status channel on the parent of the verified root.
static void progress(const char *stage, uint32_t value)
{
    if (!progress_transport) return;
    int saved = errno;
    for (size_t i = 0; i < Q8B_RECOVERY_STAGE_COUNT; ++i) {
        if (strcmp(q8b_recovery_stages[i], stage)) continue;
        uint64_t event = ((uint64_t)i << 32) | value;
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &event);
        if (number) {
            IORegistryEntrySetCFProperty(progress_transport, CFSTR("Q8BRecoveryProgress"), number);
            CFRelease(number);
        }
        break;
    }
    errno = saved;
}

static void cancel(int signo)
{
    interrupted = signo;
}

static bool join(char out[PATH_MAX], const char *dir, const char *name)
{
    int n = snprintf(out, PATH_MAX, "%s%s%s", dir, *name ? "/" : "", name);
    if (n >= 0 && n < PATH_MAX) return true;
    errno = ENAMETOOLONG;
    return false;
}

static bool read_exact(int fd, void *buf, size_t size, off_t offset)
{
    size_t done = 0;
    while (done < size) {
        ssize_t n = pread(fd, (char *)buf + done, size - done, offset + done);
        if (n < 0 && errno == EINTR && !interrupted) continue;
        if (n <= 0) return false;
        done += n;
    }
    return true;
}

static bool all_zero(const void *buf, size_t len)
{
    return len == 0 || (!*(const unsigned char *)buf && !memcmp(buf, (const char *)buf + 1, len - 1));
}

// A zeroed first sector alone cannot distinguish a blank disk from a damaged
// container. On real media admit only an entirely blank Data window.
static bool blank_window(int fd, uint64_t bytes)
{
    const size_t chunk = 1U << 20;
    void *buffer = NULL;
    if (posix_memalign(&buffer, Q8B_BLOCK, chunk)) return false;
    unsigned char *buf = buffer;
    bool blank = true;
    for (uint64_t pos = 0; pos < bytes; pos += chunk) {
        size_t len = bytes - pos < chunk ? bytes - pos : chunk;
        if (interrupted || !read_exact(fd, buf, len, pos)) {
            fprintf(stderr, "q8b-data stage=blank-read offset=%" PRIu64 " errno=%d\n", pos, errno);
            blank = false;
            break;
        }
        if (!all_zero(buf, len)) {
            fprintf(stderr, "q8b-data stage=nonempty-window offset=%" PRIu64 " action=recover\n", pos);
            errno = EEXIST;
            blank = false;
            break;
        }
        if ((pos + len) % (UINT64_C(8) << 30) == 0 || pos + len == bytes) {
            progress("blank-window", (uint32_t)((pos + len) / Q8B_BLOCK));
            fprintf(stderr, "q8b-data stage=blank-window scanned=%" PRIu64 " bytes=%" PRIu64 "\n",
                    pos + len, bytes);
        }
    }
    free(buf);
    return blank;
}

// APFS is little-endian. Use byte offsets from scripts/lib/apfs_partition.py
// instead of relying on private SDK structs or unaligned loads.
static uint32_t u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

static uint64_t u64(const uint8_t *p)
{
    uint64_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

struct sums { uint64_t low, high; };

static void add_words(struct sums *sums, const uint8_t *page, size_t start)
{
    for (size_t i = start; i < Q8B_BLOCK; i += 4) {
        sums->low += u32(page + i);
        sums->high += sums->low;
    }
    sums->low %= UINT32_MAX;
    sums->high %= UINT32_MAX;
}

static bool checksum(struct sums sums, const uint8_t *page)
{
    uint32_t low = UINT32_MAX - (sums.low + sums.high) % UINT32_MAX;
    return u32(page) == low && u32(page + 4) == UINT32_MAX - (sums.low + low) % UINT32_MAX;
}

static bool valid_block(const uint8_t *page, uint64_t oid, uint32_t type)
{
    struct sums sums = {0};
    add_words(&sums, page, 8);
    return u64(page + 8) == oid && u64(page + 16) && u32(page + 24) == type &&
           !u32(page + 28) && checksum(sums, page);
}

static bool checkpoint_objects(int fd, const uint8_t *nx, const uint8_t *map)
{
    uint32_t capacity = u32(nx + 108), start = u32(nx + 144), used = u32(nx + 148);
    uint64_t base = u64(nx + 120), xid = u64(nx + 16);
    uint32_t count = u32(map + 36);
    if (start >= capacity || !used || used > capacity || used > (512U << 20) / Q8B_BLOCK ||
        u32(nx + 132) != (start + used) % capacity || u32(map + 32) != 1 ||
        !count || count > (Q8B_BLOCK - 40) / 40) return false;

    bool spaceman = false, reaper = false;
    uint32_t covered = 0;
    for (uint32_t i = 0; i < count; ++i) {
        const uint8_t *entry = map + 40 + i * 40;
        uint32_t type = u32(entry), size = u32(entry + 8), span = size / Q8B_BLOCK;
        uint64_t oid = u64(entry + 24);
        if (type >> 16 != 0x8000 || !oid || u32(entry + 12) || u64(entry + 16) ||
            size % Q8B_BLOCK || !span || span > used - covered ||
            u64(entry + 32) != base + (start + covered) % capacity) return false;
        for (uint32_t j = 0; j < i; ++j)
            if (u64(map + 40 + j * 40 + 24) == oid) return false;
        if (oid == u64(nx + 152) && type == 0x80000005 && !u32(entry + 4)) spaceman = true;
        else if (span != 1) return false;
        if (oid == u64(nx + 168) && type == 0x80000011 && !u32(entry + 4)) reaper = true;
        struct sums sums = {0};
        uint8_t head[Q8B_BLOCK], tail[Q8B_BLOCK];
        for (uint32_t j = 0; j < span; ++j) {
            uint8_t *page = j ? tail : head;
            uint64_t addr = base + (start + covered++) % capacity;
            if (!read_exact(fd, page, Q8B_BLOCK, addr * Q8B_BLOCK)) return false;
            add_words(&sums, page, j ? 0 : 8);
        }
        if (u64(head + 8) != oid || u64(head + 16) != xid ||
            memcmp(head + 24, entry, 8) || !checksum(sums, head)) return false;
    }
    return covered == used && spaceman && reaper;
}

static bool checkpoint(int fd, uint64_t bytes)
{
    const uint32_t nx_type = 0x80000001, map_type = 0x4000000c;
    uint8_t nx[Q8B_BLOCK], page[Q8B_BLOCK], copy[Q8B_BLOCK], map[Q8B_BLOCK];
    if (!valid_size(bytes) || !read_exact(fd, nx, sizeof(nx), 0) || !valid_block(nx, 1, nx_type))
        return false;
    uint64_t blocks = bytes / Q8B_BLOCK, xid = u64(nx + 16);
    uint64_t base = u64(nx + 112), data = u64(nx + 120);
    uint32_t count = u32(nx + 104), capacity = u32(nx + 108);
    if (memcmp(nx + 32, "NXSB", 4) || u32(nx + 36) != Q8B_BLOCK || u64(nx + 40) != blocks ||
        all_zero(nx + 72, 16) || u64(nx + 96) != xid + 1 ||
        u64(nx + 184) < 1024 || u64(nx + 184) >= u64(nx + 88) ||
        !all_zero(nx + 192, 984 - 192) || !all_zero(nx + 1296, 16) ||
        !base || base >= blocks || count < 2 || count > 4096 || count > blocks - base ||
        !data || data >= blocks || !capacity || (capacity >> 31) || capacity > blocks - data ||
        (base + count > data && data + capacity > base)) return false;

    uint64_t map_addr = 0, copy_addr = 0;
    for (uint64_t addr = base; addr < base + count; ++addr) {
        if (!read_exact(fd, page, sizeof(page), addr * Q8B_BLOCK)) return false;
        if (all_zero(page, sizeof(page))) continue;
        uint32_t type = u32(page + 24);
        bool superblock = type == nx_type;
        if ((!superblock && type != map_type) || !valid_block(page, superblock ? 1 : addr, type) ||
            u64(page + 16) > xid) return false;
        if (u64(page + 16) != xid) continue;
        uint64_t *slot = superblock ? &copy_addr : &map_addr;
        if (*slot) return false;
        *slot = addr;
        memcpy(superblock ? copy : map, page, sizeof(page));
    }
    if (!copy_addr || !map_addr || memcmp(nx + 8, copy + 8, 120) ||
        memcmp(nx + 152, copy + 152, 984 - 152) ||
        (!all_zero(nx + 128, 24) && memcmp(nx + 128, copy + 128, 24))) return false;
    uint32_t index = u32(copy + 136);
    return index < count && u32(copy + 140) == 2 && map_addr == base + index &&
           copy_addr == base + (index + 1) % count && u32(copy + 128) == (index + 2) % count &&
           checkpoint_objects(fd, copy, map);
}

static bool starts(const char *path, const char *prefix)
{
    return !strncmp(path, prefix, strlen(prefix));
}

static bool system_link(const char *name, mode_t mode)
{
    if (S_ISDIR(mode))
        return !strcmp(name, "Library/Apple") || !strcmp(name, "Library/Application Support/Apple") ||
               !strcmp(name, "Library/Documentation") || !strcmp(name, "Library/WebServer");
    return S_ISREG(mode) && !starts(name, "private/") && !starts(name, "Users/") &&
           !starts(name, "Library/Preferences/") && !starts(name, "Library/Keychains/");
}

static CFDictionaryRef read_plist(const char *path)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (fd < 0) return NULL;
    struct stat st;
    CFPropertyListRef plist = NULL;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= 1 << 20) {
        CFMutableDataRef data = CFDataCreateMutable(NULL, st.st_size);
        if (data) {
            CFDataSetLength(data, st.st_size);
            if (read_exact(fd, CFDataGetMutableBytePtr(data), st.st_size, 0))
                plist = CFPropertyListCreateWithData(NULL, data, kCFPropertyListImmutable, NULL, NULL);
            CFRelease(data);
        }
    }
    close(fd);
    if (plist && CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return NULL;
    }
    return plist;
}

static bool system_template(void)
{
    struct statfs fs;
    struct stat st;
    if (geteuid() || lstat(TEMPLATE, &st) || !S_ISDIR(st.st_mode) || st.st_uid != 0 ||
        statfs(TEMPLATE, &fs) || !(fs.f_flags & MNT_RDONLY) || strcmp(fs.f_fstypename, "apfs") ||
        strcmp(fs.f_mntonname, "/") || access("/usr/share/firmlinks", R_OK) ||
        access("/sbin/launchd", X_OK)) return false;
    CFDictionaryRef version = read_plist("/System/Library/CoreServices/SystemVersion.plist");
    if (!version) return false;
    CFTypeRef build = CFDictionaryGetValue(version, CFSTR("ProductBuildVersion"));
    bool ok = build && CFEqual(build, CFSTR("26C5035r"));
    CFRelease(version);
    return ok;
}

static bool system_user(const char *path)
{
    CFDictionaryRef record = read_plist(path);
    if (!record) return false;
    CFArrayRef uids = CFDictionaryGetValue(record, CFSTR("uid"));
    bool ok = false;
    if (uids && CFGetTypeID(uids) == CFArrayGetTypeID() && CFArrayGetCount(uids) == 1 &&
        !CFDictionaryContainsKey(record, CFSTR("ShadowHashData"))) {
        CFStringRef uid = CFArrayGetValueAtIndex(uids, 0);
        char text[24];
        if (CFGetTypeID(uid) == CFStringGetTypeID() &&
            CFStringGetCString(uid, text, sizeof(text), kCFStringEncodingASCII)) {
            char *end;
            long number = strtol(text, &end, 10);
            ok = *text && !*end && number >= -2 && number < 501;
        }
    }
    CFRelease(record);
    return ok;
}

static bool clean_entry(const char *name, FTSENT *e)
{
    if (!strcasecmp(name, ".fseventsd") || !strcasecmp(name, ".Spotlight-V100")) return false;
    static const char *const markers[] = {
        ".AppleSetupDone", ".skipbuddy", "ShadowHashData", "SkipSetupItems",
        "kcpassword", "AutoLoginUser", "com.apple.SetupAssistant.managed.plist"
    };
    for (size_t i = 0; i < sizeof(markers) / sizeof(markers[0]); ++i)
        if (!strcasecmp(e->fts_name, markers[i])) return false;
    if (starts(name, "Users/") && !strchr(name + 6, '/') &&
        strcmp(name, "Users/Shared") && strcmp(name, "Users/.localized")) return false;
    if (starts(name, LOCAL_USERS))
        return e->fts_info == FTS_F && !strchr(name + strlen(LOCAL_USERS), '/') &&
               system_user(e->fts_path);
    return true;
}

static bool same_acl(const char *a, const char *b)
{
    errno = 0;
    acl_t left = acl_get_link_np(a, ACL_TYPE_EXTENDED);
    if (!left && errno != ENOENT) return false;
    errno = 0;
    acl_t right = acl_get_link_np(b, ACL_TYPE_EXTENDED);
    bool equal = !left && !right && errno == ENOENT;
    if (left && right) {
        ssize_t size = acl_size(left);
        if (size > 0 && size == acl_size(right)) {
            void *x = calloc(1, size), *y = calloc(1, size);
            equal = x && y && acl_copy_ext(x, left, size) == size &&
                    acl_copy_ext(y, right, size) == size && !memcmp(x, y, size);
            free(x);
            free(y);
        }
    }
    if (left) acl_free(left);
    if (right) acl_free(right);
    return equal;
}

static bool same_xattrs(const char *a, const char *b)
{
    const int flags = XATTR_NOFOLLOW | XATTR_SHOWCOMPRESSION;
    ssize_t len = listxattr(a, NULL, 0, flags);
    if (len < 0 || listxattr(b, NULL, 0, flags) != len) return false;
    if (!len) return true;
    char *names = malloc(len);
    bool ok = names && listxattr(a, names, len, flags) == len;
    for (char *key = names; ok && key < names + len; key += strlen(key) + 1) {
        ssize_t size = getxattr(a, key, NULL, 0, 0, flags);
        if (size < 0 || getxattr(b, key, NULL, 0, 0, flags) != size) {
            ok = false;
            break;
        }
        if (!size) continue;
        void *x = malloc(size), *y = malloc(size);
        ok = x && y && getxattr(a, key, x, size, 0, flags) == size &&
             getxattr(b, key, y, size, 0, flags) == size && !memcmp(x, y, size);
        free(x);
        free(y);
    }
    free(names);
    return ok;
}

static bool same_data(const char *a, const char *b, off_t size)
{
    int left = open(a, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    if (left < 0) return false;
    int right = open(b, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
    bool equal = right >= 0;
    char x[16384], y[16384];
    for (off_t pos = 0; equal && pos < size; pos += sizeof(x)) {
        size_t len = (uint64_t)(size - pos) < sizeof(x) ? (size_t)(size - pos) : sizeof(x);
        equal = read_exact(left, x, len, pos) && read_exact(right, y, len, pos) && !memcmp(x, y, len);
    }
    close(left);
    if (right >= 0) close(right);
    return equal;
}

static bool verify_entry(FTSENT *e, const char *dest, const char *target)
{
    const struct stat *src = e->fts_statp;
    struct stat dst;
    if (lstat(dest, &dst) || dst.st_uid != src->st_uid || dst.st_gid != src->st_gid) return false;
    char link[PATH_MAX];
    if (target) {
        ssize_t len = readlink(dest, link, sizeof(link));
        return S_ISLNK(dst.st_mode) && (dst.st_mode & 07777) == 0755 &&
               len == (ssize_t)strlen(target) && !memcmp(link, target, len);
    }
    if (src->st_mode != dst.st_mode || ((src->st_flags ^ dst.st_flags) & UF_SETTABLE) ||
        !same_acl(e->fts_path, dest) || !same_xattrs(e->fts_path, dest)) return false;
    if (S_ISDIR(src->st_mode)) return true;
    if (src->st_size != dst.st_size) return false;
    if (S_ISREG(src->st_mode)) return same_data(e->fts_path, dest, src->st_size);
    char original[PATH_MAX];
    ssize_t len = readlink(e->fts_path, original, sizeof(original));
    return len > 0 && len < (ssize_t)sizeof(original) &&
           readlink(dest, link, sizeof(link)) == len && !memcmp(original, link, len);
}

static bool copy_entry(FTSENT *e, const char *dest, const char *target)
{
    const struct stat *st = e->fts_statp;
    if (target) return !symlink(target, dest) && !lchown(dest, st->st_uid, st->st_gid);
    if (e->fts_info == FTS_D) return !e->fts_level || !mkdir(dest, 0700);
    // Set directory ACLs and restrictive modes after installing all children.
    copyfile_flags_t flags = e->fts_info == FTS_DP ? COPYFILE_METADATA : COPYFILE_ALL | COPYFILE_EXCL;
    return !copyfile(e->fts_path, dest, NULL, flags | COPYFILE_NOFOLLOW);
}

enum tree_action { PREFLIGHT, RESTORE, VERIFY, COUNT };

// Traverse physically, keep signed bundles as single links, and require exact
// cardinality on the destination so extra accounts/files cannot pass verification.
static bool visit_tree(char *root, const char *mount, enum tree_action action, size_t *count)
{
    char *paths[] = {root, NULL};
    FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
    if (!tree) return false;
    size_t prefix = strlen(root);
    size_t found = 0;
    bool shared = false, ok = false;
    dev_t device = 0;
    FTSENT *e;
    for (;;) {
        errno = 0;
        e = fts_read(tree);
        if (!e) {
            ok = !errno && (action == COUNT || shared);
            break;
        }
        if (interrupted || (e->fts_info != FTS_D && e->fts_info != FTS_DP && e->fts_info != FTS_F &&
                            e->fts_info != FTS_SL && e->fts_info != FTS_SLNONE)) break;
        if (!found && e->fts_info != FTS_D) break;
        if (!e->fts_level) device = e->fts_statp->st_dev;
        if (device != e->fts_statp->st_dev) break;
        const char *name = e->fts_path + prefix + (e->fts_level ? 1 : 0);
        bool linked = action != COUNT && system_link(name, e->fts_statp->st_mode);
        if (e->fts_info == FTS_DP) {
            if (linked || action != RESTORE) continue;
        } else {
            ++found;
            if (action == COUNT) continue;
            if (strpbrk(name, "\r\n") || !clean_entry(name, e)) break;
            if (!strcmp(name, "Users/Shared") && e->fts_info == FTS_D) shared = true;
            if (linked && e->fts_info == FTS_D && fts_set(tree, e, FTS_SKIP)) break;
        }
        if (action == PREFLIGHT) continue;
        char dest[PATH_MAX], target[PATH_MAX];
        if (!join(dest, mount, name) || (linked && !join(target, TEMPLATE, name))) break;
        if (action == RESTORE && !copy_entry(e, dest, linked ? target : NULL)) break;
        if (action == VERIFY && !verify_entry(e, dest, linked ? target : NULL)) break;
    }
    if (!ok) fprintf(stderr, "template entry=%s errno=%d\n", e ? e->fts_path : "Users/Shared", errno);
    if (fts_close(tree)) ok = false;
    *count = found;
    return ok;
}

static bool verify_template(char *source, char *mount)
{
    size_t expected, actual;
    if (!visit_tree(source, mount, VERIFY, &expected) || !visit_tree(mount, NULL, COUNT, &actual))
        return false;
    if (actual == expected) return true;
    fprintf(stderr, "template entries expected=%zu actual=%zu\n", expected, actual);
    return false;
}

// Reproduce apfs_partition._check_template from the visible tree. New APFS
// files use zero-padded 4 KiB extents. Compressed files store an inline
// decmpfs attribute and, for type 8, a separate resource fork.
#define TEMPLATE_DIGEST "1c69340c75ca59a9912b96ac16112bdd37a7f602ce4b6844c22a946531f509c3"

static bool nfd(const char *text, char out[PATH_MAX])
{
    CFMutableStringRef value = CFStringCreateMutable(NULL, 0);
    if (!value) return false;
    CFStringAppendCString(value, text, kCFStringEncodingUTF8);
    CFStringNormalize(value, kCFStringNormalizationFormD);
    bool ok = CFStringGetCString(value, out, PATH_MAX, kCFStringEncodingUTF8);
    CFRelease(value);
    return ok && *out;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void append_hash(CC_SHA256_CTX *tree, CC_SHA256_CTX *content)
{
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(hash, content);
    CC_SHA256_Update(tree, hash, sizeof(hash));
}

static bool hash_regular(CC_SHA256_CTX *tree, const char *path, const struct stat *st)
{
    CC_SHA256_CTX data, compression, resource;
    CC_SHA256_Init(&data);
    CC_SHA256_Init(&compression);
    CC_SHA256_Init(&resource);
    uint8_t page[Q8B_BLOCK];
    if (!(st->st_flags & UF_COMPRESSED)) {
        int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW_ANY);
        if (fd < 0) return false;
        bool ok = true;
        for (off_t pos = 0; pos < st->st_size; pos += Q8B_BLOCK) {
            off_t remaining = st->st_size - pos;
            size_t n = remaining < Q8B_BLOCK ? remaining : Q8B_BLOCK;
            memset(page, 0, sizeof(page));
            if (!read_exact(fd, page, n, pos)) {
                ok = false;
                break;
            }
            CC_SHA256_Update(&data, page, sizeof(page));
        }
        close(fd);
        if (!ok) return false;
    } else {
        const int flags = XATTR_NOFOLLOW | XATTR_SHOWCOMPRESSION;
        ssize_t n = getxattr(path, "com.apple.decmpfs", page, sizeof(page), 0, flags);
        if (n < 16) return false;
        uint16_t header[] = {2, (uint16_t)n};
        CC_SHA256_Update(&compression, header, sizeof(header));
        CC_SHA256_Update(&compression, page, (CC_LONG)n);
        ssize_t size = getxattr(path, XATTR_RESOURCEFORK_NAME, NULL, 0, 0, flags);
        if ((size < 0 && errno != ENOATTR) || size > (512 << 20)) return false;
        for (ssize_t pos = 0; pos < size; pos += Q8B_BLOCK) {
            memset(page, 0, sizeof(page));
            n = getxattr(path, XATTR_RESOURCEFORK_NAME, page, sizeof(page), (uint32_t)pos, flags);
            if (n != (size - pos < Q8B_BLOCK ? size - pos : Q8B_BLOCK)) return false;
            CC_SHA256_Update(&resource, page, sizeof(page));
        }
    }
    append_hash(tree, &data);
    append_hash(tree, &compression);
    append_hash(tree, &resource);
    return true;
}

static bool hash_entry(CC_SHA256_CTX *tree, const char *root, const char *name, bool project)
{
    char path[PATH_MAX], target[PATH_MAX] = {0}, link[PATH_MAX];
    struct stat st;
    if (!join(path, root, name) || lstat(path, &st)) return false;
    if (project && system_link(name, st.st_mode)) {
        if (!join(target, TEMPLATE, name)) return false;
        st.st_mode = S_IFLNK | 0755;
    } else if (S_ISLNK(st.st_mode)) {
        ssize_t len = readlink(path, link, sizeof(link));
        if (len <= 0 || len >= (ssize_t)sizeof(link)) return false;
        link[len] = 0;
        if (!nfd(link, target)) return false;
    }
    CC_SHA256_Update(tree, name, (CC_LONG)strlen(name) + 1);
    CC_SHA256_Update(tree, &st.st_uid, sizeof(st.st_uid));
    CC_SHA256_Update(tree, &st.st_gid, sizeof(st.st_gid));
    CC_SHA256_Update(tree, &st.st_mode, sizeof(st.st_mode));
    CC_SHA256_Update(tree, target, (CC_LONG)strlen(target) + 1);
    return !S_ISREG(st.st_mode) || hash_regular(tree, path, &st);
}

static bool template_digest(char *root, size_t count, bool project, char hex[65])
{
    char **names = calloc(count, sizeof(*names));
    if (!names) return false;
    char *paths[] = {root, NULL};
    FTS *tree = fts_open(paths, FTS_PHYSICAL | FTS_NOCHDIR | FTS_XDEV, NULL);
    size_t used = 0, prefix = strlen(root) + 1;
    bool ok = false;
    while (tree && !interrupted) {
        errno = 0;
        FTSENT *e = fts_read(tree);
        if (!e) {
            ok = !errno && used + 1 == count; // visit_tree includes the root.
            break;
        }
        if (!e->fts_level || e->fts_info == FTS_DP) continue;
        if (e->fts_info != FTS_D && e->fts_info != FTS_F && e->fts_info != FTS_SL &&
            e->fts_info != FTS_SLNONE) break;
        char name[PATH_MAX];
        if (used >= count || !nfd(e->fts_path + prefix, name)) break;
        if (project && e->fts_info == FTS_D && system_link(name, e->fts_statp->st_mode) &&
            fts_set(tree, e, FTS_SKIP)) break;
        names[used] = strdup(name);
        if (!names[used]) break;
        ++used;
    }
    if (tree) fts_close(tree);
    qsort(names, used, sizeof(*names), by_name);
    CC_SHA256_CTX digest;
    CC_SHA256_Init(&digest);
    for (size_t i = 0; i < used; ++i) {
        if (ok) ok = !interrupted && hash_entry(&digest, root, names[i], project);
        free(names[i]);
    }
    free(names);
    if (!ok) return false;
    uint8_t hash[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(hash, &digest);
    for (size_t i = 0; i < sizeof(hash); ++i) snprintf(hex + 2 * i, 3, "%02x", hash[i]);
    return true;
}

struct session {
    struct data_request request;
    char work[PATH_MAX], raw[PATH_MAX], mount[PATH_MAX], source[PATH_MAX];
    char store[64], volume[64], volume_uuid[64], discovered[48];
    struct stat backing;
    io_service_t provider;
    uint64_t store_id, attempt;
    pid_t tool_pid;
    bool attached, attach_succeeded, mounted, started, pinned;
};

static bool integer(CFDictionaryRef props, CFStringRef key, uint64_t *result)
{
    CFNumberRef value = CFDictionaryGetValue(props, key);
    int64_t n;
    if (!value || CFGetTypeID(value) != CFNumberGetTypeID() || CFNumberIsFloatType(value) ||
        !CFNumberGetValue(value, kCFNumberSInt64Type, &n) || n < 0) return false;
    *result = n;
    return true;
}

static bool string_value(CFDictionaryRef props, CFStringRef key, char *out, size_t len)
{
    CFStringRef value = CFDictionaryGetValue(props, key);
    return value && CFGetTypeID(value) == CFStringGetTypeID() &&
           CFStringGetCString(value, out, len, kCFStringEncodingASCII) &&
           (CFIndex)strlen(out) == CFStringGetLength(value);
}

static io_service_t parent(io_service_t child)
{
    io_service_t result = IO_OBJECT_NULL;
    if (child) IORegistryEntryGetParentEntry(child, kIOServicePlane, &result);
    return result;
}

static io_service_t only_child(io_service_t root, const char *class_name)
{
    io_iterator_t iter;
    if (IORegistryEntryCreateIterator(root, kIOServicePlane, kIORegistryIterateRecursively, &iter))
        return IO_OBJECT_NULL;
    io_service_t child, result = IO_OBJECT_NULL;
    while ((child = IOIteratorNext(iter))) {
        io_name_t name;
        if (!IOObjectGetClass(child, name) && !strcmp(name, class_name)) {
            if (result) {
                IOObjectRelease(result);
                IOObjectRelease(child);
                result = IO_OBJECT_NULL;
                break;
            }
            result = child;
        } else IOObjectRelease(child);
    }
    if (!IOIteratorIsValid(iter) && result) {
        IOObjectRelease(result);
        result = IO_OBJECT_NULL;
    }
    IOObjectRelease(iter);
    return result;
}

static bool own_file(const struct session *s)
{
    struct stat st;
    return !lstat(s->raw, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
           st.st_dev == s->backing.st_dev && st.st_ino == s->backing.st_ino &&
           st.st_uid == geteuid() && st.st_size == (off_t)s->request.bytes;
}

// Match the new file's exact image-path bytes. Never select a disk by number,
// "last attached", automatic mount point, or a volume label.
static io_service_t image_store(const struct session *s, bool *absent)
{
    *absent = false;
    if (!own_file(s)) return IO_OBJECT_NULL;
    CFMutableDictionaryRef match = IOServiceMatching("IOHDIXHDDriveOutKernel");
    if (!match) return IO_OBJECT_NULL;
    CFDataRef path = CFDataCreate(NULL, (const UInt8 *)s->raw, strlen(s->raw));
    const void *key = CFSTR("image-path");
    CFDictionaryRef props = path ? CFDictionaryCreate(NULL, &key, (const void **)&path, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks) : NULL;
    if (path) CFRelease(path);
    if (!props) {
        CFRelease(match);
        return IO_OBJECT_NULL;
    }
    CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), props);
    CFRelease(props);
    io_iterator_t iter;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter)) return IO_OBJECT_NULL;
    // An empty match set can return KERN_SUCCESS with a null iterator.
    if (!iter) {
        *absent = true;
        return IO_OBJECT_NULL;
    }
    io_service_t drive = IOIteratorNext(iter), other = IOIteratorNext(iter);
    bool valid = IOIteratorIsValid(iter);
    *absent = valid && !drive && !other;
    io_service_t result = IO_OBJECT_NULL;
    if (valid && drive && !other) result = only_child(drive, "IOMedia");
    if (drive) IOObjectRelease(drive);
    if (other) IOObjectRelease(other);
    IOObjectRelease(iter);
    return result;
}

static bool device_node(CFDictionaryRef props, char path[64], bool whole)
{
    char name[48];
    uint64_t major_id, minor_id;
    if (!string_value(props, CFSTR(kIOBSDNameKey), name, sizeof(name)) ||
        !integer(props, CFSTR(kIOBSDMajorKey), &major_id) ||
        !integer(props, CFSTR(kIOBSDMinorKey), &minor_id)) return false;
    snprintf(path, 64, _PATH_DEV "%s", name);
    if (!whole) {
        size_t len = strlen(name);
        if (len < 7 || strcmp(name + len - 2, "s1")) return false;
        name[len - 2] = 0;
    }
    struct stat st;
    return whole_disk_name(name) && !lstat(path, &st) && S_ISBLK(st.st_mode) &&
           (uint64_t)major(st.st_rdev) == major_id && (uint64_t)minor(st.st_rdev) == minor_id;
}

static bool recovery_grant(struct session *s, io_service_t provider, struct data_window *window)
{
    if (s->provider && !IOObjectIsEqualTo(s->provider, provider)) return false;
    CFMutableDictionaryRef props;
    if (IORegistryEntryCreateCFProperties(provider, &props, NULL, 0)) return false;
    window->authorized = CFDictionaryGetValue(props, CFSTR("Q8BRecoveryInitialize")) == kCFBooleanTrue;
    bool ok = integer(props, CFSTR("Q8BRecoveryFirstBlock"), &window->first) &&
              integer(props, CFSTR("Q8BRecoveryBlockCount"), &window->blocks) &&
              allowed_window(&s->request, window);
    CFRelease(props);
    return ok;
}

static bool store_matches(struct session *s, io_service_t media, bool fresh, bool readonly)
{
    CFMutableDictionaryRef props;
    if (!IOObjectConformsTo(media, "IOMedia") ||
        IORegistryEntryCreateCFProperties(media, &props, NULL, 0)) return false;
    io_service_t driver = parent(media), provider = parent(driver);
    io_name_t class_name;
    char path[64];
    struct data_window w = {
        .driver = class_name, .bsd = path + strlen(_PATH_DEV),
        .whole = CFDictionaryGetValue(props, CFSTR("Whole")) == kCFBooleanTrue,
        .writable = CFDictionaryGetValue(props, CFSTR("Writable")) == kCFBooleanTrue,
        .idle = !fresh || (CFDictionaryGetValue(props, CFSTR("Leaf")) == kCFBooleanTrue &&
                           CFDictionaryGetValue(props, CFSTR("Open")) == kCFBooleanFalse),
    };
    bool ok = driver && provider && IOObjectConformsTo(driver, "IOBlockStorageDriver") &&
              IOObjectConformsTo(provider, "IOBlockStorageDevice") &&
              !IOObjectGetClass(provider, class_name) && w.whole && w.idle &&
              !IORegistryEntryGetRegistryEntryID(media, &w.registry_id) && w.registry_id &&
              (!s->store_id || s->store_id == w.registry_id) &&
              integer(props, CFSTR("Size"), &w.size) && w.size == s->request.bytes &&
              integer(props, CFSTR("Preferred Block Size"), &w.block_size) &&
              device_node(props, path, true);
    if (ok && s->request.image)
        ok = !strcmp(class_name, "IODiskImageBlockStorageDeviceOutKernel") &&
             (w.block_size == 512 || w.block_size == Q8B_BLOCK) &&
             CFDictionaryGetValue(props, CFSTR("Writable")) == (readonly ? kCFBooleanFalse : kCFBooleanTrue);
    else if (ok) ok = recovery_grant(s, provider, &w);
    if (ok) {
        s->store_id = w.registry_id;
        strlcpy(s->store, path, sizeof(s->store));
    }
    if (provider) IOObjectRelease(provider);
    if (driver) IOObjectRelease(driver);
    CFRelease(props);
    return ok;
}

static io_service_t resolve_store(struct session *s, bool fresh, bool readonly)
{
    io_service_t media;
    if (s->request.image) {
        bool absent;
        media = image_store(s, &absent);
    } else {
        CFMutableDictionaryRef match = IORegistryEntryIDMatching(s->request.registry_id);
        if (!match) return IO_OBJECT_NULL;
        media = IOServiceGetMatchingService(kIOMainPortDefault, match);
    }
    if (media && !store_matches(s, media, fresh, readonly)) {
        IOObjectRelease(media);
        return IO_OBJECT_NULL;
    }
    return media;
}

static bool volume_matches(struct session *s, io_service_t volume, bool readonly)
{
    CFMutableDictionaryRef props;
    if (IORegistryEntryCreateCFProperties(volume, &props, NULL, 0)) return false;
    uint64_t size, role;
    char name[32], uuid[64];
    bool ok = integer(props, CFSTR("Size"), &size) && size == s->request.bytes &&
              integer(props, CFSTR("RoleValue"), &role) && !role &&
              string_value(props, CFSTR("FullName"), name, sizeof(name)) && !strcmp(name, "Data") &&
              string_value(props, CFSTR("UUID"), uuid, sizeof(uuid)) && strlen(uuid) == 36 &&
              (!*s->volume_uuid || !strcmp(uuid, s->volume_uuid)) &&
              CFDictionaryGetValue(props, CFSTR("CaseSensitive")) == kCFBooleanFalse &&
              CFDictionaryGetValue(props, CFSTR("Writable")) == (readonly ? kCFBooleanFalse : kCFBooleanTrue) &&
              device_node(props, s->volume, false);
    if (ok) strlcpy(s->volume_uuid, uuid, sizeof(s->volume_uuid));
    CFRelease(props);
    return ok;
}

static bool find_volume(struct session *s, bool readonly)
{
    io_service_t media = resolve_store(s, false, readonly);
    if (!media) return false;
    bool ok = false;
    for (unsigned i = 0; i < 100 && !interrupted; ++i) {
        io_service_t volume = only_child(media, "AppleAPFSVolume");
        if (volume) {
            ok = volume_matches(s, volume, readonly);
            IOObjectRelease(volume);
            if (ok) break;
        }
        usleep(50000);
    }
    IOObjectRelease(media);
    return ok;
}

// Only a terminal wait status proves the tool has stopped using the volume.
static int wait_tool(struct session *s, int *status, uint64_t deadline, bool cancellable)
{
    for (;;) {
        pid_t child = waitpid(s->tool_pid, status, WNOHANG);
        if (child < 0 && errno != EINTR) return errno;
        if (child == s->tool_pid && (WIFEXITED(*status) || WIFSIGNALED(*status))) s->tool_pid = 0;
        if (cancellable && interrupted) return EINTR;
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        if (now >= deadline) return ETIMEDOUT;
        if (!s->tool_pid) return 0;
        uint64_t remaining_us = (deadline - now + 999) / 1000;
        usleep(remaining_us < 100000 ? (useconds_t)remaining_us : 100000);
    }
}

static bool run_tool(struct session *s, char *const argv[], unsigned timeout)
{
    char temp[PATH_MAX + 8];
    snprintf(temp, sizeof(temp), "TMPDIR=%s", s->work);
    char *const env[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", temp, NULL};
    // An interrupted image run can still detach its own, quiescent backing file.
    bool detach = s->request.image && !strcmp(argv[0], HDIUTIL) && !strcmp(argv[1], "detach");
    if (s->tool_pid || (interrupted && !detach)) {
        errno = s->tool_pid ? EBUSY : EINTR;
        return false;
    }
    uint64_t deadline = clock_gettime_nsec_np(CLOCK_MONOTONIC) + timeout * NSEC_PER_SEC;
    pid_t pid;
    int error = posix_spawn(&pid, argv[0], NULL, NULL, argv, env);
    if (error) {
        errno = error;
        return false;
    }
    int status;
    s->tool_pid = pid;
    error = wait_tool(s, &status, deadline, !detach);
    if (error) {
        if (s->tool_pid && (error == ETIMEDOUT || error == EINTR)) {
            kill(pid, SIGKILL);
            wait_tool(s, &status, clock_gettime_nsec_np(CLOCK_MONOTONIC) + NSEC_PER_SEC, false);
        }
        if (s->tool_pid) fprintf(stderr, "tool=%s unreaped=%d\n", argv[0], pid);
        errno = error;
        return false;
    }
    if (WIFEXITED(status) && !WEXITSTATUS(status)) return true;
    fprintf(stderr, "tool=%s status=%d\n", argv[0], status);
    errno = EIO;
    return false;
}

enum image_mode { FORMAT_RAW, CHECK_RAW, WRITE_TREE, READ_TREE, CLEAN_INDEX };

static bool attach_image(struct session *s, enum image_mode mode)
{
    if (!own_file(s) || s->attached) return false;
    char *args[16] = {HDIUTIL, "attach", "-quiet", "-imagekey", "diskimage-class=CRawDiskImage",
                      "-nobrowse", "-noautoopen", "-noautofsck"};
    size_t n = 8;
    if (mode == READ_TREE || mode == CHECK_RAW) args[n++] = "-readonly";
    if (mode != FORMAT_RAW && mode != CHECK_RAW) {
        args[n++] = "-owners";
        args[n++] = mode == CLEAN_INDEX ? "off" : "on";
        args[n++] = "-mountpoint";
        args[n++] = s->mount;
    } else args[n++] = "-nomount";
    args[n++] = s->raw;
    s->attached = true; // Even a failed attach can leave a matching service.
    s->attach_succeeded = run_tool(s, args, 90);
    return s->attach_succeeded;
}

static bool detach_image(struct session *s)
{
    if (!s->attached) return true;
    bool absent;
    io_service_t media = image_store(s, &absent);
    if (!media && !absent) return false;
    if (absent && s->attach_succeeded && !s->store_id) return false;
    if (media) {
        // Query the binding again even if mounting failed before volume discovery.
        bool ok = store_matches(s, media, false, false) || store_matches(s, media, false, true);
        IOObjectRelease(media);
        if (!ok || !run_tool(s, (char *[]){HDIUTIL, "detach", "-quiet", s->store, NULL}, 90)) return false;
        media = image_store(s, &absent);
        if (media) IOObjectRelease(media);
        if (!absent) return false;
    }
    s->attached = false;
    s->store_id = 0;
    return true;
}

static bool mount_matches(const struct session *s, bool readonly, bool ignore_ownership)
{
    struct statfs fs;
    return !statfs(s->mount, &fs) && !strcmp(fs.f_mntonname, s->mount) &&
           !strcmp(fs.f_mntfromname, s->volume) && !strcmp(fs.f_fstypename, "apfs") &&
           !!(fs.f_flags & MNT_IGNORE_OWNERSHIP) == ignore_ownership &&
           !!(fs.f_flags & MNT_RDONLY) == readonly;
}

static bool volume_unmounted(const struct session *s);

static bool mount_data(struct session *s, bool readonly)
{
    if (s->request.image) {
        if (!attach_image(s, readonly ? READ_TREE : WRITE_TREE) || !find_volume(s, readonly)) return false;
    } else {
        if (!find_volume(s, false) || !volume_unmounted(s)) return false;
        char *opts = readonly ? "ro,nobrowse,owners" : "rw,nobrowse,owners";
        s->mounted = true;
        if (!run_tool(s, (char *[]){MOUNT, "-o", opts, s->volume, s->mount, NULL}, 90)) return false;
    }
    return mount_matches(s, readonly, false);
}

static bool volume_unmounted(const struct session *s)
{
    struct statfs *mounts;
    int count = getmntinfo(&mounts, MNT_NOWAIT);
    if (count <= 0) return false;
    for (int i = 0; i < count; ++i)
        if (!strcmp(mounts[i].f_mntfromname, s->volume)) return false;
    return true;
}

static bool release_data(struct session *s)
{
    if (s->tool_pid) return false;
    if (s->request.image) return detach_image(s);
    if (!s->mounted) return true;
    struct statfs fs;
    if (statfs(s->mount, &fs)) return false;
    if (!strcmp(fs.f_mntonname, s->mount)) {
        if (strcmp(fs.f_mntfromname, s->volume) || unmount(s->mount, 0)) return false;
    }
    if (!volume_unmounted(s)) return false;
    s->mounted = false;
    return true;
}

// fseventsd creates a root-owned 0700 directory even on user-owned images.
// Only the unprivileged file lab needs a separate noowners mount.
static bool discard_index(struct session *s)
{
    struct stat root, entry;
    if (!s->started || (!s->request.image && (!s->mounted || !find_volume(s, false))) ||
        !mount_matches(s, false, geteuid() != 0) || lstat(s->mount, &root)) return false;
    const char *names[] = {".fseventsd", ".Spotlight-V100"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        char path[PATH_MAX];
        if (!join(path, s->mount, names[i])) return false;
        for (unsigned attempt = 0;; ++attempt) {
            if (lstat(path, &entry)) {
                if (errno == ENOENT) break;
                return false;
            }
            if (attempt >= 10 || !S_ISDIR(entry.st_mode) || entry.st_dev != root.st_dev) return false;
            if (!strcmp(names[i], ".fseventsd")) {
                char marker[PATH_MAX];
                if (!join(marker, path, "no_log")) return false;
                int fd = open(marker, O_WRONLY | O_CREAT | O_NOFOLLOW_ANY | O_CLOEXEC, 0600);
                if (fd < 0 || close(fd)) return false;
                // Give the host a chance to observe no_log before unlinking it.
                usleep(250000);
            }
            if (removefile(path, NULL, REMOVEFILE_RECURSIVE) && errno != ENOTEMPTY && errno != ENOENT)
                return false;
            usleep(200000);
        }
    }
    return true;
}

// The raw character node avoids a 16 KiB buffer-cache read for every page
// of a full-sized namespace. Never derive a new device from a guessed number.
static int open_store(const struct session *s, bool raw)
{
    if (!raw) return open(s->store, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    struct stat block, character;
    if (lstat(s->store, &block) || !S_ISBLK(block.st_mode)) return -1;
    char path[80];
    int n = snprintf(path, sizeof(path), _PATH_DEV "r%s", s->store + strlen(_PATH_DEV));
    if (n <= 0 || n >= (int)sizeof(path)) return -1;
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return -1;
    if (!fstat(fd, &character) && S_ISCHR(character.st_mode) &&
        minor(character.st_rdev) == minor(block.st_rdev)) return fd;
    close(fd);
    return -1;
}

static bool check_device(struct session *s, bool fresh)
{
    io_service_t media = resolve_store(s, fresh, s->request.image && !fresh);
    if (!media) return false;
    IOObjectRelease(media);
    int fd = open_store(s, fresh && !s->request.image);
    if (fd < 0) return false;
    uint32_t sector;
    uint64_t sectors;
    bool ok = !ioctl(fd, DKIOCGETBLOCKSIZE, &sector) && !ioctl(fd, DKIOCGETBLOCKCOUNT, &sectors) &&
              (sector == Q8B_BLOCK || (s->request.image && sector == 512)) &&
              sectors == s->request.bytes / sector;
    if (ok && fresh) {
        // The exclusive image was empty before ftruncate. Check its first page
        // through the bound device too. A board target needs a complete read.
        ok = blank_window(fd, s->request.image ? Q8B_BLOCK : s->request.bytes);
    } else if (ok) ok = checkpoint(fd, s->request.bytes);
    if (close(fd) || !ok || interrupted) return false;
    media = resolve_store(s, fresh, s->request.image && !fresh);
    if (media) IOObjectRelease(media);
    return media != IO_OBJECT_NULL;
}

static bool current_grant(const struct session *s);

static void begin_stage(const char **stage, const char *next)
{
    *stage = next;
    progress(next, 0);
}

static int install(struct session *s, const char **stage)
{
    size_t count;
    char digest[65];
    begin_stage(stage, "template-preflight");
    if (!visit_tree(s->source, NULL, PREFLIGHT, &count)) return EX_DATAERR;
    if (s->pinned && (!template_digest(s->source, count, true, digest) ||
                      strcmp(digest, TEMPLATE_DIGEST))) return EX_DATAERR;
    if (access(NEWFS, X_OK) || access(FSCK, X_OK) || access(s->request.image ? HDIUTIL : MOUNT, X_OK))
        return EX_UNAVAILABLE;

    begin_stage(stage, "blank-window");
    if (s->request.image && !attach_image(s, FORMAT_RAW)) return EX_UNAVAILABLE;
    if (!check_device(s, true) || (s->provider && !current_grant(s)) || interrupted) return EX_NOPERM;

    begin_stage(stage, "newfs");
    s->started = true;
    if (!run_tool(s, (char *[]){NEWFS, "-b", "4096", "-i", "-v", "Data", s->store, NULL}, 180))
        return EX_IOERR;
    if (!release_data(s) || interrupted) return EX_TEMPFAIL;

    begin_stage(stage, "mount-rw");
    if (!mount_data(s, false)) return EX_UNAVAILABLE;
    begin_stage(stage, "restore");
    if (!visit_tree(s->source, s->mount, RESTORE, &count)) return EX_IOERR;
    if (!geteuid() && !discard_index(s)) return EX_IOERR;
    begin_stage(stage, "unmount-rw");
    if (!release_data(s) || interrupted) return EX_TEMPFAIL;

    if (s->request.image && geteuid()) {
        begin_stage(stage, "image-index");
        if (!attach_image(s, CLEAN_INDEX) || !find_volume(s, false) || !discard_index(s)) return EX_IOERR;
        if (!release_data(s) || interrupted) return EX_TEMPFAIL;
    }
    begin_stage(stage, "checkpoint");
    if (s->request.image && !attach_image(s, CHECK_RAW)) return EX_UNAVAILABLE;
    if (!check_device(s, false)) return EX_DATAERR;
    begin_stage(stage, "fsck");
    char raw_node[80];
    snprintf(raw_node, sizeof(raw_node), _PATH_DEV "r%s", s->store + strlen(_PATH_DEV));
    if (!run_tool(s, (char *[]){FSCK, "-n", raw_node, NULL}, 300)) return EX_DATAERR;
    if (!release_data(s) || interrupted) return EX_TEMPFAIL;

    begin_stage(stage, "mount-ro");
    if (!mount_data(s, true)) return EX_UNAVAILABLE;
    begin_stage(stage, "verify");
    if (!verify_template(s->source, s->mount)) return EX_DATAERR;
    if (s->pinned && (!template_digest(s->mount, count, false, digest) ||
                      strcmp(digest, TEMPLATE_DIGEST))) return EX_DATAERR;
    begin_stage(stage, "unmount-ro");
    if (!release_data(s) || interrupted) return EX_TEMPFAIL;
    return EX_OK;
}

static bool number(const char *text, uint64_t *value, bool hex)
{
    bool hexadecimal = hex && starts(text, "0x");
    if (hexadecimal) text += 2;
    const char *digits = hexadecimal ? "0123456789abcdefABCDEF" : "0123456789";
    if (!*text || text[strspn(text, digits)]) return false;
    errno = 0;
    *value = strtoull(text, NULL, hexadecimal ? 16 : 10);
    return !errno && *value;
}

static bool parse_boot_args(char *args, bool lab, uint64_t *attempt)
{
    bool recovery = false, job = false;
    *attempt = 0;
    char *word;
    while ((word = strsep(&args, " \t\r\n")) != NULL) {
        char *key = strsep(&word, "=");
        if (!strcmp(key, "q8b-recovery")) {
            if (recovery || !word || strcmp(word, lab ? "2" : "1")) return false;
            recovery = true;
        } else if (!strcmp(key, "q8b-job")) {
            if (lab || job || !word || !starts(word, "0x") || strlen(word) > 18 ||
                !number(word, attempt, true)) return false;
            job = true;
        } else if (!strcmp(key, "data-persist") && (!word || strcmp(word, "0"))) return false;
        else if (!strcmp(key, "q8b-ram") && (!word || strcmp(word, "1"))) return false;
    }
    return recovery && (lab || job);
}

static bool recovery_boot(bool lab, uint64_t *attempt)
{
    char args[4096];
    size_t length = sizeof(args);
    return !sysctlbyname("kern.bootargs", args, &length, NULL, 0) && length && length <= sizeof(args) &&
           strnlen(args, length) == length - 1 && parse_boot_args(args, lab, attempt);
}

// NativeUfs::start rejects the Recovery selectors in ordinary kernels. In a
// Recovery build it verifies the boot contract before publishing root windows.
static bool recovery_kernel(void)
{
    CFMutableDictionaryRef match = IOServiceMatching("NativeUfsBlock");
    if (!match) return false;
    io_service_t window = IOServiceGetMatchingService(kIOMainPortDefault, match);
    if (!window) return false;
    io_service_t transport = parent(window);
    bool ok = transport && IOObjectConformsTo(transport, "NativeUfs");
    if (ok) progress_transport = transport;
    else if (transport) IOObjectRelease(transport);
    IOObjectRelease(window);
    return ok;
}

static int lock_ram_data(void)
{
    int fd = open(RAM_DATA, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return -1;
    struct statfs fs;
    if (!fstatfs(fd, &fs) && !strcmp(fs.f_fstypename, "apfs") && !strcmp(fs.f_mntonname, RAM_DATA) &&
        !(fs.f_flags & MNT_RDONLY) && starts(fs.f_mntfromname, _PATH_DEV "disk")) {
        const char *bsd = fs.f_mntfromname + strlen(_PATH_DEV);
        CFMutableDictionaryRef match = IOBSDNameMatching(kIOMainPortDefault, 0, bsd);
        io_service_t node = match ? IOServiceGetMatchingService(kIOMainPortDefault, match) : IO_OBJECT_NULL;
        bool ram = false;
        for (int depth = 0; node && depth < 64; ++depth) {
            if (IOObjectConformsTo(node, "IOBlockStorageDevice")) {
                ram = IOObjectConformsTo(node, "NativeRamBlock");
                break;
            }
            io_service_t next = parent(node);
            IOObjectRelease(node);
            node = next;
        }
        if (node) IOObjectRelease(node);
        if (ram && !flock(fd, LOCK_EX | LOCK_NB)) return fd;
    }
    close(fd);
    return -1;
}

static io_service_t recovery_provider(void)
{
    CFMutableDictionaryRef match = IOServiceMatching("NativeUfsData");
    if (!match) return IO_OBJECT_NULL;
    const void *key = CFSTR("Q8BRecoveryInitialize"), *value = kCFBooleanTrue;
    CFDictionaryRef filter = CFDictionaryCreate(NULL, &key, &value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!filter) {
        CFRelease(match);
        return IO_OBJECT_NULL;
    }
    CFDictionarySetValue(match, CFSTR(kIOPropertyMatchKey), filter);
    CFRelease(filter);
    io_iterator_t iter;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, match, &iter) || !iter) return IO_OBJECT_NULL;
    io_service_t first = IOIteratorNext(iter), other = IOIteratorNext(iter);
    if (other || !IOIteratorIsValid(iter)) {
        if (first) IOObjectRelease(first);
        if (other) IOObjectRelease(other);
        first = IO_OBJECT_NULL;
    }
    IOObjectRelease(iter);
    return first;
}

static bool discover_window(struct session *s)
{
    const struct data_request requested = s->request;
    s->provider = recovery_provider();
    if (!s->provider) return false;
    io_service_t media = only_child(s->provider, "IOMedia");
    if (!media) return false;
    CFMutableDictionaryRef grant = NULL, props = NULL;
    struct data_request *r = &s->request;
    r->initialize = true;
    r->device = s->discovered;
    r->work = requested.initialize ? requested.work : RAM_DATA;
    bool ok = !IORegistryEntryCreateCFProperties(s->provider, &grant, NULL, 0) &&
              !IORegistryEntryCreateCFProperties(media, &props, NULL, 0) &&
              !IORegistryEntryGetRegistryEntryID(media, &r->registry_id) &&
              integer(grant, CFSTR("Q8BRecoveryFirstBlock"), &r->first) &&
              integer(props, CFSTR("Size"), &r->bytes) &&
              string_value(props, CFSTR(kIOBSDNameKey), s->discovered, sizeof(s->discovered)) &&
              store_matches(s, media, true, false);
    if (ok && requested.initialize)
        ok = !strcmp(requested.device, r->device) && requested.registry_id == r->registry_id &&
             requested.first == r->first && requested.bytes == r->bytes;
    if (props) CFRelease(props);
    if (grant) CFRelease(grant);
    IOObjectRelease(media);
    return ok;
}

static bool current_grant(const struct session *s)
{
    uint64_t attempt;
    if (interrupted || s->tool_pid || s->mounted || s->attached || !recovery_boot(false, &attempt) ||
        attempt != s->attempt) return false;
    io_service_t current = recovery_provider();
    if (!current) return false;
    io_service_t media = only_child(current, "IOMedia");
    uint64_t id;
    bool same = IOObjectIsEqualTo(current, s->provider) && media &&
                !IORegistryEntryGetRegistryEntryID(media, &id) && id == s->store_id;
    if (media) IOObjectRelease(media);
    IOObjectRelease(current);
    return same;
}

static bool close_job(struct session *s, bool success)
{
    if (success && (!current_grant(s) || !find_volume(s, false) || !volume_unmounted(s))) return false;

    // Preserve all 64 attempt bits even when the high bit is set.
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt64Type, &s->attempt);
    if (!value) return false;
    CFStringRef property = success ? CFSTR("Q8BRecoveryComplete") : CFSTR("Q8BRecoveryAbort");
    kern_return_t status = IORegistryEntrySetCFProperty(s->provider, property, value);
    CFRelease(value);
    if (status) fprintf(stderr, "Q8BRecovery close success=%d status=0x%x\n", success, status);
    return status == KERN_SUCCESS;
}

static bool parse_args(int argc, char **argv, struct data_request *r)
{
    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (!strcmp(arg, "--initialize") && !r->initialize) {
            r->initialize = true;
            continue;
        }
        if (++i == argc || !*argv[i]) return false;
        if (!strcmp(arg, "--image") && !r->image) r->image = argv[i];
        else if (!strcmp(arg, "--device") && !r->device) r->device = argv[i];
        else if (!strcmp(arg, "--template") && !r->source) r->source = argv[i];
        else if (!strcmp(arg, "--work") && !r->work) r->work = argv[i];
        else if (!strcmp(arg, "--bytes") && !r->bytes) {
            if (!number(argv[i], &r->bytes, false)) return false;
        } else if (!strcmp(arg, "--registry-id") && !r->registry_id) {
            if (!number(argv[i], &r->registry_id, true)) return false;
        } else if (!strcmp(arg, "--first-block") && !r->first) {
            if (!number(argv[i], &r->first, false)) return false;
        } else return false;
    }
    if (!r->image) return valid_device_request(r);
    return r->source && valid_size(r->bytes) && !r->initialize && !r->device &&
           !r->registry_id && !r->first && !r->work;
}

static int prepare(struct session *s)
{
    const struct data_request *r = &s->request;
    char base[PATH_MAX];
    if (r->image) {
        struct stat st;
        if (!lstat(r->image, &st) || errno != ENOENT) return EX_CANTCREAT;
        char dir[PATH_MAX];
        if (strlcpy(dir, r->image, sizeof(dir)) >= sizeof(dir)) return EX_CANTCREAT;
        char *slash = strrchr(dir, '/');
        if (slash) *slash = 0;
        if (!realpath(slash ? (*dir ? dir : "/") : ".", base) ||
            lstat(r->source, &st) || !S_ISDIR(st.st_mode) || !realpath(r->source, s->source) ||
            !strcmp(s->source, "/")) return EX_NOINPUT;
    } else {
        if (!system_template()) return EX_NOPERM;
        if (!realpath(r->work, base)) return EX_CANTCREAT;
        strlcpy(s->source, TEMPLATE, sizeof(s->source));
    }
    size_t prefix = strlen(s->source);
    s->pinned = prefix >= strlen(TEMPLATE) && !strcmp(s->source + prefix - strlen(TEMPLATE), TEMPLATE);
    if (starts(base, s->source) && (!base[prefix] || base[prefix] == '/')) return EX_CANTCREAT;
    char work[PATH_MAX];
    if (!join(work, base, ".q8b-data.XXXXXX") || !mkdtemp(work)) return EX_CANTCREAT;
    strlcpy(s->work, work, sizeof(s->work));
    if (!join(s->mount, work, "mount") || mkdir(s->mount, 0700)) return EX_CANTCREAT;
    if (r->image) {
        if (!join(s->raw, work, "data.raw")) return EX_CANTCREAT;
        int fd = open(s->raw, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW_ANY, 0600);
        if (fd < 0) return EX_CANTCREAT;
        bool ok = !ftruncate(fd, r->bytes) && !fstat(fd, &s->backing) && !fsync(fd);
        if (close(fd) || !ok) {
            unlink(s->raw);
            return EX_IOERR;
        }
    }
    return EX_OK;
}

static int run_data(struct session *s)
{
    const char *stage = "prepare";
    progress(stage, (uint32_t)(s->request.bytes / Q8B_BLOCK));
    int result = prepare(s);
    if (!result) result = install(s, &stage);
    if (result)
        fprintf(stderr, "q8b-data stage=%s error=%d errno=%d action=%s\n", stage, result, errno,
                s->started && !s->request.image ? "recover" : "abort");
    if (!release_data(s)) {
        fprintf(stderr, "q8b-data stage=cleanup retained=%s\n", s->work);
        return EX_TEMPFAIL;
    }
    if (*s->mount && rmdir(s->mount) && errno != ENOENT) {
        fprintf(stderr, "q8b-data stage=mount-cleanup errno=%d\n", errno);
        result = EX_TEMPFAIL;
    }
    if (!result && s->request.image) {
        if (!own_file(s) || renamex_np(s->raw, s->request.image, RENAME_EXCL)) {
            fprintf(stderr, "q8b-data stage=publish errno=%d\n", errno);
            result = EX_CANTCREAT;
        }
    }
    if (result && *s->raw && own_file(s) && unlink(s->raw)) result = EX_TEMPFAIL;
    if (*s->work && rmdir(s->work)) {
        fprintf(stderr, "q8b-data stage=cleanup retained=%s\n", s->work);
        return EX_TEMPFAIL;
    }
    if (!result && !s->request.image && (!s->provider || !close_job(s, true))) {
        fprintf(stderr, "q8b-data stage=complete error=%d action=recover\n", EX_IOERR);
        return EX_IOERR;
    }
    if (!result) {
        progress("verified", (uint32_t)(s->request.bytes / Q8B_BLOCK));
        printf("q8b-data stage=verified backend=%s bytes=%" PRIu64 " blocks=%" PRIu64 " uuid=%s template=%s\n",
               s->request.image ? "image" : "device", s->request.bytes,
               s->request.bytes / Q8B_BLOCK, s->volume_uuid, s->pinned ? TEMPLATE_DIGEST : "fixture");
    }
    return result;
}

static int run_lab(const char *parent_dir, const char *source)
{
    char dir[PATH_MAX];
    if (!join(dir, parent_dir, ".q8b-lab.XXXXXX") || !mkdtemp(dir)) {
        fprintf(stderr, "q8b-data stage=lab-work errno=%d\n", errno);
        return EX_CANTCREAT;
    }
    const uint64_t sizes[] = {256U << 20, 513U << 20};
    int result = EX_OK;
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i) {
        char path[PATH_MAX];
        if (!join(path, dir, "data.raw")) {
            result = EX_CANTCREAT;
            break;
        }
        struct session s = {.request = {.image = path, .source = source, .bytes = sizes[i]}};
        result = run_data(&s);
        if (result) break;
        struct stat st;
        if (lstat(path, &st) || st.st_dev != s.backing.st_dev || st.st_ino != s.backing.st_ino ||
            unlink(path)) {
            result = EX_TEMPFAIL;
            break;
        }
    }
    if (rmdir(dir)) result = EX_TEMPFAIL;
    if (result) fprintf(stderr, "q8b-data stage=lab error=%d work=%s\n", result, dir);
    else puts("q8b-data stage=lab-complete images=2");
    return result;
}

// All device entry points share the claim on the volatile boot volume, even
// after a failed run or a launchd restart with an unreaped tool.
static bool claim_startup(int ram, const char *mode)
{
    int fd = openat(ram, ".q8b-recovery-started", O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = dprintf(fd, "%s\n", mode) > 0;
    return !close(fd) && ok;
}

static int start_console(void)
{
    int console = open(_PATH_CONSOLE, O_WRONLY | O_NOCTTY | O_NOFOLLOW | O_CLOEXEC);
    if (console < 0) return -1;
    struct stat st;
    if (fstat(console, &st) || !S_ISCHR(st.st_mode) || dup2(console, STDERR_FILENO) < 0 ||
        dup2(console, STDOUT_FILENO) < 0) {
        close(console);
        return -1;
    }
    return console;
}

static int finish_startup(int console, const char *mode, int result)
{
    if (interrupted && !result) result = EX_TEMPFAIL;
    if (result) {
        progress("failed", (uint32_t)result);
        dprintf(console, "Q8B_RECOVERY_FAILED mode=%s error=%d\n", mode, result);
        return result;
    }
    if (fflush(NULL)) {
        dprintf(console, "q8b-data stage=flush errno=%d\n", errno);
        return EX_IOERR;
    }
    sync();
    if (interrupted || dprintf(console, "Q8B_RECOVERY_COMPLETE mode=%s\n", mode) < 0) return EX_IOERR;
    progress("complete", !strcmp(mode, "lab") ? 2 : 1);
    execv(SHUTDOWN, (char *const[]){"shutdown", "-r", "now", NULL});
    progress("shutdown", (uint32_t)errno);
    dprintf(console, "q8b-data stage=shutdown errno=%d\n", errno);
    return EX_OSERR;
}

int main(int argc, char **argv)
{
    struct session s = {0};
    bool startup = argc == 2 && !strcmp(argv[1], "--startup");
    bool lab = argc == 2 && !strcmp(argv[1], "--lab");
    bool provision = argc == 2 && !strcmp(argv[1], "--provision");
    if (!startup && !lab && !provision && !parse_args(argc, argv, &s.request)) {
        fprintf(stderr, "usage: %s --startup | --lab | --provision\n"
                        "       %s --image NEW_RAW --bytes N --template DIR\n"
                        "       %s --initialize --device diskN --registry-id ID "
                        "--first-block %d --bytes N --work DIR\n", argv[0], argv[0], argv[0], Q8B_DATA_FIRST);
        return EX_USAGE;
    }
    umask(022);
    signal(SIGINT, cancel);
    signal(SIGTERM, cancel);
    signal(SIGHUP, cancel);
    if (s.request.image) return run_data(&s);
    if (startup) {
        if (!recovery_kernel()) {
            fprintf(stderr, "q8b-data stage=recovery-kernel error=%d\n", EX_UNAVAILABLE);
            return EX_UNAVAILABLE;
        }
        progress("startup", 0);
        lab = recovery_boot(true, &s.attempt);
    }
    if ((!startup || !lab) && !recovery_boot(lab, &s.attempt)) {
        progress("bootargs", EX_NOPERM);
        fprintf(stderr, "q8b-data stage=bootargs error=%d\n", EX_NOPERM);
        return EX_NOPERM;
    }
    if (!system_template()) {
        progress("system-template", EX_CONFIG);
        fprintf(stderr, "q8b-data stage=system-template error=%d\n", EX_CONFIG);
        return EX_CONFIG;
    }
    if (startup && access(SHUTDOWN, X_OK)) {
        progress("recovery-kernel", EX_UNAVAILABLE);
        fprintf(stderr, "q8b-data stage=recovery-kernel error=%d\n", EX_UNAVAILABLE);
        return EX_UNAVAILABLE;
    }
    int lock = lock_ram_data();
    if (lock < 0) {
        progress("ram-data", EX_UNAVAILABLE);
        fprintf(stderr, "q8b-data stage=ram-data error=%d\n", EX_UNAVAILABLE);
        return EX_UNAVAILABLE;
    }
    const char *mode = lab ? "lab" : "provision";
    int result, console = -1;
    if (startup && (console = start_console()) < 0) {
        progress("console", (uint32_t)errno);
        fprintf(stderr, "q8b-data stage=console errno=%d\n", errno);
        result = EX_UNAVAILABLE;
    } else if (!lab && !discover_window(&s)) {
        progress("discovery", EX_NOPERM);
        fprintf(stderr, "q8b-data stage=discovery error=%d\n", EX_NOPERM);
        result = EX_NOPERM;
    } else if ((startup || !lab) && !claim_startup(lock, mode)) {
        progress("startup-claim", (uint32_t)errno);
        fprintf(stderr, "q8b-data stage=startup-claim errno=%d\n", errno);
        result = EX_NOPERM;
    } else if (lab) {
        result = run_lab(RAM_DATA, TEMPLATE);
    } else {
        // Discovery can retain a provider even when the request mismatches.
        // Only the holder of this boot's claim may abort the original attempt.
        result = run_data(&s);
        if (result && !close_job(&s, false))
            fprintf(stderr, "q8b-data stage=abort error=%d action=recover\n", result);
    }
    if (s.provider) IOObjectRelease(s.provider);
    close(lock);
    if (console >= 0) {
        result = finish_startup(console, mode, result);
        close(console);
    }
    if (progress_transport) IOObjectRelease(progress_transport);
    return result;
}
