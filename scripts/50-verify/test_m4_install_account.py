"""Offline checks for private installation. No account tool or disk command may run."""
from contextlib import ExitStack, contextmanager, redirect_stderr, redirect_stdout
import errno
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import stat
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from uuid import UUID
import warnings


SCRIPT = Path(__file__).resolve().parents[1] / "30-storage/install-account.py"
spec = importlib.util.spec_from_file_location("install_account", SCRIPT)
account = importlib.util.module_from_spec(spec)
with patch.object(sys, "path", sys.path.copy()):
    spec.loader.exec_module(account)
growth = account.growth
SIZE = 109_801_422_848
VOLUME = UUID(int=2)
CONTAINER = UUID(int=3)
NAME = "fixture"
DISPLAY = "模拟显示名"


def home_template(root):
    base = root / account.USER_TEMPLATE
    for part in account.HOME_PARTS:
        (base / part / "Public").mkdir(parents=True)
        (base / part / "Public" / ".localized").write_text(part)
    rules = [dict(Command="CHMOD", Argument="0755", Paths=["/Public"])]
    (base / "__permissions.plist").write_bytes(plistlib.dumps(rules))
    return base


def seed(size, *, container=CONTAINER, volume=VOLUME, configured=False):
    """Only two synthetic metadata pages. No directory records or passwords."""
    pages = bytearray(8192)
    struct.pack_into("<4sIQ", pages, 32, b"NXSB", 4096, size // 4096)
    pages[72:88] = container.bytes
    struct.pack_into("<Q", pages, 184, 123)
    pages[4128:4132] = b"APSB"
    pages[4336:4352] = volume.bytes
    if configured:
        pages[5000:5015] = b".AppleSetupDone"
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, 4096, size, 1, 0, len(pages)) + pages


class PersonalInstallTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.root = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.base = self.root / "blank.dbr"
        self.base.write_bytes(seed(SIZE, container=UUID(int=1)))
        self.image = self.root / "os.dmg"
        self.image.write_bytes(b"fixture")
        self.private = self.root / "private"
        self.private.mkdir(mode=0o700)
        self.output = self.private / "personal.dbr"
        self.args = ["--base", str(self.base), "--output", str(self.output), "--os", str(self.image)]
        self.secret = os.urandom(16).hex() + ":非明文样本"
        self.mounted = False
        self.calls = []
        self.attachments = []
        self.writable = False
        self.template_volume = self.final_volume = VOLUME
        self.final_container = CONTAINER
        self.info = {"DeviceIdentifier": "disk92s1", "ParentWholeDisk": "disk92",
                     "VolumeUUID": str(VOLUME), "MountPoint": "", "GlobalPermissionsEnabled": True,
                     "WritableVolume": False}
        stack.enter_context(patch.object(sys, "platform", "darwin"))
        stack.enter_context(patch.object(account, "require_host"))
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real process")))
        self.maker = stack.enter_context(patch.object(subprocess, "run", side_effect=self.make))
        self.disk = stack.enter_context(patch.object(subprocess, "check_output", side_effect=self.disk_command))
        self.check = stack.enter_context(patch.object(account, "verify_tree"))
        self.prompt = stack.enter_context(patch.object(account.getpass, "getpass", return_value=self.secret))
        stack.enter_context(patch.object(growth, "attach", self.attach))
        stack.enter_context(patch.object(growth, "query", self.query))
        stack.enter_context(patch.object(growth, "grow_image", self.resize))
        stack.enter_context(patch.object(os.path, "ismount", side_effect=lambda path: self.mounted))
        self.flags = stack.enter_context(patch.object(os, "statvfs", return_value=SimpleNamespace(f_flag=os.ST_RDONLY)))

    def make(self, command, **kwargs):
        self.assertEqual(command[command.index(str(account.MAKER)) + 1], str(self.image))
        self.assertEqual(command[command.index("--volume-uuid") + 1], str(VOLUME).upper())
        self.assertIn("--skip-setup", command)
        self.assertNotIn("--auto-login", command)
        self.assertNotIn("--user", command)
        self.assertNotIn(self.secret, str(command))
        self.assertEqual(set(kwargs["env"]), {"PATH", "TMPDIR"})
        self.assertEqual(kwargs["stdout"], subprocess.DEVNULL)
        self.assertEqual(kwargs["stderr"], subprocess.DEVNULL)
        self.assertTrue(kwargs["check"])
        output = Path(command[command.index("--gib") - 1])
        self.assertEqual(output.parent.parent, self.private)
        self.assertEqual(stat.S_IMODE(output.parent.stat().st_mode), 0o700)
        self.assertEqual(kwargs["env"]["TMPDIR"], str(output.parent))
        size = int(command[command.index("--gib") + 1]) << 30
        output.write_bytes(seed(size, volume=self.template_volume, configured=True))

    def resize(self, source, target, raw, candidate):
        self.assertEqual(target, SIZE)
        self.assertLess(source.size, SIZE)
        self.assertEqual(source.volume, str(VOLUME).upper())
        candidate.write_bytes(seed(target, container=self.final_container, volume=self.final_volume, configured=True))
        return growth.check_result(source, growth.read_seed(candidate)[0], target)

    @contextmanager
    def attach(self, raw, seed_info, *, writable):
        self.assertEqual(raw.parent.parent, self.private)
        self.assertEqual(stat.S_IMODE(raw.parent.stat().st_mode), 0o700)
        self.assertEqual(stat.S_IMODE(raw.stat().st_mode), 0o600)
        self.assertEqual(raw.stat().st_size, SIZE)
        self.assertLess(raw.stat().st_blocks * 512, 1 << 20)
        if writable:
            self.assertEqual(self.attachments, [(raw, False)])
            self.assertIn("--template", self.args)
        self.attachments.append((raw, writable))
        self.writable = writable
        self.container = seed_info.container
        try:
            yield "disk91", "disk92"
        finally:
            self.writable = False
            self.assertFalse(self.mounted)

    def query(self, *args):
        if args[:2] == ("diskutil", "info"):
            return self.info
        if args == ("hdiutil", "info", "-plist"):
            return {"images": []}
        self.assertEqual(args, ("diskutil", "apfs", "list", "-plist", "disk92"))
        return {"Containers": [dict(ContainerReference="disk92", APFSContainerUUID=self.container,
                                    CapacityCeiling=SIZE,
                                    PhysicalStores=[dict(DeviceIdentifier="disk91")],
                                    Volumes=[dict(DeviceIdentifier="disk92s1", APFSVolumeUUID=str(VOLUME))])]}

    def disk_command(self, command, **kwargs):
        if command[0] == "fsck_apfs":
            self.assertEqual(command[1:], ["-n", str(Path(os.sep) / "dev/rdisk91")])
            self.assertFalse(self.mounted)
            self.assertFalse(self.writable)
            self.calls.append("fsck")
            return b""
        self.calls.append(command[1])
        self.assertEqual(command[0], "diskutil")
        if command[1] == "mount":
            self.assertEqual("readOnly" in command, not self.writable)
            self.assertEqual(command[command.index("-mountOptions") + 1], "owners,nodev,nosuid,noexec")
            self.assertEqual(command[-1], "disk92s1")
            self.info["MountPoint"] = command[-2]
            self.info["WritableVolume"] = self.writable
            if self.writable:
                self.flags.return_value.f_flag = 0
            self.mounted = True
        else:
            self.assertEqual(command, ["diskutil", "unmount", self.info["MountPoint"]])
            self.mounted = False
            self.flags.return_value.f_flag = os.ST_RDONLY
        return b""

    def invoke(self, *extra, stdin="", success=False):
        out, err = io.StringIO(), io.StringIO()
        pipe = io.StringIO(stdin)
        with redirect_stdout(out), redirect_stderr(err), patch.object(sys, "stdin", pipe):
            result = account.main(self.args + list(extra))
        self.assertEqual(result, 0 if success else 1, err.getvalue())
        self.assertNotIn(self.secret, out.getvalue() + err.getvalue())
        self.assertNotIn(DISPLAY, out.getvalue() + err.getvalue())
        self.assertFalse(self.mounted)
        self.assertFalse(list(self.private.glob("q8b-personal-*")))
        return self.maker.call_args

    def use_template(self):
        self.source = self.root / "kit"
        self.template = home_template(self.source)
        self.args[-2:] = ["--template", str(self.source)]
        self.image.unlink()
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.preflight = stack.enter_context(patch.object(account, "check_destinations"))
        self.home_check = stack.enter_context(patch.object(account, "verify_home"))
        self.writes = stack.enter_context(patch.object(account.maker, "write_root"))
        self.add_user = stack.enter_context(patch.object(account.maker, "add_user"))
        self.add_home = stack.enter_context(patch.object(account.maker, "add_home", side_effect=self.copy_home))
        self.cleanup_logs = stack.enter_context(patch.object(account.maker, "remove_volume_logs"))
        self.interactive = stack.enter_context(patch.object(account.maker, "read_account"))
        self.grow = stack.enter_context(patch.object(growth, "grow", side_effect=AssertionError("unexpected resize")))

    def copy_home(self, staged, point, name):
        raw, writable = self.attachments[-1]
        self.assertTrue(self.mounted and self.writable and writable)
        self.assertEqual(point, raw.parent / "mounted")
        self.assertEqual(staged.parent, raw.parent)
        self.assertNotEqual(staged, self.source)
        self.assertEqual(name, NAME)
        self.assertTrue((staged / account.USER_TEMPLATE / "__permissions.plist").is_file())
        with raw.open("r+b") as stream:
            stream.seek(5000)
            stream.write(b".AppleSetupDone")

    def test_template_sparse_round_trip_uses_only_the_private_clone(self):
        self.use_template()
        original = self.base.read_bytes()
        data = dict(name=NAME, real_name=DISPLAY, password=self.secret)
        self.invoke("--user-stdin", stdin=json.dumps(data), success=True)
        self.assertEqual(self.calls, ["fsck", "mount", "unmount", "mount", "unmount", "fsck", "mount", "unmount"])
        self.assertEqual([writable for _, writable in self.attachments], [False, True, False])
        self.assertNotEqual(self.attachments[0][0], self.attachments[2][0])
        staged, point, _ = self.add_home.call_args.args
        self.preflight.assert_called_once_with(point, NAME)
        self.add_user.assert_called_once_with(point / account.NODE, NAME, self.secret, real_name=DISPLAY)
        self.cleanup_logs.assert_called_once_with(point)
        self.assertEqual(self.writes.call_count, 2)
        self.assertEqual(self.writes.call_args_list[0].args, (point / account.SETUP, b"", 0o644))
        path, content, mode = self.writes.call_args_list[1].args
        self.assertEqual((path, mode), (point / account.MANAGED, 0o644))
        self.assertEqual(plistlib.loads(content), {"SkipSetupItems": account.maker.SETUP_SKIP_ITEMS})
        self.assertEqual([c.kwargs["personal"] for c in self.check.call_args_list], [False, False, True])
        self.assertEqual(self.check.call_args.kwargs["expected"], (NAME, DISPLAY))
        self.home_check.assert_called_once_with(point, staged, NAME)
        self.assertEqual(self.base.read_bytes(), original)
        self.assertEqual(list(self.private.iterdir()), [self.output])
        result, _ = growth.read_seed(self.output)
        self.assertEqual(result.size, SIZE)
        self.assertEqual(result.container, str(UUID(int=1)))
        self.assertEqual(result.volume, str(VOLUME))
        self.assertNotEqual(result.identity, growth.read_seed(self.base)[0].identity)
        self.assertEqual(stat.S_IMODE(result.info.st_mode), 0o600)
        self.assertNotIn(self.secret.encode(), self.output.read_bytes())
        for unused in (self.maker, self.prompt, self.interactive, self.grow):
            unused.assert_not_called()

    def test_template_interactive_and_named_account(self):
        self.use_template()

        def read_account(parser, args):
            self.assertTrue(args.interactive_user and args.skip_setup)
            self.assertIsNone(args.user)
            self.assertFalse(args.auto_login or args.user_stdin)
            args.user = NAME + ":" + self.secret
            args.real_name = DISPLAY

        self.interactive.side_effect = read_account
        self.invoke(success=True)
        self.assertEqual(self.check.call_args.kwargs["expected"], (NAME, DISPLAY))
        self.assertEqual(self.add_user.call_args.args[2], self.secret)
        self.output.unlink()
        self.attachments.clear()
        self.invoke("--user", NAME, success=True)
        self.assertEqual(self.prompt.call_count, 2)
        self.assertEqual(self.check.call_args.kwargs["expected"], (NAME, NAME))
        self.interactive.assert_called_once()

    def test_template_is_private_and_stable_after_prompt_begins(self):
        self.use_template()
        permissions = self.template / "__permissions.plist"
        original = permissions.read_bytes()

        def change_input(prompt):
            permissions.write_bytes(plistlib.dumps([dict(Command="CHMOD", Argument="0755", Paths=["../outside"])]))
            return self.secret

        def check_snapshot(staged, point, name):
            self.assertEqual((staged / account.USER_TEMPLATE / "__permissions.plist").read_bytes(), original)
            self.assertEqual(os.environ["TMPDIR"], str(staged.parent))
            self.assertEqual(os.environ["PATH"], os.confstr("CS_PATH"))
            self.copy_home(staged, point, name)

        self.prompt.side_effect = change_input
        self.add_home.side_effect = check_snapshot
        environment = os.environ.copy()
        self.invoke("--user", NAME, success=True)
        self.assertTrue(os.environ.copy() == environment)

    def test_access_denied_stops_before_account_changes_and_reports_the_reason(self):
        self.use_template()
        self.preflight.side_effect = PermissionError(self.secret)
        with redirect_stderr(io.StringIO()) as errors:
            self.assertEqual(account.main(self.args + ["--user", NAME]), 1)
        self.assertIn("原属主", errors.getvalue())
        self.assertNotIn(self.secret, errors.getvalue())
        self.assertEqual(self.calls[-1], "unmount")
        self.writes.assert_not_called()
        self.add_user.assert_not_called()
        self.assertFalse(self.mounted)
        self.assertFalse(list(self.private.iterdir()))

    def test_failed_unmount_does_not_clean_through_a_live_mount(self):
        with self.assertRaisesRegex(account.InstallError, "尚未卸载"):
            with account.private_work(self.private) as work:
                point = work / "mounted"
                point.mkdir()
                marker = point / "placeholder"
                marker.touch()
                self.mounted = True
                raise OSError("unmount failed")
        self.mounted = False
        self.assertTrue(marker.is_file())
        self.assertFalse(self.output.exists())

    def test_template_paths_and_permissions_are_checked_before_prompt_or_mount(self):
        self.use_template()
        permissions = self.template / "__permissions.plist"
        for path in (self.source, self.source / "Library", self.template, self.template / "Non_localized",
                     self.template / "English.lproj/Public/.localized", permissions):
            with self.subTest(path=path.name):
                moved = self.root / "moved"
                path.rename(moved)
                path.symlink_to(moved)
                self.invoke()
                path.unlink()
                moved.rename(path)
        extra = self.template / "English.lproj/extra"
        os.link(permissions, extra)
        self.invoke()
        extra.unlink()
        os.mkfifo(extra)
        self.invoke()
        extra.unlink()
        for path in ("../Library", "/../../outside", "//other", "Public/../..", "Public/../../outside", "/"):
            permissions.write_bytes(plistlib.dumps([dict(Command="CHMOD", Argument="0700", Paths=[path])]))
            self.invoke()
        for malformed in ({}, [False], [dict(Command="CHMOD", Argument="4755", Paths=["Public"])],
                          [dict(Command="CHMOD", Argument="0700", Paths="Public")]):
            permissions.write_bytes(plistlib.dumps(malformed))
            self.invoke()
        permissions.unlink()
        self.invoke()
        self.interactive.assert_not_called()
        self.disk.assert_not_called()
        self.assertFalse(self.output.exists())

    def test_template_rejects_wrong_mount_before_any_writes(self):
        self.use_template()
        for overrides in ({"GlobalPermissionsEnabled": False}, {"WritableVolume": False},
                          {"VolumeUUID": str(UUID(int=9))}, {"DeviceIdentifier": "disk90s1"}):
            def mount(command, **kwargs):
                result = self.disk_command(command, **kwargs)
                if self.writable and command[1] == "mount":
                    self.info.update(overrides)
                return result

            with self.subTest(fields=overrides), patch.dict(self.info):
                self.attachments.clear()
                self.disk.side_effect = mount
                self.invoke("--user", NAME)
                self.assertEqual(self.calls[-1], "unmount")
                self.assertEqual(len(self.attachments), 2)
        self.writes.assert_not_called()
        self.add_user.assert_not_called()
        self.assertFalse(self.output.exists())

    def test_template_rejects_changed_container_and_pack_metadata(self):
        self.use_template()
        pack = growth.packed_ramdisk.pack

        def mismatch(raw, candidate):
            self.assertFalse(self.writable or self.mounted)
            return dict(pack(raw, candidate), sha256="0" * 64)

        with patch.object(growth.packed_ramdisk, "pack", side_effect=mismatch):
            self.invoke("--user", NAME)
        self.attachments.clear()

        def replace_container(staged, point, name):
            self.copy_home(staged, point, name)
            with self.attachments[-1][0].open("r+b") as stream:
                stream.seek(72)
                stream.write(CONTAINER.bytes)

        self.add_home.side_effect = replace_container
        self.invoke("--user", NAME)
        self.assertFalse(self.output.exists())
        self.home_check.assert_not_called()

    def test_template_seek_data_error_after_account_page_cannot_publish(self):
        self.use_template()
        original = self.base.read_bytes()
        seeks = [0, 8192, OSError(errno.EIO, "SEEK_DATA failed")]
        with patch.object(os, "lseek", side_effect=seeks) as seek:
            self.invoke("--user", NAME)
        self.assertEqual(seek.call_args.args[1:], (8192, os.SEEK_DATA))
        self.assertEqual(len(self.attachments), 2)
        self.home_check.assert_not_called()
        self.assertEqual(self.base.read_bytes(), original)
        self.assertEqual(list(self.private.iterdir()), [])

    def test_template_commit_moves_the_only_link_before_cleanup(self):
        self.use_template()
        rename = growth.rename_exclusive

        def commit(source, destination, directory):
            rename(source, destination, directory)
            self.assertEqual(destination, self.output)
            self.assertFalse(source.exists())
            self.assertEqual(destination.stat().st_nlink, 1)

        with patch.object(growth, "rename_exclusive", side_effect=commit) as move:
            self.invoke("--user", NAME, success=True)
        move.assert_called_once()

    def test_template_fsck_and_post_mount_failures_cannot_publish(self):
        self.use_template()

        def fail_final_fsck(command, **kwargs):
            if command[0] == "fsck_apfs" and len(self.attachments) == 3:
                raise subprocess.CalledProcessError(1, [self.secret])
            return self.disk_command(command, **kwargs)

        self.disk.side_effect = fail_final_fsck
        self.invoke("--user", NAME)
        self.assertEqual(len(self.attachments), 3)
        self.home_check.assert_not_called()
        self.attachments.clear()
        self.disk.side_effect = self.disk_command
        self.home_check.side_effect = ValueError(self.secret)
        self.invoke("--user", NAME)
        self.home_check.assert_called_once()
        self.assertFalse(self.output.exists())

    def test_default_upstream_interaction_and_private_publication(self):
        original = self.base.read_bytes()
        command, options = self.invoke(success=True)
        self.assertIn("--interactive-user", command[0])
        self.assertEqual(options["stdin"], subprocess.DEVNULL)
        self.assertNotIn("input", options)
        self.prompt.assert_not_called()
        self.assertEqual([call.kwargs["personal"] for call in self.check.call_args_list], [False, True])
        self.assertEqual(self.calls, ["fsck"] + ["mount", "unmount"] * 2)
        self.assertEqual(self.base.read_bytes(), original)
        self.assertNotIn(b".AppleSetupDone", original)
        self.assertIn(b".AppleSetupDone", self.output.read_bytes())
        self.assertEqual(list(self.private.iterdir()), [self.output])
        result, _ = growth.read_seed(self.output)
        self.assertEqual(result.size, SIZE)
        self.assertEqual(result.volume, str(VOLUME).upper())
        self.assertNotEqual(result.identity, growth.read_seed(self.base)[0].identity)
        self.assertEqual(stat.S_IMODE(result.info.st_mode), 0o600)
        self.assertEqual(result.info.st_nlink, 1)
        self.invoke()
        self.maker.assert_called_once()

    def test_named_input_uses_hidden_confirmation_and_private_pipe(self):
        command, options = self.invoke("--user", NAME, success=True)
        self.assertEqual(self.prompt.call_count, 2)
        self.assertIn("--user-stdin", command[0])
        self.assertEqual(json.loads(options["input"]), dict(name=NAME, password=self.secret))
        self.assertEqual(self.check.call_args.kwargs["expected"], (NAME, NAME))

    def test_controlled_json_preserves_display_name(self):
        data = dict(name=NAME, password=self.secret, real_name=DISPLAY)
        command, options = self.invoke("--user-stdin", stdin=json.dumps(data), success=True)
        self.assertIn("--user-stdin", command[0])
        self.assertEqual(json.loads(options["input"]), data)
        self.assertEqual(self.check.call_args.kwargs["expected"], (NAME, DISPLAY))
        self.prompt.assert_not_called()

    def test_invalid_inputs_and_insecure_terminal_never_reach_the_maker(self):
        self.prompt.side_effect = [self.secret, "different"]
        self.invoke("--user", NAME)
        self.prompt.side_effect = lambda _: warnings.warn("echo", account.getpass.GetPassWarning)
        self.invoke("--user", NAME)
        self.invoke("--user", NAME + ":" + self.secret)
        for raw in ("{", "[]", '{"name":"a","name":"b"}', json.dumps(dict(name=NAME, password="")),
                    json.dumps(dict(name="root", password=self.secret)),
                    json.dumps(dict(name=NAME, password=self.secret, auto_login=True))):
            self.invoke("--user-stdin", stdin=raw)
        self.maker.assert_not_called()
        self.disk.assert_not_called()

    def test_existing_paths_symlinks_permissions_and_wrong_size(self):
        self.output.symlink_to(self.root / "absent")
        self.invoke()
        self.assertTrue(self.output.is_symlink())
        self.output.unlink()
        self.private.chmod(0o755)
        self.invoke()
        self.private.chmod(0o700)
        self.base.write_bytes(seed(10 << 30))
        self.invoke()
        self.base.unlink()
        self.base.symlink_to(self.image)
        self.invoke()
        self.maker.assert_not_called()

    def test_wrong_uuid_or_reused_blank_fails_closed(self):
        for key, value in (("template_volume", UUID(int=5)), ("final_volume", UUID(int=6)),
                           ("final_container", UUID(int=7)), ("final_container", UUID(int=1))):
            with self.subTest(key=key), patch.object(self, key, value):
                self.invoke()
                self.assertFalse(self.output.exists())
        self.base.write_bytes(seed(SIZE, configured=True))
        self.maker.reset_mock()
        self.invoke()
        self.maker.assert_not_called()

    def test_wrong_receipt_or_publicly_readable_candidate_is_rejected(self):
        grow = growth.grow

        def mismatch(*args):
            return dict(grow(*args), seed_identity="0" * 64)

        def wrong_mode(base, target, destination):
            report = grow(base, target, destination)
            destination.chmod(0o644)
            return report

        for error in (mismatch, wrong_mode):
            with self.subTest(error=error.__name__), patch.object(growth, "grow", side_effect=error):
                self.invoke()
                self.assertEqual(list(self.private.iterdir()), [])

    def test_directory_replacement_cannot_redirect_publication(self):
        original = self.private.lstat()
        self.private.rename(self.root / "previous")
        self.private.mkdir(mode=0o700)
        with self.assertRaises(account.InstallError):
            account.publish(growth.read_seed(self.base)[0], self.output, original)
        self.assertTrue(self.base.exists())
        self.assertFalse(self.output.exists())

    def test_unsupported_or_conflicting_arguments_do_not_echo_values(self):
        for extra in (["--auto-login", self.secret], ["--user", NAME, "--user-stdin"], ["--template", self.secret]):
            with redirect_stderr(io.StringIO()) as errors, self.assertRaises(SystemExit):
                account.main(self.args + extra)
            self.assertNotIn(self.secret, errors.getvalue())
        with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            account.main(self.args[:-2])
        self.maker.assert_not_called()

    def test_mount_mismatch_and_writable_mount_are_rejected_and_unmounted(self):
        with patch.dict(self.info, VolumeUUID=str(UUID(int=5))):
            self.invoke()
        self.flags.return_value.f_flag = 0
        self.invoke()
        self.assertEqual(self.calls, ["fsck", "mount", "unmount"] * 2)
        self.maker.assert_not_called()

    def test_failed_filesystem_check_does_not_create_a_template(self):
        self.disk.side_effect = subprocess.CalledProcessError(1, ["fsck_apfs"])
        self.invoke()
        self.maker.assert_not_called()
        self.assertEqual(list(self.private.iterdir()), [])

    def test_racing_output_or_replaced_base_cannot_publish(self):
        def interfere(point, *, personal, expected):
            if personal:
                self.output.write_bytes(b"other")
        self.check.side_effect = interfere
        self.invoke()
        self.assertEqual(self.output.read_bytes(), b"other")
        self.output.unlink()
        self.check.side_effect = lambda *args, **kwargs: self.base.write_bytes(b"changed")
        self.invoke()
        self.assertFalse(self.output.exists())

    def test_redacts_child_errors_and_removes_grow_receipt(self):
        self.maker.side_effect = subprocess.CalledProcessError(1, [self.secret])
        self.invoke("--user", NAME)
        self.maker.side_effect = self.make
        self.check.side_effect = [None, ValueError(self.secret)]
        self.invoke()
        self.assertEqual(list(self.private.iterdir()), [])


class MountedTreeTests(unittest.TestCase):
    """Use ordinary placeholder files. Only the parser sees synthetic in-memory records."""
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.home = self.root / "Users" / NAME
        self.home.mkdir(parents=True)
        self.home.chmod(0o750)
        self.user = account.NODE / "users" / (NAME + ".plist")
        self.admin = account.NODE / "groups/admin.plist"
        guid = str(UUID(int=8))
        self.records = {
            self.user: dict(uid=["501"], gid=["20"], name=[NAME], realname=[DISPLAY], generateduid=[guid],
                            home=[str(Path(os.sep) / "Users" / NAME)], passwd=["********"],
                            ShadowHashData=[b"opaque"], authentication_authority=[";ShadowHash;fixture"]),
            self.admin: dict(users=[NAME], groupmembers=[guid]),
            account.NODE / "groups/staff.plist": dict(users=[NAME], groupmembers=[guid]),
            account.MANAGED: dict(SkipSetupItems=account.maker.SETUP_SKIP_ITEMS),
        }
        for path in self.records:
            self.touch(path, 0o644 if path == account.MANAGED else 0o600)
        self.touch(account.SETUP, 0o644)
        self.touch(self.home / ".skipbuddy", 0o600)
        stack.enter_context(patch.object(growth, "read_regular", side_effect=self.read))

    def touch(self, path, mode):
        file = self.root / path
        file.parent.mkdir(exist_ok=True, parents=True)
        file.touch()
        file.chmod(mode)

    def read(self, path, limit):
        return plistlib.dumps(self.records[path.relative_to(self.root)]), path.lstat()

    @contextmanager
    def owners(self):
        lstat = Path.lstat

        def metadata(path):
            fields = list(lstat(path))
            fields[4:6] = (501, 20) if path == self.home or self.home in path.parents else (0, 0)
            return os.stat_result(fields)

        with patch.object(Path, "lstat", metadata):
            yield

    def verify(self, personal=True):
        with self.owners():
            account.verify_tree(self.root, personal=personal, expected=(NAME, DISPLAY))

    def blank(self):
        for path in (account.SETUP, account.MANAGED, self.user, self.home / ".skipbuddy"):
            (self.root / path).unlink()
        self.home.rmdir()

    def test_personal_account_is_distinct_from_a_blank_seed(self):
        self.verify()
        with self.assertRaises(account.InstallError):
            self.verify(personal=False)
        self.blank()
        self.verify(personal=False)

    def test_group_links_and_reserved_destinations_stop_before_writing(self):
        self.blank()
        with self.owners(), patch.object(account.maker, "write_root") as write:
            account.check_destinations(self.root, NAME)
            for path in (self.admin, self.admin.parent, self.user.parent, account.NODE, account.MANAGED.parent,
                         Path("Users"), account.SETUP.parent):
                target = self.root / path
                moved = self.root / "moved"
                target.rename(moved)
                target.symlink_to(moved)
                with self.subTest(path=path), self.assertRaises(account.InstallError):
                    account.personalize(self.root, None, {"name": NAME})
                target.unlink()
                moved.rename(target)
            for path in (self.home, self.root / self.user, self.root / account.MANAGED, self.root / account.SETUP):
                path.symlink_to(self.root / "outside")
                with self.assertRaises(account.InstallError):
                    account.check_destinations(self.root, NAME)
                path.unlink()
            os.link(self.root / self.admin, self.root / "alias")
            with self.assertRaises(account.InstallError):
                account.personalize(self.root, None, {"name": NAME})
            write.assert_not_called()

    def test_existing_system_name_cannot_be_taken_by_personal_account(self):
        self.blank()
        self.records[self.user] = dict(uid=["10"], name=["service", NAME.upper()])
        self.touch(self.user, 0o600)
        with self.assertRaisesRegex(account.InstallError, "冲突"):
            self.verify(personal=False)

    def test_home_contents_use_english_overlay_and_reject_missing_files_or_links(self):
        template = self.root / "template"
        home_template(template)
        public = self.home / "Public"
        public.mkdir()
        localized = public / ".localized"
        localized.write_text("English.lproj")
        with self.owners():
            account.verify_home(self.root, template, NAME)
            localized.write_text("Non_localized")
            with self.assertRaises(account.InstallError):
                account.verify_home(self.root, template, NAME)
            localized.unlink()
            with self.assertRaises(account.InstallError):
                account.verify_home(self.root, template, NAME)
            localized.symlink_to(template / account.USER_TEMPLATE / "English.lproj/Public/.localized")
            with self.assertRaises(account.InstallError):
                account.verify_home(self.root, template, NAME)

    def test_login_preferences_and_password_file_rejected(self):
        self.touch(account.PREFERENCES, 0o644)
        self.records[account.PREFERENCES] = {"autoLoginUser": NAME}
        with self.assertRaises(account.InstallError):
            self.verify()
        self.records[account.PREFERENCES] = {}
        self.touch("private/etc/kcpassword", 0o600)
        with self.assertRaises(account.InstallError):
            self.verify()

    def test_wrong_membership_home_or_login_record_rejected(self):
        for record, changes in ((self.admin, {"groupmembers": []}), (self.user, {"uid": ["502"]}),
                                (self.user, {"home": ["other"]}), (self.user, {"realname": ["wrong"]}),
                                (self.user, {"ShadowHashData": [b""]}), (account.MANAGED, {"SkipSetupItems": ["X"]})):
            with patch.dict(self.records[record], changes), self.assertRaises(account.InstallError):
                self.verify()
        self.home.chmod(0o755)
        with self.assertRaises(account.InstallError):
            self.verify()

    def test_unsafe_regular_files_and_directory_links_rejected(self):
        file = self.root / self.user
        file.chmod(0o644)
        with self.assertRaises(account.InstallError):
            self.verify()
        file.chmod(0o600)
        os.link(file, self.root / "alias")
        with self.assertRaises(account.InstallError):
            self.verify()
        (self.root / "alias").unlink()
        users = file.parent
        users.rename(self.root / "moved")
        users.symlink_to(self.root / "moved")
        with self.assertRaises(account.InstallError):
            self.verify()


if __name__ == "__main__":
    unittest.main()
