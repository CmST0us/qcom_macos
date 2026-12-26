// SPDX-License-Identifier: MIT
// Q8B mounts the read-only system image and its independent writable Data
// volume in XNU. Both mount -P phases must see the actual mounted pair.
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "q8b_login_trial.h"
#include <copyfile.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>

#define DATA_VOLUME "/System/Volumes/Data"
#define USER_TEMPLATE "/Library/User Template"
#define TEMPLATE_SOURCE "/System/Library/Templates/Data" USER_TEMPLATE
#define TEMPLATE_BUDGET_NS UINT64_C(5000000000)

static void check_volume(const char *path, int read_only, struct statfs *volume)
{
    if (statfs(path, volume) < 0)
        err(EX_OSERR, "statfs %s", path);
    if (strcmp(volume->f_fstypename, "apfs") || strcmp(volume->f_mntonname, path))
        errx(EX_UNAVAILABLE, "expected APFS mount at %s", path);
    if (!!(volume->f_flags & MNT_RDONLY) != read_only)
        errx(EX_CONFIG, "unexpected mount flags for %s", path);
}

struct template_run {
    fsid_t system, data;
    uint64_t deadline;
    unsigned copied, skipped, failed;
    const char *first_step;
    int first_error;
};

static void record_error(struct template_run *run, const char *step, int error)
{
    if (!run->failed) {
        run->first_step = step;
        run->first_error = error;
    }
    ++run->failed;
}

static int check_filesystem(int fd, const fsid_t *expected)
{
    struct statfs volume;
    if (fstatfs(fd, &volume))
        return errno;
    return memcmp(&volume.f_fsid, expected, sizeof(*expected)) ? EXDEV : 0;
}

// Only publish a complete copy over the same link that we inspected.
static void publish_copy(struct template_run *run, int dir, const char *name,
                         const struct stat *link, int source)
{
    char temporary[48];
    snprintf(temporary, sizeof(temporary), ".q8b-template-%08x%08x", arc4random(), arc4random());
    int output = openat(dir, temporary, O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600);
    if (output < 0) {
        record_error(run, "temporary", errno);
        return;
    }

    struct stat current;
    if (fcopyfile(source, output, NULL, COPYFILE_ALL)) {
        record_error(run, "fcopyfile", errno ? errno : EIO);
        close(output);
    } else if (close(output)) {
        record_error(run, "close", errno);
    } else if (fstatat(dir, name, &current, AT_SYMLINK_NOFOLLOW)) {
        record_error(run, "recheck", errno);
    } else if (!S_ISLNK(current.st_mode) || current.st_dev != link->st_dev ||
               current.st_ino != link->st_ino) {
        record_error(run, "recheck", ESTALE);
    } else if (renameat(dir, temporary, dir, name)) {
        record_error(run, "renameat", errno);
    } else {
        ++run->copied;
        return;
    }
    if (unlinkat(dir, temporary, 0))
        record_error(run, "unlinkat", errno);
}

static void copy_link(struct template_run *run, int dir, const char *name,
                      const struct stat *link, const char *expected)
{
    char target[PATH_MAX];
    ssize_t size = readlinkat(dir, name, target, sizeof(target));
    if (size < 0) {
        record_error(run, "readlink", errno);
        return;
    }
    if ((size_t)size != strlen(expected) || memcmp(target, expected, (size_t)size)) {
        ++run->skipped;
        return;
    }

    // Open the constructed path, never the text read from the writable volume.
    int source = open(expected, O_RDONLY | O_NOFOLLOW_ANY | O_NONBLOCK | O_CLOEXEC);
    if (source < 0) {
        record_error(run, "source", errno);
        return;
    }
    struct stat st;
    int error = check_filesystem(source, &run->system);
    if (!error && fstat(source, &st))
        error = errno;
    if (error)
        record_error(run, "source", error);
    else if (!S_ISREG(st.st_mode))
        ++run->skipped;
    else
        publish_copy(run, dir, name, link, source);
    close(source);
}

// Takes ownership of fd. Never descend through a link or a nested mount.
static void walk_template(struct template_run *run, int fd, const char *source, unsigned depth)
{
    int error = check_filesystem(fd, &run->data);
    if (error || depth > 32) {
        record_error(run, "directory", error ? error : ELOOP);
        close(fd);
        return;
    }
    DIR *directory = fdopendir(fd);
    if (!directory) {
        record_error(run, "fdopendir", errno);
        close(fd);
        return;
    }
    for (;;) {
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) >= run->deadline) {
            record_error(run, "deadline", ETIMEDOUT);
            break;
        }
        errno = 0;
        struct dirent *entry = readdir(directory);
        if (!entry) {
            if (errno)
                record_error(run, "readdir", errno);
            break;
        }
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, ".."))
            continue;
        struct stat st;
        if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) {
            record_error(run, "stat", errno);
            continue;
        }
        if (!S_ISDIR(st.st_mode) && !S_ISLNK(st.st_mode))
            continue;
        char expected[PATH_MAX];
        int length = snprintf(expected, sizeof(expected), "%s/%s", source, name);
        if (length < 0 || (size_t)length >= sizeof(expected)) {
            record_error(run, "path", ENAMETOOLONG);
            continue;
        }
        if (S_ISLNK(st.st_mode)) {
            copy_link(run, fd, name, &st, expected);
        } else {
            int child = openat(fd, name, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (child < 0)
                record_error(run, "openat", errno);
            else
                walk_template(run, child, expected, depth + 1);
        }
    }
    closedir(directory);
}

static void prepare_template(const char *phase, const struct statfs *system,
                             const struct statfs *data, const char *source, const char *destination)
{
    if (strcmp(phase, "2") || !q8b_login_trial_seconds())
        return;

    struct template_run run = {
        .system = system->f_fsid, .data = data->f_fsid,
        .deadline = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + TEMPLATE_BUDGET_NS,
        .first_step = "none",
    };
    int fd = open(destination, O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (fd < 0)
        record_error(&run, "root", errno);
    else
        walk_template(&run, fd, source, 0);
    fprintf(stderr, "q8b-template: copied=%u skipped=%u failed=%u first=%s errno=%d\n",
            run.copied, run.skipped, run.failed, run.first_step, run.first_error);
}

int main(int argc, char **argv)
{
    if (argc != 2 || (strcmp(argv[1], "1") && strcmp(argv[1], "2")))
        return EX_USAGE;

    struct statfs system, data;
    check_volume("/", 1, &system);
    check_volume(DATA_VOLUME, 0, &data);
    if (!memcmp(&system.f_fsid, &data.f_fsid, sizeof(data.f_fsid)))
        errx(EX_CONFIG, "System and Data must be separate volumes");
    // mount -P is a required boot task. Keep template repair best-effort.
    prepare_template(argv[1], &system, &data, TEMPLATE_SOURCE, DATA_VOLUME USER_TEMPLATE);
    return EX_OK;
}
