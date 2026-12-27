"""Exercise both mount phases against synthetic Data roots and boot arguments."""
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest


RUNTIME = Path(__file__).resolve().parents[2] / "board" / "runtime"
ARGS = ("q8b-ram=1 data-persist=0 q8b-login-trace=1 vm_compressor=2 log-reserve=1024 "
        "window-auto=0 vm_compression_limit=294912 vm_max_num_swap_files=1 "
        "kern.compressor_pool_multiplier=3 apfs-boot-shim=1 log=1 exec-log=1 "
        "q8b-uart=1 q8b-hid=1 boot-ui-trace=1 autoreset=100")
SAVE = ARGS + " q8s=1 build-tag=m3b-1a2b3c4d"
RESTORE = ARGS + " q8s=2 build-tag=m3b-89abcdef"
RECORD = b"Q8B1 m3b-1a2b3c4d\n"

# Run the actual guest entry point. Map only its two known directories, model
# root ownership, and collect the raw wait status of the real forked child.
HARNESS = r"""
#include <sys/param.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static const char *bootargs, *fault;
static int guest_statfs(const char *, struct statfs *);
static int guest_open(const char *, int);

static int guest_sysctl(const char *key, void *buffer, size_t *size, void *value, size_t length)
{
    if (value || length || !strcmp(fault, "sysctl")) return -1;
    const char *text;
    if (!strcmp(key, "kern.bootargs"))
        text = bootargs;
    else if (!strcmp(key, "kern.boot_payload_memory"))
        text = !strcmp(fault, "small") ? "window 0x1000+0x180000000 usable 0x170000000" :
               "window 0x1000+0x2fe000000 usable 0x2f0000000 image 0x1234";
    else
        return -1;
    size_t count = strlen(text) + (strcmp(fault, "unterminated") != 0);
    if (count > *size) return -1;
    memcpy(buffer, text, count);
    if (!strcmp(fault, "embedded-nul")) ((char *)buffer)[1] = 0;
    *size = count;
    return 0;
}

static void guest_owner(struct stat *st)
{
    st->st_uid = 0;
    st->st_gid = 0;
    if ((st->st_mode & 0777) == 0600) {
        if (!strcmp(fault, "owner")) st->st_uid = 501;
        if (!strcmp(fault, "group")) st->st_gid = 20;
    }
}

static int guest_fstat(int fd, struct stat *st)
{
    if (fstat(fd, st)) return -1;
    guest_owner(st);
    return 0;
}

static int guest_fstatat(int dir, const char *name, struct stat *st, int flags)
{
    if (fstatat(dir, name, st, flags)) return -1;
    guest_owner(st);
    return 0;
}

static ssize_t guest_write(int fd, const void *buffer, size_t size)
{
    dprintf(STDOUT_FILENO, "write ");
    if (!strcmp(fault, "short")) return write(fd, buffer, size - 1);
    if (!strcmp(fault, "wrong-tag")) return write(fd, "Q8B1 m3b-00000000\n", 18);
    return write(fd, buffer, size);
}

static int guest_sync(int fd)
{
    struct stat st;
    if (fstat(fd, &st)) return -1;
    const char *step = S_ISDIR(st.st_mode) ? "dirsync" : "sync";
    dprintf(STDOUT_FILENO, "%s ", step);
    if (!strcmp(fault, step)) { errno = EIO; return -1; }
    if (!strcmp(fault, "replace") && S_ISREG(st.st_mode) &&
        rename("winner", "data/.q8b-snapshot-v1")) _exit(3);
    return fsync(fd);
}

static ssize_t guest_read(int fd, void *buffer, size_t size)
{
    if ((fcntl(fd, F_GETFL) & O_ACCMODE) != O_RDONLY || size != 18) _exit(4);
    dprintf(STDOUT_FILENO, "read ");
    return read(fd, buffer, size - (!strcmp(fault, "short-read")));
}

static pid_t guest_fork(void)
{
    if (!strcmp(fault, "fork")) { errno = EAGAIN; return -1; }
    pid_t child = fork();
    if (child == 0 && !strcmp(fault, "closed-pipe")) {
        int ends[2];
        if (pipe(ends) || dup2(ends[1], STDERR_FILENO) < 0) _exit(6);
        close(ends[0]);
        close(ends[1]);
        signal(SIGPIPE, SIG_DFL);
    }
    return child;
}

static pid_t guest_wait(pid_t pid, int *status, int flags)
{
    int result;
    pid_t child = waitpid(pid, &result, flags);
    if (child > 0) {
        if (status) *status = result;
        printf("%#x", result);
    }
    return child;
}

#define main guest_main
#define sysctlbyname guest_sysctl
#define geteuid() (!strcmp(fault, "unprivileged") ? 501 : 0)
#define statfs(path, volume) guest_statfs(path, volume)
#define open guest_open
#define fstat guest_fstat
#define fstatat guest_fstatat
#define write guest_write
#define fsync guest_sync
#define read guest_read
#define fork guest_fork
#define waitpid guest_wait
#include "apfs_boot_util.c"
#undef main
#undef open
#undef statfs

static int guest_open(const char *path, int flags)
{
    if (!strcmp(path, DATA_VOLUME)) return open("data", flags);
    if (!strcmp(path, DATA_VOLUME USER_TEMPLATE)) return open("data" USER_TEMPLATE, flags);
    _exit(5);
}

static int guest_statfs(const char *path, struct statfs *volume)
{
    if (statfs(".", volume)) return -1;
    strlcpy(volume->f_fstypename, "apfs", sizeof(volume->f_fstypename));
    strlcpy(volume->f_mntonname, path, sizeof(volume->f_mntonname));
    if (!strcmp(path, DATA_VOLUME)) {
        volume->f_flags &= ~MNT_RDONLY;
        if (!strcmp(fault, "wrong-data")) volume->f_fsid.val[0] ^= 2;
        if (!strcmp(fault, "readonly")) volume->f_flags |= MNT_RDONLY;
    } else {
        volume->f_flags |= MNT_RDONLY;
        volume->f_fsid.val[0] ^= 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    bootargs = argv[2];
    fault = argv[3];
    return guest_main(2, argv);
}
"""


@unittest.skipUnless(sys.platform == "darwin", "Requires the macOS mount helper APIs")
class SnapshotMarkerTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temp = tempfile.TemporaryDirectory(prefix="q8b-marker-")
        cls.addClassCleanup(temp.cleanup)
        cls.root = Path(temp.name).resolve()
        cls.program = cls.root / "test-marker"
        cls.env = dict(os.environ, TMPDIR=str(cls.root), CLANG_MODULE_CACHE_PATH=str(cls.root / "cache"))
        subprocess.run(
            ["xcrun", "--no-cache", "--sdk", "macosx", "clang", "-std=gnu11", "-O2",
             "-Wall", "-Wextra", "-Werror", "-I", RUNTIME, "-x", "c", "-", "-o", cls.program],
            cwd=cls.root, env=cls.env, input=HARNESS, text=True, check=True,
        )

    def setUp(self):
        temp = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(temp.cleanup)
        self.folder = Path(temp.name)
        self.data = self.folder / "data"
        self.observer = self.data / "Library/PrivilegedHelperTools/q8b-loginlog"
        self.observer.parent.mkdir(parents=True)
        self.observer.touch(mode=0o755)
        (self.data / "Library/User Template").mkdir()
        self.marker = self.data / ".q8b-snapshot-v1"

    def phase(self, args=SAVE, *, phase="2", fault="", exit_code=0):
        run = subprocess.run([self.program, phase, args, fault], cwd=self.folder, env=self.env,
                             text=True, capture_output=True, timeout=5)
        self.assertEqual(run.returncode, exit_code, run.stderr)
        lines = [line for line in run.stderr.splitlines() if not line.startswith("q8b-template:")]
        if exit_code == 0:
            reported = run.stdout.endswith(("0x5100", "0x5200")) and fault != "closed-pipe"
            expected = ["q8b-marker: source=m3b-1a2b3c4d"] if reported else []
            self.assertEqual(lines, expected)
        return run.stdout

    def state(self):
        st = self.marker.stat()
        return st.st_ino, st.st_mode, st.st_mtime_ns, st.st_ctime_ns, self.marker.read_bytes()

    def test_display_and_desktop_two_boot_readback(self):
        for lab in ("", " lab=1"):
            with self.subTest(lab=lab):
                save = SAVE + lab + " q8b-rtc=42"
                self.assertEqual(self.phase(save, phase="1"), "")
                self.assertFalse(self.marker.exists())
                self.assertEqual(self.phase(save), "write sync dirsync read 0x5100")
                before = self.state()
                self.assertEqual(stat.S_IMODE(before[1]), 0o600)
                self.assertEqual(before[-1], RECORD)
                self.assertEqual(self.phase(save), "0x5f00")
                self.assertEqual(self.phase(ARGS + lab + " build-tag=m3b-89abcdef"), "")
                self.assertEqual(self.phase(RESTORE + lab), "read 0x5200")
                self.assertEqual(self.phase(RESTORE + lab), "read 0x5200")
                self.assertEqual(self.state(), before)
                self.marker.unlink()

    def test_default_strict_selectors_and_mount_exit_codes(self):
        self.assertEqual(self.phase(phase="02", exit_code=os.EX_USAGE), "")
        self.assertEqual(self.phase(fault="readonly", exit_code=os.EX_CONFIG), "")
        for option in SAVE.split():
            with self.subTest(option=option):
                self.assertEqual(self.phase(SAVE.replace(option, "")), "")
                self.assertEqual(self.phase(SAVE + " " + option), "")
        for word in ("q8s", "q8s=", "q8s=0", "q8s=01", "q8s=2x", "q8s=3", "q8s=1=1", "xq8s=1", "q8s=2 q8s=1"):
            self.assertEqual(self.phase(SAVE.replace("q8s=1", word)), "")
        for extra in ("lab", "lab=0", "lab=1 lab=1", "data-reset", "data-init-empty=1", "data-fua=1",
                      "autoreset-clean=0", "passcode-reset=1", "exc-name=test", "boot-ui-focus3=test"):
            self.assertEqual(self.phase(SAVE + " " + extra), "")
        for old, new in (("persist=0", "persist=2"), ("trace=1", "trace=2"), ("compressor=2", "compressor=4"),
                         ("1024", "512"), ("autoreset=100", "autoreset=99"), ("autoreset=100", "autoreset=1441"),
                         ("1a2b3c4d", "1234567"), ("1a2b3c4d", "ABCDEF00"), ("m3b-", "bad-")):
            self.assertEqual(self.phase(SAVE.replace(old, new)), "")
        for fault in ("sysctl", "unterminated", "embedded-nul", "small", "unprivileged"):
            self.assertEqual(self.phase(fault=fault), "")
        self.assertEqual(self.phase(SAVE + " " + "x" * 2048), "")
        self.assertFalse(self.marker.exists())

    def test_child_status_survives_closed_stderr_and_mount_survives_fork_failure(self):
        self.assertEqual(self.phase(fault="fork"), "")
        self.assertFalse(self.marker.exists())
        save = SAVE.replace("autoreset=100", "autoreset=1440")
        self.assertEqual(self.phase(save, fault="closed-pipe"), "write sync dirsync read 0x5100")
        self.assertEqual(self.phase(RESTORE, fault="closed-pipe"), "read 0x5200")

    def test_require_data_root_and_auth_observer(self):
        self.assertEqual(self.phase(fault="wrong-data"), "0x5f00")
        original = self.observer.with_name("original")
        self.observer.rename(original)
        self.assertEqual(self.phase(), "0x5f00")
        self.observer.symlink_to(original.name)
        self.assertEqual(self.phase(), "0x5f00")
        self.observer.unlink()
        original.rename(self.observer)
        target = self.folder / "other"
        self.data.rename(target)
        self.data.symlink_to(target)
        self.assertEqual(self.phase(), "0x5f00")
        self.assertFalse(self.marker.exists())

    def test_partial_sync_and_readback_failures(self):
        for fault in ("short", "sync", "dirsync", "wrong-tag", "short-read"):
            with self.subTest(fault=fault):
                self.assertTrue(self.phase(fault=fault).endswith("0x5f00"))
                self.assertFalse(self.marker.exists())
        winner = self.folder / "winner"
        winner.write_bytes(RECORD)
        winner.chmod(0o600)
        self.assertTrue(self.phase(fault="replace").endswith("0x5f00"))
        self.assertEqual(self.marker.read_bytes(), RECORD)

    def test_no_follow_no_private_reads_or_overwrite(self):
        target = self.folder / "other"
        target.write_bytes(RECORD)
        target.chmod(0o600)
        self.marker.symlink_to(target)
        self.assertEqual(self.phase(), "0x5f00")
        self.assertEqual(self.phase(RESTORE), "0x5f00")
        self.marker.unlink()
        os.link(target, self.marker)
        self.assertEqual(self.phase(RESTORE), "0x5f00")
        self.marker.unlink()
        os.mkfifo(self.marker, 0o600)
        self.assertEqual(self.phase(RESTORE), "0x5f00")
        self.assertEqual(target.read_bytes(), RECORD)

    def test_restore_fails_closed(self):
        self.assertEqual(self.phase(RESTORE), "0x5f00")
        self.assertFalse(self.marker.exists())
        self.marker.write_bytes(RECORD)
        self.marker.chmod(0o644)
        self.assertEqual(self.phase(RESTORE), "0x5f00")
        self.marker.chmod(0o600)
        for fault in ("owner", "group"):
            self.assertEqual(self.phase(RESTORE, fault=fault), "0x5f00")
        for bad in (RECORD[:-1], RECORD + b"x", RECORD[:-1] + b"\0", b"Q8B1 m3b-89abcdef\n",
                    b"Q8B1 m3b-1A2B3C4D\n", b"Q8B2 m3b-1a2b3c4d\n", b"Q8B1 m3b-12\00045678\n"):
            self.marker.write_bytes(bad)
            before = self.state()
            expected = "read 0x5f00" if len(bad) == len(RECORD) else "0x5f00"
            self.assertEqual(self.phase(RESTORE), expected)
            self.assertEqual(self.state(), before)


if __name__ == "__main__":
    unittest.main()
