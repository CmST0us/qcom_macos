#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run unprivileged checks. Q8B_TEST_NATIVE_APFS=1 enables private file attachments."""
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
SOURCE = ROOT / "board/runtime/q8b_recovery_data.c"
SYS_TEMPLATE = Path("/System/Library/Templates/Data")


def checked(command, directory, expected=0, *, env=None):
    run = subprocess.run(command, cwd=directory, env=env, capture_output=True, text=True, timeout=180)
    if run.returncode != expected:
        raise AssertionError(f"{command} returned {run.returncode}\n{run.stdout}\n{run.stderr}")
    return run.stdout.strip()


def build(work):
    flags = ["-std=c11", "-O2", "-Wall", "-Wextra", "-Werror"]
    cc = [os.environ.get("CC", "cc")]
    if sys.platform == "darwin":
        cc = ["xcrun", "--sdk", "macosx", "clang"]
        flags += ["-framework", "CoreFoundation", "-framework", "IOKit"]
    env = dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"))
    checked([*cc, *flags, Path(__file__).with_suffix(".c"), "-o", "unit"], work, env=env)
    print(checked(["./unit"], work))
    if sys.platform != "darwin":
        return
    checked([*cc, *flags, SOURCE, "-o", "tool"], work, env=env)
    for target in ("arm64-apple-macos27.3", "arm64e-apple-macos27.0"):
        out = work / target
        checked([*cc, *flags, "-target", target, SOURCE, "-o", out], work, env=env)
        assert target.split("-")[0] in checked(["file", out], work)
    print("PASS native build and arm64/arm64e cross-builds")
    check_failures(work, cc, flags, env)


def check_failures(work, cc, flags, env):
    # Keep the real entry point, exclusive claim, install, cleanup and grant
    # closure. Inject failures at the OS boundaries in a private translation unit.
    source = SOURCE.read_text()
    stubs = {
        "recovery_kernel": "return true;",
        "recovery_boot": "*attempt = UINT64_MAX; return !lab;",
        "system_template": "return true;",
        "lock_ram_data": 'return open(".", O_RDONLY | O_DIRECTORY);',
        "start_console": "return dup(STDERR_FILENO);",
        "finish_startup": "assert(result); return result;",
        "discover_window": "s->provider = 17; return fault != MISMATCH;",
        "prepare": "return EX_OK;",
        "visit_tree": "assert(action == PREFLIGHT); *count = 1; return true;",
        "check_device": """
            assert(fresh);
            int zero = open("zero.raw", O_RDONLY);
            assert(zero >= 0 && blank_window(zero, 1 << 20));
            close(zero);
            if (fault == AFTER_SCAN) cancel(SIGTERM);
            return true;
        """,
        "current_grant": "return !interrupted;",
        "image_store": "assert(false); return IO_OBJECT_NULL;",
    }
    for name, body in stubs.items():
        signature = rf"^static \w+ {name}\([^\n]*\)\n\{{\n"
        source, count = re.subn(signature, lambda match: match[0] + body + "\n", source, flags=re.M)
        assert count == 1, name

    mocks = r"""
#include <assert.h>
static enum { MISMATCH, AFTER_SCAN, STUCK, REAPED, CANCEL, LATE, NORMAL } fault;
static unsigned aborts, spawns, kills, polls;
static uint64_t fake_time;

static kern_return_t set_property(io_service_t provider, CFStringRef key, CFNumberRef value)
{
    int64_t attempt;
    assert(provider == 17 && CFEqual(key, CFSTR("Q8BRecoveryAbort")));
    assert(CFNumberGetValue(value, kCFNumberSInt64Type, &attempt) && (uint64_t)attempt == UINT64_MAX);
    ++aborts;
    return KERN_SUCCESS;
}

static int spawn_child(pid_t *pid)
{
    polls = kills = 0;
    ++spawns;
    *pid = 42;
    return 0;
}

static pid_t poll_child(pid_t pid, int *status, int options)
{
    assert(pid == 42 && options == WNOHANG && ++polls < 32);
    if (fault == CANCEL && !kills) {
        interrupted = SIGTERM;
        return 0;
    }
    if (!kills && (fault == STUCK || fault == REAPED || fault == LATE)) {
        fake_time += 180 * NSEC_PER_SEC;
        if (fault != LATE) return 0;
    }
    if (fault == STUCK) {
        errno = EINTR;
        return -1;
    }
    *status = 0;
    return pid;
}

#define IORegistryEntrySetCFProperty set_property
#define IOObjectRelease(object) ((void)(object))
#define access(path, mode) 0
#define statfs(path, fs) (assert(false), -1)
#define posix_spawn(pid, path, files, attrs, args, env) ((void)(env), spawn_child(pid))
#define waitpid poll_child
#define kill(pid, sig) (assert((pid) == 42 && (sig) == SIGKILL), ++kills, (void)0)
#define clock_gettime_nsec_np(clock) (assert((clock) == CLOCK_MONOTONIC), fake_time)
#define usleep(us) ((void)(fake_time += (uint64_t)(us) * 1000))
#define main recovery_main
"""
    marker = "static volatile sig_atomic_t interrupted;"
    source = source.replace(marker, marker + "\n" + mocks)
    source += r"""
#undef main
int main(void)
{
    char *startup[] = {"tool", "--startup", NULL};
    char *manual[] = {"tool", "--provision", NULL};
    fault = MISMATCH;
    assert(recovery_main(2, startup) == EX_NOPERM && !aborts);
    fault = AFTER_SCAN;
    assert(recovery_main(2, startup) == EX_NOPERM && interrupted && aborts == 1 && !spawns);
    interrupted = 0;
    assert(recovery_main(2, startup) == EX_NOPERM && !interrupted && aborts == 1);
    assert(recovery_main(2, manual) == EX_NOPERM && !interrupted && aborts == 1);
    assert(!unlink(".q8b-recovery-started"));
    fault = STUCK;
    assert(recovery_main(2, manual) == EX_TEMPFAIL && aborts == 2 && spawns == 1 && kills == 1);
    assert(fake_time == 181 * NSEC_PER_SEC);

    char *format[] = {NEWFS, "-i", NULL};
    struct session s = {0};
    fault = LATE;
    assert(!run_tool(&s, format, 180) && errno == ETIMEDOUT && !kills && release_data(&s));
    fault = REAPED;
    assert(!run_tool(&s, format, 180) && errno == ETIMEDOUT && kills == 1 && release_data(&s));
    fault = CANCEL;
    assert(!run_tool(&s, format, 180) && errno == EINTR && kills == 1 && release_data(&s));
    unsigned before = spawns;
    assert(!run_tool(&s, format, 180) && errno == EINTR && spawns == before);
    fault = NORMAL;
    s.request.image = "test.raw";
    assert(run_tool(&s, (char *[]){HDIUTIL, "detach", NULL}, 90));
    interrupted = 0;
    s.request.image = NULL;
    fault = STUCK;
    assert(!run_tool(&s, format, 180) && errno == ETIMEDOUT && kills == 1);
    before = spawns;
    s.mounted = true;
    assert(!release_data(&s));
    assert(!run_tool(&s, format, 180) && errno == EBUSY && spawns == before);
    s.mounted = false;
    s.request.image = "test.raw";
    s.attached = true;
    assert(!release_data(&s));
    puts("PASS claimed Data abort, interrupted blank scan, bounded kill and pending tool isolation");
    return 0;
}
"""
    (work / "faults.c").write_text(source)
    with (work / "zero.raw").open("xb") as stream:
        stream.truncate(1 << 20)
    checked([*cc, *flags, "-I", SOURCE.parent, "faults.c", "-o", "faults"], work, env=env)
    print(checked(["./faults"], work))


def template(work):
    source = work / "template"
    for name in ("Library/Apple/key", "Library/Application Support/Apple/signed/file",
                 "Library/Documentation/docs", "Library/WebServer/test", "Library/Other/外部",
                 "Library/AppleOther/independent", "Library/Keychains/empty",
                 "Library/Preferences/settings", "Users/Shared/file", "private/etc/hosts"):
        path = source / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(name.encode() * 310)
    (source / "Users/Shared").chmod(0o1777)
    users = source / "private/var/db/dslocal/nodes/Default/users"
    users.mkdir(parents=True)
    (users / "root.plist").write_bytes(plistlib.dumps({"uid": ["0"]}, fmt=plistlib.FMT_BINARY))
    (source / "alias").symlink_to("Library")
    link = source / "private/etc/relative"
    link.symlink_to("../missing")
    checked(["chmod", "-h", "0644", link], work)
    (work / "restored").mkdir()
    return source


def check_template(work, source, builder):
    file = source / "private/etc/hosts"
    checked(["xattr", "-w", "org.unixnu.fixture", "value", file, source / "Library"], work)
    checked(["chmod", "+a", "everyone allow readattr", file], work)
    expected = checked(["./unit", "source"], work)
    assert checked(["./unit", "restore"], work) == expected
    dest = work / "restored"
    local, links = builder._template_entries(source)
    assert len(list(dest.rglob("*"))) == len(local) - 1 + len(links)
    for name, uid, gid in links:
        path = dest / name
        assert os.readlink(path) == str(SYS_TEMPLATE / name)
        assert (path.lstat().st_uid, path.lstat().st_gid) == (uid, gid)
    for name in local:
        original, restored = source / name, dest / name
        before, after = original.lstat(), restored.lstat()
        assert (before.st_uid, before.st_gid, before.st_mode) == (after.st_uid, after.st_gid, after.st_mode)
        if original.is_symlink():
            assert os.readlink(original) == os.readlink(restored)
        elif stat.S_ISREG(before.st_mode):
            assert original.read_bytes() == restored.read_bytes()

    def reject():
        checked(["./unit", "verify"], work, 1)

    changed = dest / "private/etc/hosts"
    checked(["xattr", "-w", "org.unixnu.fixture", "other", changed], work)
    reject()
    checked(["xattr", "-w", "org.unixnu.fixture", "value", changed], work)
    checked(["chmod", "-N", changed], work)
    reject()
    checked(["chmod", "+a", "everyone allow readattr", changed], work)
    assert checked(["./unit", "verify"], work) == expected
    extra = dest / "unknown"
    extra.touch()
    reject()
    extra.unlink()
    changed.chmod(0o600)
    reject()
    changed.chmod(stat.S_IMODE(file.stat().st_mode))
    changed.write_bytes(b"!" + file.read_bytes()[1:])
    reject()
    changed.write_bytes(file.read_bytes())
    assert checked(["./unit", "verify"], work) == expected
    changed = dest / "alias"
    changed.unlink()
    changed.symlink_to("private")
    reject()
    print("PASS template rules, modes, ACL, xattrs, symlink targets, contents and extra entries")


def check_rejections(work, source):
    output = work / "fresh.raw"
    args = ["./tool", "--image", output, "--bytes", "268435456", "--template", source]
    for extra in (["--initialize"], ["--device", "disk0"], ["--provision"],
                  ["--registry-id", "0x1234"], ["--bytes", "4096"]):
        checked([*args, *extra], work, 64)
    for bad in ("0", "-1", "12345", "18446744073709551616", "0x100000", " 1048576"):
        checked([*args[:4], bad, *args[5:]], work, 64)
    checked(["./tool", "--device", "disk0"], work, 64)
    checked(["./tool", "--lab", "--image", output], work, 64)
    checked(["./tool", "--provision", "--initialize"], work, 64)
    checked(["./tool", "--startup", "--lab"], work, 64)
    for marker in ("private/var/db/.AppleSetupDone", "private/etc/kcpassword", "Users/person",
                   "private/var/db/dslocal/nodes/Default/users/personal.plist", "bad\nname"):
        path = source / marker
        path.write_bytes(plistlib.dumps({"uid": ["501"]}))
        checked(args, work, 65)
        assert not output.exists()
        path.unlink()
    fifo = source / "private/etc/pipe"
    os.mkfifo(fifo)
    checked(args, work, 65)
    fifo.unlink()
    output.write_bytes(b"preserve")
    checked(args, work, 73)
    assert output.read_bytes() == b"preserve"
    output.unlink()
    output.symlink_to(source / "alias")
    checked(args, work, 73)
    assert output.is_symlink()
    output.unlink()
    print("PASS mixed and missing selectors, existing outputs, setup overrides, personal users and special files")


def check_checkpoint(work, fixtures):
    disk = work / "fixture.raw"
    with disk.open("xb") as stream:
        stream.truncate(3 << 20)
    checked(["./unit", "blank"], work)
    with disk.open("r+b") as stream:
        stream.seek(-1, os.SEEK_END)
        stream.write(b"x")
    checked(["./unit", "blank"], work, 1)
    raw = fixtures.wrapped_image(b"x" * fixtures.BLOCK)
    disk.write_bytes(raw)
    checked(["./unit", "checkpoint"], work)
    for block, offset, fmt, value in (
        (0, 40, "<Q", fixtures.BLOCKS + 1), (0, 192, "<Q", 1027),
        (fixtures.MAP, 36, "<I", 2), (fixtures.MAP, 88, "<I", fixtures.BLOCK + 1),
        (fixtures.DESC, 132, "<I", 1), (fixtures.DESC, 148, "<I", 9),
    ):
        modified = raw.copy()
        fixtures.partition.change(modified, block, offset, fmt, value)
        disk.write_bytes(modified)
        checked(["./unit", "checkpoint"], work, 1)
    for offset in (0, (fixtures.DATA + 1) * fixtures.BLOCK - 1):
        modified = raw.copy()
        modified[offset] ^= 1
        disk.write_bytes(modified)
        checked(["./unit", "checkpoint"], work, 1)
    disk.unlink()
    print("PASS nonblank tail, NXSB and wrapped checkpoint maps, objects and continuation blocks")


def check_images(work, source, fixtures):
    if os.geteuid() == 0:
        raise RuntimeError("The private attachment test requires an unprivileged caller")
    builder, apfs = fixtures.builder, fixtures.apfs
    # Exercise both inline and resource-fork compression when provided by macOS.
    for name in ("manpaths", "rc.common"):
        system_file = SYS_TEMPLATE / "private/etc" / name
        if system_file.is_file():
            checked(["ditto", "--preserveHFSCompression", system_file, source / "private/etc" / name], work)
    log = checked(["./unit", "lab-pair"], work)
    for size in (256 << 20, 513 << 20):
        assert f"stage=verified backend=image bytes={size} blocks={size // 4096}" in log
    assert "stage=lab-complete images=2" in log and not list(work.glob(".q8b-lab.*"))
    print("PASS lab loop, two detached private images, 65536 and 131328 APFS blocks")

    # The production verifier permits only signed-template xattrs. Use a
    # separate synthetic tree without the preceding ACL and test-only xattr.
    checked(["chmod", "-N", source / "private/etc/hosts"], work)
    checked(["xattr", "-d", "org.unixnu.fixture", source / "private/etc/hosts", source / "Library"], work)
    digest = checked(["./unit", "source"], work)
    assert digest != apfs.TEMPLATE_DIGEST
    raw, packed = work / "lab.raw", work / "lab.simg"
    size = (260 << 20) + 4096
    result = checked(["./tool", "--image", raw, "--bytes", str(size), "--template", source], work)
    assert "stage=verified" in result and raw.stat().st_size == size
    assert not builder._images(raw)
    builder.pack_image(raw, packed, size // 4096)
    try:
        apfs.validate_image(packed, size // 4096)
    except ValueError as error:
        assert "unconfigured 26C5035r" in str(error), error
    else:
        raise AssertionError("Synthetic template unexpectedly matched the production pin")
    # Compare the native fixture digest to the independent sparse parser.
    with patch.object(apfs, "TEMPLATE_DIGEST", digest):
        assert apfs.validate_image(packed, size // 4096)
    print("PASS native fixture digest matches sparse parser, production template pin rejects fixture")


def main():
    work = Path(tempfile.mkdtemp(prefix="q8b-recovery-data-")).resolve()
    try:
        build(work)
        if sys.platform != "darwin":
            return
        with patch.object(sys, "path", [str(ROOT / "scripts/50-verify"), *sys.path]):
            import test_nvme_apfs as fixtures
        assert fixtures.apfs.TEMPLATE_DIGEST in SOURCE.read_text()
        source = template(work)
        check_template(work, source, fixtures.builder)
        check_rejections(work, source)
        check_checkpoint(work, fixtures)
        if os.getenv("Q8B_TEST_NATIVE_APFS") == "1":
            check_images(work, source, fixtures)
    finally:
        if list(work.glob(".q8b-data.*")) or list(work.glob(".q8b-lab.*")):
            raise RuntimeError(f"Inspect pending image cleanup in {work}")
        shutil.rmtree(work)


if __name__ == "__main__":
    main()
