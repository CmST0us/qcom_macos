// SPDX-License-Identifier: BSD-2-Clause-Patent
// The window contract is platform-independent. Only the macOS test binary
// includes the filesystem implementation. None of these cases opens a disk.
#include <assert.h>
#include <stdio.h>
#include "../runtime/qcom_macos_recovery_data.h"

#ifdef __APPLE__
#include <errno.h>
#include <unistd.h>

// No test path can invoke the real shutdown command, flush system disks,
// or write the console. Exercise the success ordering against a private pipe.
static int step, read_end;
static int test_fflush(FILE *stream)
{
    assert(!stream && step == 0);
    step = 1;
    return 0;
}

static void test_sync(void)
{
    assert(step == 1);
    step = 2;
}

static int test_execv(const char *path, char *const args[])
{
    assert(step == 2 && !strcmp(path, "/sbin/shutdown"));
    assert(!strcmp(args[0], "shutdown") && !strcmp(args[1], "-r") && !strcmp(args[2], "now") && !args[3]);
    char message[128] = {0};
    assert(read(read_end, message, sizeof(message) - 1) > 0);
    assert(!strcmp(message, "Q8B_RECOVERY_COMPLETE mode=lab\n"));
    step = 3;
    errno = ENOEXEC;
    return -1;
}

#define fflush test_fflush
#define sync test_sync
#define execv test_execv
#define main qcom_macos_recovery_entry
#include "../runtime/qcom_macos_recovery_data.c"
#undef main
#undef fflush
#undef sync
#undef execv
#endif

static void window_tests(void)
{
    struct data_request r = {
        .device = "disk37", .registry_id = UINT64_C(0x100000bee),
        .first = QCOM_MACOS_DATA_FIRST, .bytes = UINT64_C(109804781568), .initialize = true, .work = "."
    };
    struct data_window w = {
        .driver = "NativeUfsData", .bsd = r.device, .registry_id = r.registry_id,
        .first = r.first, .blocks = r.bytes / QCOM_MACOS_BLOCK, .size = r.bytes, .block_size = QCOM_MACOS_BLOCK,
        .authorized = true, .whole = true, .writable = true, .idle = true
    };
    assert(allowed_window(&r, &w));
    const char *bad_names[] = {"", "/dev/disk37", "rdisk37", "disk", "disk37s1", "disk-1",
                               "disk037", "disk37/../disk0", "disk37\n", "disk4 "};
    for (size_t i = 0; i < sizeof(bad_names) / sizeof(bad_names[0]); ++i)
        assert(!whole_disk_name(bad_names[i]));
    assert(!valid_size(0) && !valid_size(1 << 19) && !valid_size((1 << 20) + 512));
    assert(valid_size((1 << 20) + QCOM_MACOS_BLOCK));
    assert(!valid_size(UINT64_C(1) << 44));
    struct data_request bad = r;
    bad.initialize = false;
    assert(!allowed_window(&bad, &w));
    bad = r;
    bad.first++;
    assert(!valid_device_request(&bad));
    bad = r;
    bad.registry_id++;
    assert(!allowed_window(&bad, &w));
    bad = r;
    bad.bytes += QCOM_MACOS_BLOCK;
    assert(!valid_device_request(&bad));
    bad = r;
    bad.bytes = (UINT64_C(1) << 44) - (1 << 20);
    assert(!valid_device_request(&bad));
    bad = r;
    bad.source = "template";
    assert(!valid_device_request(&bad));
    bad = r;
    bad.image = "private.raw";
    assert(!valid_device_request(&bad));

    struct data_window wrong = w;
    wrong.driver = "IOBlockStorageDevice";
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.bsd = "disk36";
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.authorized = false;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.first--;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.blocks--;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.size++;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.block_size = 512;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.whole = false;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.writable = false;
    assert(!allowed_window(&r, &wrong));
    wrong = w;
    wrong.idle = false;
    assert(!allowed_window(&r, &wrong));
}

#ifdef __APPLE__
static void boot_tests(void)
{
    uint64_t job;
    char good[] = "q8b-ram=1\tq8b-job=0xffffffffffffffff data-persist=0 q8b-recovery=1\n";
    assert(parse_boot_args(good, false, &job) && job == UINT64_MAX);
    char ufs[] = "data-persist=0 q8b-nvme=0 q8b-ufs-lun=0 q8b-ram=1 q8b-recovery=1 q8b-job=0xfedcba9876543210";
    assert(parse_boot_args(ufs, false, &job) && job == UINT64_C(0xfedcba9876543210));
    char lab[] = "data-persist=0 q8b-recovery=2";
    assert(parse_boot_args(lab, true, &job) && job == 0);
    const char *bad[] = {
        "", "q8b-recovery=1", "q8b-job=0x1", "q8b-recovery=2 q8b-job=0x1",
        "q8b-recovery=1 q8b-job=0x0", "q8b-recovery=1 q8b-job=0x001 q8b-job=0x2",
        "q8b-recovery=1 q8b-recovery=1 q8b-job=0x3", "q8b-recovery=1 q8b-job=3",
        "q8b-recovery=1 q8b-job=0x-1", "q8b-recovery=1 q8b-job=0x",
        "q8b-recovery=1 q8b-job=0x10000000000000000", "q8b-recovery=1 q8b-job=0x1x",
        "q8b-recovery=1 q8b-job=0x3 data-persist=2", "q8b-recovery=1 q8b-job=0x4 q8b-ram=0",
        "q8b-recovery=1 q8b-job=0x3 q8b-job", "q8b-recovery=1=2 q8b-job=0x4",
        "prefix-q8b-recovery=1 q8b-job=0x1"
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        char args[256];
        strlcpy(args, bad[i], sizeof(args));
        assert(!parse_boot_args(args, false, &job));
    }
    char duplicate[] = "q8b-recovery=2 q8b-recovery=2";
    char normal[] = "q8b-recovery=1 q8b-job=0x45";
    char mixed[] = "q8b-recovery=2 q8b-job=0x43";
    assert(!parse_boot_args(duplicate, true, &job));
    assert(!parse_boot_args(normal, true, &job));
    assert(!parse_boot_args(mixed, true, &job));
    struct data_request r = {0};
    char *args[] = {"tool", "--initialize", "--device", "disk37", "--registry-id", "0x100000bee",
                    "--first-block", "4430080", "--bytes", "109804781568", "--work", "."};
    assert(parse_args(sizeof(args) / sizeof(args[0]), args, &r));
    assert(r.registry_id == UINT64_C(0x100000bee));
}

static void startup_tests(void)
{
    assert(!mkdir("ram", 0700));
    int ram = open("ram", O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    assert(ram >= 0);
    assert(claim_startup(ram, "lab"));
    assert(!claim_startup(ram, "provision") && errno == EEXIST);
    close(ram);

    int descriptors[2];
    assert(!pipe(descriptors));
    read_end = descriptors[0];
    int output = descriptors[1];
    assert(finish_startup(output, "provision", EX_IOERR) == EX_IOERR);
    char line[128] = {0};
    assert(step == 0 && read(read_end, line, sizeof(line) - 1) > 0);
    assert(strstr(line, "Q8B_RECOVERY_FAILED mode=provision"));
    assert(finish_startup(output, "lab", 0) == EX_OSERR);
    assert(step == 3);
    close(output);
    close(read_end);
    puts("PASS one startup per boot and mocked flush, sync, console, shutdown ordering");
}

static int fixture(const char *action)
{
    if (!strcmp(action, "checkpoint")) {
        struct stat st;
        if (lstat("fixture.raw", &st) || !S_ISREG(st.st_mode)) return 2;
        int fd = open("fixture.raw", O_RDONLY | O_NOFOLLOW);
        if (fd < 0) return 2;
        bool ok = checkpoint(fd, st.st_size);
        close(fd);
        return ok ? 0 : 1;
    }
    char source[PATH_MAX], dest[PATH_MAX], digest[65];
    if (!realpath("template", source) || !realpath("restored", dest)) return 2;
    if (!strcmp(action, "lab-pair")) {
        char dir[PATH_MAX];
        if (geteuid() == 0 || !realpath(".", dir)) return 2;
        return run_lab(dir, source);
    }
    size_t count;
    if (!visit_tree(source, NULL, PREFLIGHT, &count)) return 1;
    if (!strcmp(action, "source")) {
        if (!template_digest(source, count, true, digest)) return 1;
    } else {
        if (!strcmp(action, "restore") && !visit_tree(source, dest, RESTORE, &count)) return 1;
        if (!verify_template(source, dest) || !template_digest(dest, count, false, digest)) return 1;
    }
    puts(digest);
    return 0;
}
#endif

int main(int argc, char **argv)
{
    window_tests();
#ifdef __APPLE__
    umask(022);
    boot_tests();
    if (argc == 2) return fixture(argv[1]);
    startup_tests();
#else
    (void)argc;
    (void)argv;
#endif
    puts("PASS recovery Data window and request checks");
    return 0;
}
