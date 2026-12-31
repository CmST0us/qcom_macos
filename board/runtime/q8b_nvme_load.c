// SPDX-License-Identifier: MIT
// Manual, unprivileged APFS regression. One MiB means one MiB written and verified.
#define _DARWIN_C_SOURCE
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define TAG "Q8B-NVME-LOAD-1"
enum {
    MIB = 1024 * 1024, SMALL = 4096, BLOCK = 128 * 1024, ROUND_MIB = 16,
    MAX_MIB = 1024 * 1024, MAX_RATE = 1024, NS = 1000000000
};

// The run record also authorizes cleanup after an interrupted write.
struct record {
    char tag[sizeof(TAG)];
    uint32_t id, total;
    uint64_t directory;
};
_Static_assert(sizeof(struct record) == 32, "run record format");

struct pace {
    uint64_t start, blocks;
    unsigned rate;
};

static volatile sig_atomic_t interrupted;

static void stop(int sig)
{
    interrupted = sig;
}

static void checkpoint(void)
{
    if (interrupted)
        errx(128 + interrupted, "interrupted");
}

static void usage(void)
{
    errx(2, "run <MiB 1..%u> <MiB/s 0..%u, 0=unlimited>\n"
            "        check <id> | clean <id>",
         MAX_MIB, MAX_RATE);
}

static unsigned number(const char *s, unsigned maximum)
{
    size_t n = strlen(s);
    if (!n || n > 7 || strspn(s, "0123456789") != n)
        usage();
    unsigned long value = strtoul(s, NULL, 10);
    if (value > maximum)
        usage();
    return (unsigned)value;
}

static int open_home(void)
{
    uid_t uid = getuid();
    if (!uid || uid != geteuid() || getgid() != getegid())
        errx(1, "use a regular login account");
    const struct passwd *pw = getpwuid(uid);
    if (!pw || pw->pw_uid != uid || !pw->pw_dir || pw->pw_dir[0] != '/' || !pw->pw_dir[1])
        errx(1, "missing account home");
    int fd = open(pw->pw_dir, O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st))
        err(1, "open home");
    if (st.st_uid != uid)
        errx(1, "wrong home owner");
    return fd;
}

static void regular(const char *name, const struct stat *st)
{
    if (!S_ISREG(st->st_mode) || st->st_uid != getuid() || st->st_nlink != 1 ||
        (st->st_mode & 07777) != 0600)
        errx(1, "unsafe file %s", name);
}

static int open_file(int dir, const char *name, bool create, size_t size)
{
    int flags = create ? O_WRONLY | O_CREAT | O_EXCL : O_RDONLY | O_NONBLOCK;
    int fd = openat(dir, name, flags | O_NOFOLLOW, 0600);
    struct stat st;
    if (fd < 0 || fstat(fd, &st))
        err(1, "open %s", name);
    regular(name, &st);
    if (st.st_size != (off_t)size)
        errx(1, "%s size %lld, expected %zu", name, st.st_size, size);
    if (fcntl(fd, F_NOCACHE, 1))
        err(1, "F_NOCACHE %s", name);
    return fd;
}

static void transfer(int fd, void *buf, size_t size, bool writing, uint64_t offset)
{
    ssize_t n = writing ? write(fd, buf, size) : read(fd, buf, size);
    const char *op = writing ? "write" : "read";
    if (n < 0)
        err(1, "%s at %" PRIu64, op, offset);
    if ((size_t)n != size)
        errx(1, "short %s at %" PRIu64 " (%zd/%zu)", op, offset, n, size);
}

static void publish(int dir, int fd, const char *name)
{
    if (fcntl(fd, F_FULLFSYNC) || close(fd))
        err(1, "sync %s", name);
    checkpoint();
    if (renameatx_np(dir, "part", dir, name, RENAME_EXCL | RENAME_NOFOLLOW_ANY))
        err(1, "rename %s", name);
    if (fsync(dir))
        err(1, "sync directory");
}

static uint64_t now(void)
{
    return clock_gettime_nsec_np(CLOCK_MONOTONIC);
}

// One cumulative deadline across both passes, including generation and sync time.
static void throttle(struct pace *p)
{
    if (!p->rate)
        return;
    p->blocks++;
    uint64_t deadline = p->start + p->blocks * NS / (2 * (MIB / BLOCK) * p->rate);
    uint64_t current = now();
    while (current < deadline) {
        uint64_t wait = deadline - current;
        struct timespec delay = { wait / NS, wait % NS };
        checkpoint();
        if (nanosleep(&delay, NULL) && errno != EINTR)
            err(1, "nanosleep");
        current = now();
    }
}

// SplitMix64 permutation of the run ID and absolute word index, including past rounds.
static void pattern(uint64_t *words, unsigned id, uint64_t offset)
{
    uint64_t index = ((uint64_t)id << 40) | (offset / sizeof(*words));
    for (size_t i = 0; i < BLOCK / sizeof(*words); i++) {
        uint64_t x = ++index * UINT64_C(0x9e3779b97f4a7c15);
        x = (x ^ (x >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        x = (x ^ (x >> 27)) * UINT64_C(0x94d049bb133111eb);
        words[i] = x ^ (x >> 31);
    }
}

static void sample(int dir, unsigned id, unsigned first, unsigned count, bool writing,
                   struct pace *p)
{
    static _Alignas(16384) uint64_t words[BLOCK / sizeof(uint64_t)];
    static _Alignas(16384) unsigned char actual[BLOCK];
    unsigned char *expected = (unsigned char *)words;
    size_t size = count * MIB;
    checkpoint();
    int fd = writing ? open_file(dir, "part", true, 0) : open_file(dir, "sample", false, size);
    for (size_t pos = 0; pos < size; pos += BLOCK) {
        uint64_t offset = (uint64_t)first * MIB + pos;
        pattern(words, id, offset);
        size_t chunk = pos % MIB == 0 ? SMALL : BLOCK;
        for (size_t i = 0; i < BLOCK; i += chunk) {
            checkpoint();
            transfer(fd, (writing ? expected : actual) + i, chunk, writing, offset + i);
            if (!writing && memcmp(expected + i, actual + i, chunk)) {
                size_t bad = i;
                while (expected[bad] == actual[bad])
                    bad++;
                errx(1, "id=%06x mismatch at byte %" PRIu64, id, offset + bad);
            }
        }
        throttle(p);
    }
    checkpoint();
    if (writing)
        publish(dir, fd, "sample");
    else if (close(fd))
        err(1, "close sample");
}

static void run(int dir, const struct record *r, unsigned rate)
{
    struct pace p = { .start = now(), .rate = rate };
    uint64_t last = p.start;
    unsigned done = 0;
    while (done < r->total) {
        unsigned count = r->total - done;
        if (count > ROUND_MIB)
            count = ROUND_MIB;
        sample(dir, r->id, done, count, true, &p);
        sample(dir, r->id, done, count, false, &p);
        done += count;
        if (done < r->total && unlinkat(dir, "sample", 0))
            err(1, "unlink sample");
        uint64_t current = now();
        if (done == r->total || current - last >= 5ULL * NS) {
            double seconds = (double)(current - p.start) / NS;
            printf("id=%06x verified=%u/%u MiB  %.2f MiB/s  %.2f s\n",
                   r->id, done, r->total, done / seconds, seconds);
            last = current;
        }
    }
}

static void completion(int dir, const struct record *r, bool create)
{
    char mark[64], actual[sizeof(mark)];
    size_t len = snprintf(mark, sizeof(mark), TAG " PASS id=%06x total=%u MiB\n", r->id, r->total);
    checkpoint();
    if (create) {
        int fd = open_file(dir, "part", true, 0);
        transfer(fd, mark, len, true, 0);
        publish(dir, fd, "done");
        if (fcntl(dir, F_FULLFSYNC))
            err(1, "sync done");
    }
    int fd = open_file(dir, "done", false, len);
    transfer(fd, actual, len, false, 0);
    if (close(fd))
        err(1, "close done");
    if (memcmp(mark, actual, len))
        errx(1, "invalid completion marker");
}

static void clean(int home, const char *name, int dir, const struct record *r)
{
    const char *files[] = { "part", "sample", "done", "run" };
    enum { FILE_COUNT = sizeof(files) / sizeof(*files) };
    ino_t seen[FILE_COUNT] = {0};
    int copy = dup(dir);
    if (copy < 0)
        err(1, "dup directory");
    DIR *list = fdopendir(copy);
    if (!list)
        err(1, "list directory");
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(list);
        if (!entry) {
            if (errno)
                err(1, "read directory");
            break;
        }
        const char *file = entry->d_name;
        if (!strcmp(file, ".") || !strcmp(file, ".."))
            continue;
        size_t i = 0;
        while (i < FILE_COUNT && strcmp(file, files[i]))
            i++;
        if (i == FILE_COUNT)
            errx(1, "unexpected directory entry");
        struct stat st;
        if (fstatat(dir, file, &st, AT_SYMLINK_NOFOLLOW))
            err(1, "stat %s", file);
        regular(file, &st);
        seen[i] = st.st_ino;
    }
    if (closedir(list))
        err(1, "close directory");
    struct stat st;
    if (fstatat(home, name, &st, AT_SYMLINK_NOFOLLOW))
        err(1, "stat %s", name);
    if (!S_ISDIR(st.st_mode) || st.st_ino != r->directory)
        errx(1, "directory changed");
    checkpoint();
    for (size_t i = 0; i < FILE_COUNT; i++) {
        if (!seen[i])
            continue;
        if (fstatat(dir, files[i], &st, AT_SYMLINK_NOFOLLOW))
            err(1, "stat %s", files[i]);
        if (st.st_ino != seen[i])
            errx(1, "changed file %s", files[i]);
        if (unlinkat(dir, files[i], 0))
            err(1, "unlink %s", files[i]);
    }
    if (unlinkat(home, name, AT_REMOVEDIR) || fsync(home))
        err(1, "remove %s", name);
}

int main(int argc, char **argv)
{
    bool create = argc == 4 && !strcmp(argv[1], "run");
    bool remove_run = argc == 3 && !strcmp(argv[1], "clean");
    unsigned id, total = 0, rate = 0;
    if (create) {
        total = number(argv[2], MAX_MIB);
        rate = number(argv[3], MAX_RATE);
        if (!total)
            usage();
        id = arc4random_uniform(1 << 24);
    } else {
        if (argc != 3 || (!remove_run && strcmp(argv[1], "check")) ||
            strlen(argv[2]) != 6 || strspn(argv[2], "0123456789abcdef") != 6)
            usage();
        id = (unsigned)strtoul(argv[2], NULL, 16);
    }

    setlinebuf(stdout);
    umask(0077);
    if (signal(SIGINT, stop) == SIG_ERR || signal(SIGTERM, stop) == SIG_ERR ||
        signal(SIGHUP, stop) == SIG_ERR)
        err(1, "signal");
    int home = open_home();
    char name[sizeof("q8bio000000")];
    snprintf(name, sizeof(name), "q8bio%06x", id);
    if (create && mkdirat(home, name, 0700))
        err(1, "mkdir %s", name);
    int dir = openat(home, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    struct stat st;
    if (dir < 0 || fstat(dir, &st) || flock(dir, LOCK_EX | LOCK_NB))
        err(1, "open/lock %s", name);
    if (st.st_uid != getuid() || (st.st_mode & 07777) != 0700)
        errx(1, "unsafe directory %s", name);

    struct record r = { TAG, id, total, st.st_ino };
    if (create) {
        int fd = open_file(dir, "run", true, 0);
        transfer(fd, &r, sizeof(r), true, 0);
        if (fsync(fd) || close(fd) || fsync(dir) || fsync(home))
            err(1, "save run %s", name);
    }
    int fd = open_file(dir, "run", false, sizeof(r));
    transfer(fd, &r, sizeof(r), false, 0);
    if (close(fd))
        err(1, "close run");
    if (memcmp(r.tag, TAG, sizeof(TAG)) || r.id != id || r.directory != st.st_ino ||
        !r.total || r.total > MAX_MIB || (create && r.total != total))
        errx(1, "invalid run %s", name);

    unsigned first = (r.total - 1) / ROUND_MIB * ROUND_MIB;
    if (remove_run) {
        clean(home, name, dir, &r);
    } else if (create) {
        printf(TAG " id=%06x total=%u MiB ", id, total);
        if (rate)
            printf("rate=%u MiB/s\n", rate);
        else
            puts("unlimited");
        run(dir, &r, rate);
        completion(dir, &r, true);
    } else {
        completion(dir, &r, false);
        struct pace unlimited = {0};
        sample(dir, id, first, r.total - first, false, &unlimited);
    }
    if (close(dir) || close(home))
        err(1, "close directories");
    if (remove_run)
        printf("PASS clean id=%06x\n", id);
    else
        printf("PASS %s id=%06x total=%u MiB sample=%u MiB\n", argv[1], id, r.total, r.total - first);
    return 0;
}
