"""Exercise the mount helper's template repair on synthetic macOS directories."""
import errno
import os
from pathlib import Path
import stat
import subprocess
import sys
import tempfile
import unittest


RUNTIME = Path(__file__).resolve().parents[2] / "board" / "runtime"
ARGS = "q8b-ram=1 data-persist=0 q8b-login-trace=1 autoreset=1440"

# Call the same phase gate and traversal as the guest, with a synthetic sysctl
# and both volumes rooted in the test directory. Never run the host mount task.
HARNESS = r"""
#include <sys/types.h>
#include <sys/sysctl.h>
#include <copyfile.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static const char *bootargs, *fault;

static int test_sysctl(const char *key, void *buffer, size_t *size, void *value, size_t length)
{
    if (strcmp(key, "kern.bootargs") || value || length || !strcmp(fault, "sysctl"))
        return -1;
    size_t count = strlen(bootargs) + (strcmp(fault, "unterminated") != 0);
    if (count > *size)
        return -1;
    memcpy(buffer, bootargs, count);
    *size = count;
    return 0;
}

static int test_copy(int input, int output, copyfile_state_t state, copyfile_flags_t flags)
{
    if (!strcmp(fault, "partial")) {
        (void)write(output, "partial", 7);
        errno = ENOSPC;
        return -1;
    }
    if (!strcmp(fault, "competing") && rename("winner", "data/item"))
        return -1;
    return fcopyfile(input, output, state, flags);
}

static int test_rename(int from, const char *temporary, int to, const char *name)
{
    if (!strcmp(fault, "rename")) {
        errno = EIO;
        return -1;
    }
    return renameat(from, temporary, to, name);
}

static uint64_t test_clock(clockid_t clock)
{
    static uint64_t elapsed;
    if (!strcmp(fault, "deadline"))
        return elapsed += UINT64_C(60000000000);
    return clock_gettime_nsec_np(clock);
}

#define main guest_main
#define sysctlbyname test_sysctl
#define fcopyfile test_copy
#define renameat test_rename
#define clock_gettime_nsec_np test_clock
#include "apfs_boot_util.c"
#undef main

int main(int argc, char **argv)
{
    if (argc != 5) return 2;
    bootargs = argv[2];
    fault = argv[4];
    struct statfs system, data;
    if (statfs(".", &system) || statfs(".", &data)) return 3;
    if (!strcmp(fault, "wrong-source")) system.f_fsid.val[0] ^= 1;
    if (!strcmp(fault, "wrong-data")) data.f_fsid.val[0] ^= 1;
    prepare_template(argv[1], &system, &data, argv[3], "data");
    return 0;
}
"""


@unittest.skipUnless(sys.platform == "darwin", "Requires Darwin fcopyfile and O_NOFOLLOW_ANY")
class UserTemplateTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        temporary = tempfile.TemporaryDirectory()
        cls.addClassCleanup(temporary.cleanup)
        cls.root = Path(temporary.name).resolve()
        cls.program = cls.root / "test-template"
        cls.env = dict(os.environ, TMPDIR=str(cls.root), CLANG_MODULE_CACHE_PATH=str(cls.root / "cache"))
        subprocess.run(
            ["xcrun", "--no-cache", "--sdk", "macosx", "clang", "-std=gnu11", "-O2",
             "-Wall", "-Wextra", "-Werror", "-I", RUNTIME, "-x", "c", "-", "-o", cls.program],
            cwd=cls.root, env=cls.env, input=HARNESS, text=True, check=True,
        )

    def setUp(self):
        temporary = tempfile.TemporaryDirectory(dir=self.root)
        self.addCleanup(temporary.cleanup)
        self.folder = Path(temporary.name)
        self.source = self.folder / "system"
        self.data = self.folder / "data"
        self.source.mkdir()
        self.data.mkdir()

    def link(self, name="item", content=b"original"):
        source = self.source / name
        destination = self.data / name
        source.parent.mkdir(exist_ok=True, parents=True)
        destination.parent.mkdir(exist_ok=True, parents=True)
        source.write_bytes(content)
        destination.symlink_to(source)
        return source, destination

    def run_phase(self, phase="2", args=ARGS, fault=""):
        run = subprocess.run(
            [self.program, phase, args, self.source, fault], cwd=self.folder, env=self.env,
            text=True, capture_output=True, check=True, timeout=10,
        )
        self.assertEqual(run.stdout, "")
        self.assertNotIn(str(self.folder), run.stderr)
        self.assertNotIn("q8b-ram", run.stderr)
        self.assertEqual(list(self.folder.rglob(".q8b-template-*")), [])
        return run.stderr

    def test_phase_and_unique_exact_boot_arguments(self):
        _, link = self.link()
        for phase in ("1", "02", "2x", ""):
            self.assertEqual(self.run_phase(phase=phase), "")
        for word in ARGS.split():
            key, value = word.split("=")
            conflict = key + "=" + ("0" if value == "1" else "1")
            for replacement in ("", key, "x" + word, word + "0", word + "=1", conflict,
                                word + " " + word, word + " " + conflict, conflict + " " + word):
                with self.subTest(word=word, replacement=replacement):
                    self.assertEqual(self.run_phase(args=ARGS.replace(word, replacement)), "")
                    self.assertTrue(link.is_symlink())
        for fault in ("sysctl", "unterminated"):
            self.assertEqual(self.run_phase(fault=fault), "")
        self.assertEqual(self.run_phase(args=ARGS + " " + "x" * 2048), "")
        self.assertTrue(link.is_symlink())
        result = self.run_phase(args="other=1  q8b-login-trace=1\tdata-persist=0 q8b-ram=1 autoreset=1440")
        self.assertIn("copied=1", result)
        self.assertFalse(link.is_symlink())

    def test_persistent_templates_require_timed_resume(self):
        _, link = self.link()
        args = "data-persist=2 q8b-login-trace=2 data-fua=1 autoreset=1440"
        for bad in ("q8b-ram=1", "lab=1", "data-reset=1", "data-init-empty=1", "data-fua=1"):
            self.assertEqual(self.run_phase(args=args + " " + bad), "")
            self.assertTrue(link.is_symlink())
        self.assertIn("copied=1", self.run_phase(args=args))
        self.assertIn("copied=0", self.run_phase(args=args))

    def test_metadata_writable_copy_and_idempotent_retry(self):
        source, copy = self.link("Non_localized/A file; $()")
        os.utime(source, (1700000000, 1700000000))
        attribute = "org.unixnu.QcomMacos.test"
        subprocess.run(["xattr", "-w", attribute, "preserved", source], cwd=self.folder,
                       env=self.env, check=True)
        original = source.stat()
        existing = self.data / "untouched"
        existing.write_bytes(b"local")
        existing_inode = existing.stat().st_ino
        self.assertIn("copied=1 skipped=0 failed=0", self.run_phase())
        self.assertTrue(stat.S_ISREG(copy.lstat().st_mode))
        self.assertEqual(copy.read_bytes(), b"original")
        self.assertFalse(copy.samefile(source))
        copied = copy.stat()
        self.assertEqual(stat.S_IMODE(copied.st_mode), stat.S_IMODE(original.st_mode))
        self.assertEqual(copied.st_mtime_ns, original.st_mtime_ns)
        metadata = subprocess.check_output(["xattr", "-p", attribute, copy],
                                           cwd=self.folder, env=self.env)
        self.assertEqual(metadata.strip(), b"preserved")
        copy.write_bytes(b"local edits")
        self.assertIn("copied=0", self.run_phase())
        self.assertEqual((copy.stat().st_ino, copy.read_bytes()), (copied.st_ino, b"local edits"))
        self.assertEqual(source.read_bytes(), b"original")
        self.assertEqual((existing.stat().st_ino, existing.read_bytes()), (existing_inode, b"local"))

    def test_only_exact_links_and_regular_sources(self):
        source, copy = self.link("valid")
        outside = self.folder / "system-other"
        outside.mkdir()
        (outside / "prefix").write_bytes(b"outside")
        targets = {
            "wrong": str(source),
            "relative": "../system/relative",
            "prefix": str(outside / "prefix"),
            "dot": str(self.source) + "/./dot",
            "parent": str(self.source) + "/../system/parent",
            "chain": str(self.source / "chain"),
            "directory": str(self.source / "directory"),
            "fifo": str(self.source / "fifo"),
        }
        for name in ("wrong", "relative", "prefix", "dot", "parent"):
            (self.source / name).write_bytes(b"other")
        (self.source / "chain").symlink_to(source)
        (self.source / "directory").mkdir()
        os.mkfifo(self.source / "fifo")
        for name, target in targets.items():
            (self.data / name).symlink_to(target)
        self.assertIn("copied=1", self.run_phase())
        self.assertFalse(copy.is_symlink())
        for name, target in targets.items():
            self.assertEqual(os.readlink(self.data / name), target)

    def test_no_directory_symlinks_on_either_side(self):
        outside = self.folder / "outside"
        outside.mkdir()
        (outside / "file").write_bytes(b"outside")
        (self.source / "redirect").symlink_to(outside)
        (self.data / "redirect").mkdir()
        link = self.data / "redirect/file"
        link.symlink_to(self.source / "redirect/file")
        (self.data / "escape").symlink_to(outside)
        (self.source / "escape").mkdir()
        (self.source / "escape/child").write_bytes(b"outside destination")
        child = outside / "child"
        child.symlink_to(self.source / "escape/child")
        self.run_phase()
        self.assertTrue(link.is_symlink())
        self.assertTrue(child.is_symlink())
        self.data.rename(self.folder / "real")
        self.data.symlink_to(self.folder / "real")
        self.assertIn("first=root", self.run_phase())

    def test_excessive_depth_is_bounded_and_siblings_still_run(self):
        _, deep = self.link("nested/" * 33 + "leaf")
        _, sibling = self.link("sibling")
        result = self.run_phase()
        self.assertIn(f"first=directory errno={errno.ELOOP}", result)
        self.assertTrue(deep.is_symlink())
        self.assertFalse(sibling.is_symlink())

    def test_failure_never_publishes_partial_data_and_can_retry(self):
        source, link = self.link()
        inode = link.lstat().st_ino
        for fault, step, error in (("partial", "fcopyfile", errno.ENOSPC),
                                   ("rename", "renameat", errno.EIO),
                                   ("wrong-source", "source", errno.EXDEV),
                                   ("wrong-data", "directory", errno.EXDEV),
                                   ("deadline", "deadline", errno.ETIMEDOUT)):
            with self.subTest(fault=fault):
                result = self.run_phase(fault=fault)
                self.assertIn("failed=1", result)
                self.assertIn(f"first={step} errno={error}", result)
                self.assertEqual((link.lstat().st_ino, os.readlink(link)), (inode, str(source)))
        source.unlink()
        _, other = self.link("English.lproj/other")
        self.assertIn("copied=1 skipped=0 failed=1", self.run_phase())
        self.assertFalse(other.is_symlink())
        self.assertTrue(link.is_symlink())
        source.write_bytes(b"available")
        self.assertIn("copied=1 skipped=0 failed=0", self.run_phase())
        self.assertEqual(link.read_bytes(), b"available")

    def test_existing_file_wins_during_copy(self):
        _, link = self.link()
        (self.folder / "winner").write_bytes(b"new file")
        self.assertIn(f"errno={errno.ESTALE}", self.run_phase(fault="competing"))
        self.assertEqual(link.read_bytes(), b"new file")

    def test_full_template(self):
        for directory, count in (("Non_localized", 12), ("English.lproj", 12), ("other.lproj", 391)):
            for index in range(count):
                self.link(f"{directory}/{index}", str(index).encode())
        self.assertIn("copied=415 skipped=0 failed=0", self.run_phase())
        self.assertIn("copied=0 skipped=0 failed=0", self.run_phase())
        self.assertFalse(any(path.is_symlink() for path in self.data.rglob("*")))


if __name__ == "__main__":
    unittest.main()
