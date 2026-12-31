// SPDX-License-Identifier: MIT
// Q8B mounts the read-only system image and its independent writable Data
// volume in XNU. Both mount -P phases must see the actual mounted pair.
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include "q8b_login_trial.h"
#include "q8b_radio_trial.h"
#include "q8b_snapshot_marker.h"
#include <copyfile.h>
#include <dirent.h>
#include <err.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__) && defined(Q8B_ABSENT_STANDIN)
#include <CoreFoundation/CoreFoundation.h>
#include <dispatch/dispatch.h>
#include <xpc/xpc.h>
#endif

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

// exec-log=1 records the child's wait status. The two RequireSuccess mount
// tasks retain their own exit codes, including EX_OK for a valid mounted pair.
enum marker_status { MARKER_SAVE = 0x51, MARKER_RESTORE = 0x52, MARKER_FAILED = 0x5f };

static bool read_boot_string(const char *name, char *buffer, size_t capacity)
{
    size_t size = capacity;
    return !sysctlbyname(name, buffer, &size, NULL, 0) && size && size <= capacity &&
           strnlen(buffer, size) == size - 1;
}

static int snapshot_trial(struct q8b_snapshot_marker *current)
{
    char args[2048];
    if (!read_boot_string("kern.bootargs", args, sizeof(args)))
        return 0;

    enum { MODE, TAG };
    static const struct { const char *key, *expected; } required[] = {
        [MODE] = {"q8s", NULL}, [TAG] = {"build-tag", NULL},
        {"vm_compressor", "2"}, {"log-reserve", "1024"}, {"window-auto", "0"},
        {"vm_compression_limit", "294912"}, {"vm_max_num_swap_files", "1"},
        {"kern.compressor_pool_multiplier", "3"}, {"apfs-boot-shim", "1"},
        {"log", "1"}, {"exec-log", "1"}, {"boot-ui-trace", "1"}, {"q8b-uart", "1"}, {"q8b-hid", "1"},
    };
    enum { COUNT = sizeof(required) / sizeof(required[0]) };
    const char *values[COUNT] = {0};
    char *cursor = args, *value;
    while ((value = strsep(&cursor, " \t\r\n")) != NULL) {
        const char *key = strsep(&value, "=");
        if (!strcmp(key, "autoreset-clean") || !strcmp(key, "passcode-reset") ||
            !strcmp(key, "exc-name") || !strcmp(key, "boot-ui-focus3"))
            return 0;
        for (size_t i = 0; i < COUNT; ++i) {
            if (strcmp(key, required[i].key))
                continue;
            if (values[i] || !value || (required[i].expected && strcmp(value, required[i].expected)))
                return 0;
            values[i] = value;
        }
    }
    for (size_t i = 0; i < COUNT; ++i)
        if (!values[i])
            return 0;
    if ((strcmp(values[MODE], "1") && strcmp(values[MODE], "2")) ||
        strlen(values[TAG]) != sizeof(current->tag))
        return 0;
    memcpy(current->magic, Q8B_SNAPSHOT_MARKER_MAGIC, sizeof(current->magic));
    memcpy(current->tag, values[TAG], sizeof(current->tag));
    current->newline = '\n';
    if (!q8b_snapshot_marker_valid(current))
        return 0;

    // The shared gate checks the timer, RAM, persistence, trace, optional
    // lab=1 and conflicting initialization/FUA selectors.
    enum q8b_login_volume volume;
    if (!q8b_login_trial_options(&volume) || volume == Q8B_RESUME_UFS)
        return 0;

    // The loader reports the window span including reserved holes.
    char report[1024];
    unsigned long long base, span, usable;
    if (!read_boot_string("kern.boot_payload_memory", report, sizeof(report)) ||
        sscanf(report, "window 0x%llx+0x%llx usable 0x%llx", &base, &span, &usable) != 3 ||
        span != (UINT64_C(12256) << 20))
        return 0;
    return values[MODE][0] == '1' ? MARKER_SAVE : MARKER_RESTORE;
}

// The auth and login packages share bootargs. Check only the installed
// observer's metadata, without reading the executable or any login records.
static bool has_auth_observer(int dir, const fsid_t *data)
{
    int fd = openat(dir, "Library/PrivilegedHelperTools/q8b-loginlog",
                    O_EVTONLY | O_NOFOLLOW_ANY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    struct stat st;
    bool ok = !check_filesystem(fd, data) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
              st.st_uid == 0 && (st.st_mode & S_IXUSR);
    return !close(fd) && ok;
}

static bool marker_file(const struct stat *st, off_t size)
{
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_uid == 0 && st->st_gid == 0 &&
           (st->st_mode & 07777) == 0600 && st->st_size == size;
}

static bool same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool read_marker(int dir, const fsid_t *data, const struct stat *created,
                        struct q8b_snapshot_marker *source)
{
    const char *name = Q8B_SNAPSHOT_MARKER_NAME;
    struct stat before, opened, after;
    if (fstatat(dir, name, &before, AT_SYMLINK_NOFOLLOW) || !marker_file(&before, sizeof(*source)) ||
        (created && !same_file(&before, created)))
        return false;
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool safe = !check_filesystem(fd, data) && !fstat(fd, &opened) &&
                same_file(&before, &opened) && marker_file(&opened, sizeof(*source));
    bool valid = safe && read(fd, source, sizeof(*source)) == sizeof(*source) &&
                 q8b_snapshot_marker_valid(source);
    if (close(fd) || !valid)
        return false;
    return !fstatat(dir, name, &after, AT_SYMLINK_NOFOLLOW) &&
           same_file(&opened, &after) && marker_file(&after, sizeof(*source));
}

static bool save_marker(int dir, const fsid_t *data, const struct q8b_snapshot_marker *current,
                        struct q8b_snapshot_marker *source)
{
    const char *name = Q8B_SNAPSHOT_MARKER_NAME;
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    struct stat created, remaining;
    bool identified = !fstat(fd, &created);
    bool written = identified && marker_file(&created, 0) && !check_filesystem(fd, data) &&
                   write(fd, current, sizeof(*current)) == sizeof(*current) && !fsync(fd);
    if (!close(fd) && written && !fsync(dir) && read_marker(dir, data, &created, source) &&
        !memcmp(source, current, sizeof(*current)))
        return true;

    // Remove only our own incomplete record.
    if (identified && !fstatat(dir, name, &remaining, AT_SYMLINK_NOFOLLOW) && same_file(&created, &remaining))
        unlinkat(dir, name, 0);
    return false;
}

static void snapshot_marker(const char *phase, const fsid_t *data)
{
    if (strcmp(phase, "2") || geteuid() != 0)
        return;
    struct q8b_snapshot_marker current;
    int mode = snapshot_trial(&current);
    if (!mode)
        return;

    pid_t child = fork();
    if (child == 0) {
        int dir = open(DATA_VOLUME, O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
        if (dir < 0 || check_filesystem(dir, data) || !has_auth_observer(dir, data))
            _exit(MARKER_FAILED);
        struct q8b_snapshot_marker source;
        bool ok;
        if (mode == MARKER_SAVE)
            ok = save_marker(dir, data, &current, &source);
        else
            ok = read_marker(dir, data, NULL, &source) && memcmp(&source, &current, sizeof(source));
        if (close(dir) || !ok)
            _exit(MARKER_FAILED);
        // A closed diagnostic pipe must preserve the kernel-visible status.
        if (signal(SIGPIPE, SIG_IGN) != SIG_ERR)
            dprintf(STDERR_FILENO, "q8b-marker: source=%.12s\n", source.tag);
        _exit(mode);
    }
    if (child > 0)
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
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

// WindowServer chooses compression before loading the Metal plug-in. MDSS0
// needs plain BGRA. Install the default before cfprefsd starts, once only.
static bool linear_display(void)
{
    char args[2048];
    if (!read_boot_string("kern.bootargs", args, sizeof(args)))
        return false;
    enum { DPU, GPU, METAL, DISPLAY, RAM, PERSIST, APFS, NVME, TIMER, VSYNC, SCANOUT, VBLANK, RADIO, BT, WMT, COUNT };
    static const char *const keys[COUNT] = {
        "q8b-dpu", "q8b-gpu", "q8b-metal", "vmm-hide", "q8b-ram", "data-persist", "q8b-apfs", "q8b-nvme",
        "autoreset", "vsync", "dpu-scanout", "gop-hw-vblank", "q8b-radio", "bt-transport-override", "q8b-wmt"
    };
    const char *value[COUNT] = {0};
    char *cursor = args, *word;
    while ((word = strsep(&cursor, " \t\r\n")) != NULL) {
        const char *key = strsep(&word, "=");
        if (!strcmp(key, "q8s") || !strcmp(key, "data-reset") || !strcmp(key, "data-init-empty"))
            return false;
        for (unsigned i = 0; i < COUNT; ++i) {
            if (strcmp(key, keys[i]))
                continue;
            if (!word || !*word || value[i])
                return false;
            value[i] = word;
        }
    }
    const bool nvme_resident = !value[RAM] && !value[TIMER] && value[NVME] && !strcmp(value[NVME], "1") &&
                               value[APFS] && !strcmp(value[APFS], "1") &&
                               value[PERSIST] && !strcmp(value[PERSIST], "2");
    if (value[RADIO] && ((!value[RAM] && !nvme_resident) || strcmp(value[RADIO], "1")))
        return false;
    if (value[BT] && (!value[RADIO] || (strcmp(value[BT], "0") && strcmp(value[BT], "1"))))
        return false;
    if (value[WMT] && (!value[RADIO] || strcmp(value[WMT], "1") || (value[BT] && strcmp(value[BT], "0"))))
        return false;
    const char *consumers = (value[BT] || value[WMT]) ? "WindowServer,bluetoothd" : "WindowServer";
    if (!value[DPU] || !value[GPU] || strcmp(value[GPU], "4") || !value[METAL] || strcmp(value[METAL], "2") ||
        !value[DISPLAY] || strcmp(value[DISPLAY], consumers) || !value[PERSIST])
        return false;
    if (!strcmp(value[DPU], "3")) {
        if (!value[VSYNC] || strcmp(value[VSYNC], "60") || !value[SCANOUT] || strcmp(value[SCANOUT], "0") ||
            !value[VBLANK] || strcmp(value[VBLANK], "1"))
            return false;
    } else if (strcmp(value[DPU], "1") && strcmp(value[DPU], "2")) {
        return false;
    }
    if (value[RAM]) {
        enum q8b_login_volume volume;
        return !value[APFS] && q8b_login_trial_options(&volume) && volume != Q8B_RESUME_UFS;
    }
    return !value[TIMER] && !strcmp(value[PERSIST], "2") && value[APFS] && !strcmp(value[APFS], "1");
}

static void prepare_scanout(const fsid_t *data)
{
    if (!linear_display())
        return;

    const char prefs[] = "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                         "<plist version=\"1.0\"><dict>"
                         "<key>CAEnableIOSurfaceCompression</key><false/>"
                         "</dict></plist>\n";
    const char name[] = "com.apple.WindowServer.plist";
    int dir = open(DATA_VOLUME "/Library/Preferences", O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (dir < 0)
        return;
    struct stat current;
    if (!check_filesystem(dir, data) && fstatat(dir, name, &current, AT_SYMLINK_NOFOLLOW) && errno == ENOENT) {
        char tmp[48];
        snprintf(tmp, sizeof(tmp), ".q8b-display-%08x%08x", arc4random(), arc4random());
        int fd = openat(dir, tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0) {
            bool ok = write(fd, prefs, sizeof(prefs)-1) == sizeof(prefs)-1 && !fchmod(fd, 0644);
            if (!close(fd) && ok && renameatx_np(dir, tmp, dir, name, RENAME_EXCL) == 0) {
                close(dir);
                return;
            }
            unlinkat(dir, tmp, 0);
        }
    }
    close(dir);
}

// Run the existing signed WMT loader during the RAM boot, before the
// system can claim interface zero. Mount completion must stay bounded
// even if the USB hub or a user-space framework is unavailable.
static void load_radio_firmware(const fsid_t *data, bool relay, bool nvme_radio)
{
    static const char helper[] = DATA_VOLUME "/Library/PrivilegedHelperTools/q8b-radio";
    int fd = open(helper, O_EVTONLY | O_NOFOLLOW_ANY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return;
    struct stat st;
    bool valid = !check_filesystem(fd, data) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                 st.st_uid == 0 && st.st_nlink == 1 && (st.st_mode & 07777) == 0755;
    close(fd);
    if (!valid) return;
    pid_t child;
    char *const args[] = {"q8b-radio", relay ? "--relay" : "--preload", NULL};
    char *const env[] = {"PATH=/usr/bin:/bin:/usr/sbin:/sbin", NULL};
    int ready[2] = {-1, -1};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return;
    int error = 0;
    if (relay) {
        // The relay must keep its exclusive USB handle during system
        // discovery. Release the mount step on its one-byte HCI ready ACK.
        if (pipe(ready) || fcntl(ready[0], F_SETFL, O_NONBLOCK) < 0 ||
            posix_spawn_file_actions_addclose(&actions, ready[0]) ||
            posix_spawn_file_actions_adddup2(&actions, ready[1], STDOUT_FILENO) ||
            (ready[1] != STDOUT_FILENO && posix_spawn_file_actions_addclose(&actions, ready[1])))
            error = EIO;
    }
    if (!error) error = posix_spawn(&child, helper, &actions, NULL, args, env);
    posix_spawn_file_actions_destroy(&actions);
    if (ready[1] >= 0) close(ready[1]);
    if (error) {
        if (ready[0] >= 0) close(ready[0]);
        return;
    }
    const uint64_t started = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    const uint64_t budget = nvme_radio ? UINT64_C(30000000000) : UINT64_C(14000000000);
    for (;;) {
        pid_t result = waitpid(child, NULL, WNOHANG);
        if (result == child || (result < 0 && errno != EINTR)) {
            if (ready[0] >= 0) close(ready[0]);
            return;
        }
        if (relay) {
            char byte = 0;
            ssize_t n = read(ready[0], &byte, 1);
            if (n == 1 && byte == 'R') {
                close(ready[0]);
                return;
            }
            if (n >= 0 || (errno != EINTR && errno != EAGAIN)) break;
        }
        if (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - started >= budget) break;
        usleep(50000);
    }
    if (ready[0] >= 0) close(ready[0]);
    kill(child, SIGKILL);
    while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
}

static void mark_bluetool_option(int dir, const char *name)
{
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd >= 0) close(fd);
}

static bool nvme_resident_radio(const char *bootargs)
{
    char copy[2048];
    if (strlcpy(copy, bootargs, sizeof copy) >= sizeof copy) return false;
    bool nvme = false, apfs = false, persist2 = false;
    char *cursor = copy, *word;
    while ((word = strsep(&cursor, " \t\r\n")) != NULL) {
        const char *key = strsep(&word, "=");
        if (!strcmp(key, "q8b-ram") || !strcmp(key, "autoreset") || !strcmp(key, "q8s") ||
            !strcmp(key, "data-reset") || !strcmp(key, "data-init-empty"))
            return false;
        if (!strcmp(key, "q8b-nvme")) { if (nvme || !word || strcmp(word, "1")) return false; nvme = true; }
        else if (!strcmp(key, "q8b-apfs")) { if (apfs || !word || strcmp(word, "1")) return false; apfs = true; }
        else if (!strcmp(key, "data-persist")) { if (persist2 || !word || strcmp(word, "2")) return false; persist2 = true; }
    }
    return nvme && apfs && persist2;
}

// Q8B loads the card's Bluetooth firmware. The H4 endpoint also owns
// firmware boot and only admits data after a real Reset and version read.
static void prepare_radio(const fsid_t *data)
{
    char args[2048];
    enum q8b_login_volume volume;
    struct q8b_radio_options options;
    if (!read_boot_string("kern.bootargs", args, sizeof args)) return;
    const bool ram_trial = q8b_login_trial_options(&volume) && volume != Q8B_RESUME_UFS;
    const bool nvme_radio = !ram_trial && nvme_resident_radio(args);
    if ((!ram_trial && !nvme_radio) || !q8b_radio_args(args, &options) || !options.system_bt) return;
    if (nvme_radio && !options.h4) return;

    int etc = open(DATA_VOLUME "/private/etc", O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (etc < 0) return;
    if (!check_filesystem(etc, data) && (!mkdirat(etc, "bluetool", 0755) || errno == EEXIST)) {
        int dir = openat(etc, "bluetool", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir >= 0) {
            if (!check_filesystem(dir, data)) {
                mark_bluetool_option(dir, "SkipBluetoothAutomaticFirmwareUpdate");
                if (options.h4) mark_bluetool_option(dir, "SkipBluetoothFirmwareBoot");
            }
            close(dir);
        }
    }
    close(etc);
    if (options.wmt_only || options.h4) load_radio_firmware(data, options.h4, nvme_radio);
}

#if defined(__APPLE__) && defined(Q8B_ABSENT_STANDIN)
static void refuse_mach_service(const char *name)
{
    xpc_connection_t listener = xpc_connection_create_mach_service(
        name, dispatch_get_main_queue(), XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) return;
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t event) { (void)event; });
        xpc_connection_activate((xpc_connection_t)peer);
        xpc_connection_cancel((xpc_connection_t)peer);
    });
    xpc_connection_activate(listener);
}

static void refuse_each_mach_service(const void *key, const void *value, void *context)
{
    (void)value;
    (void)context;
    char name[256];
    if (CFGetTypeID(key) == CFStringGetTypeID() &&
        CFStringGetCString(key, name, sizeof name, kCFStringEncodingUTF8)) {
        refuse_mach_service(name);
    }
}

static int run_absent_daemon_standin(const char *label)
{
    char path[512];
    if (!label || snprintf(path, sizeof path, "/System/Library/LaunchDaemons/%s.plist", label) >= (int)sizeof path)
        return EX_CONFIG;
    CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, (CFIndex)strlen(path), false);
    CFReadStreamRef stream = url ? CFReadStreamCreateWithFile(NULL, url) : NULL;
    CFPropertyListRef job = NULL;
    if (stream && CFReadStreamOpen(stream)) {
        job = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListImmutable, NULL, NULL);
        CFReadStreamClose(stream);
    }
    if (stream) CFRelease(stream);
    if (url) CFRelease(url);
    if (job) {
        if (CFGetTypeID(job) == CFDictionaryGetTypeID()) {
            CFTypeRef services = CFDictionaryGetValue(job, CFSTR("MachServices"));
            if (services && CFGetTypeID(services) == CFDictionaryGetTypeID())
                CFDictionaryApplyFunction(services, refuse_each_mach_service, NULL);
        }
        CFRelease(job);
    }
    dispatch_main();
}

static void prepare_absent_standin(const fsid_t *data)
{
    int ngpu = open(DATA_VOLUME "/private/var/ngpu", O_DIRECTORY | O_RDONLY | O_NOFOLLOW_ANY | O_CLOEXEC);
    if (ngpu < 0) return;
    if (!check_filesystem(ngpu, data) && (!mkdirat(ngpu, "bin", 0755) || errno == EEXIST)) {
        int bindir = openat(ngpu, "bin", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        int shimdir = openat(ngpu, "bootshim", O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (bindir >= 0 && shimdir >= 0 &&
            !check_filesystem(bindir, data) && !check_filesystem(shimdir, data)) {
            (void)unlinkat(bindir, "unixnu-absentd", 0);
            (void)linkat(shimdir, "apfs_boot_util", bindir, "unixnu-absentd", 0);
        }
        if (shimdir >= 0) close(shimdir);
        if (bindir >= 0) close(bindir);
    }
    close(ngpu);
}
#endif

int main(int argc, char **argv)
{
#if defined(__APPLE__) && defined(Q8B_ABSENT_STANDIN)
    if (argc == 1) {
        const char *service_label = getenv("XPC_SERVICE_NAME");
        if (service_label && service_label[0] != '\0')
            return run_absent_daemon_standin(service_label);
    }
#endif
    if (argc != 2 || (strcmp(argv[1], "1") && strcmp(argv[1], "2")))
        return EX_USAGE;

    struct statfs system, data;
    check_volume("/", 1, &system);
    check_volume(DATA_VOLUME, 0, &data);
    if (!memcmp(&system.f_fsid, &data.f_fsid, sizeof(data.f_fsid)))
        errx(EX_CONFIG, "System and Data must be separate volumes");
    if (!strcmp(argv[1], "1")) {
        dprintf(STDERR_FILENO, "q8b-data: bsize=%u blocks=%llu available=%llu writable=1\n",
                data.f_bsize, (unsigned long long)data.f_blocks, (unsigned long long)data.f_bavail);
#if defined(__APPLE__) && defined(Q8B_ABSENT_STANDIN)
        prepare_absent_standin(&data.f_fsid);
#endif
        prepare_scanout(&data.f_fsid);
        prepare_radio(&data.f_fsid);
    }
    // mount -P is a required boot task. Keep template repair best-effort.
    prepare_template(argv[1], &system, &data, TEMPLATE_SOURCE, DATA_VOLUME USER_TEMPLATE);
    snapshot_marker(argv[1], &data.f_fsid);
    return EX_OK;
}
