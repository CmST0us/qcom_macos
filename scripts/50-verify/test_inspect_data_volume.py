"""Synthetic Data metadata and board reads. No device, disk images or host mounts."""

from contextlib import contextmanager, nullcontext, redirect_stderr, redirect_stdout
import hashlib
import importlib
from io import StringIO
import json
import os
from pathlib import Path
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import call, patch
import zlib

from test_two_boot_signin_verify import trial


volume = importlib.import_module("inspect-data-volume")
device = volume.device


class MetadataTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.users = self.root / "Users"
        self.users.mkdir()
        self.owners = {self.users: 0}
        self.template = self.root / "Library/User Template"
        self.template.mkdir(parents=True)
        self.flags = SimpleNamespace(f_flag=os.ST_RDONLY)
        self.enterContext(patch.object(os, "statvfs", return_value=self.flags))
        original = Path.lstat

        def synthetic_owner(path):
            info = original(path)
            if path == self.users or path.parent == self.users:
                uid = self.owners.get(path, 501)
                return os.stat_result((*info[:4], uid, 20, *info[6:]))
            return info

        self.enterContext(patch.object(Path, "lstat", synthetic_owner))

    def test_allowlist_only_reads_metadata_and_does_not_emit_names(self):
        for name in ("Shared", "Guest", "Deleted Users", "_mbsetupuser", ".hidden", "synthetic-private"):
            (self.users / name).mkdir()
        (self.users / "synthetic-private").chmod(0o750)
        (self.users / "redirect").symlink_to("../Library")
        marker = self.root / "private/var/db/.AppleSetupDone"
        marker.parent.mkdir(parents=True)
        marker.touch()
        nested = self.template / "English.lproj"
        nested.mkdir()
        (nested / "plain").touch()
        (nested / "dangling").symlink_to("missing")
        (nested / "directory-link").symlink_to("../../..")
        for name in ("Library/LaunchDaemons/org.unixnu.QcomMacos.renderd.plist",
                     "Library/GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/QcomMacosRender",
                     "Library/PrivilegedHelperTools/QcomMacosUser"):
            target = self.root / name
            target.parent.mkdir(parents=True, exist_ok=True)
            target.touch()
        (target.parent / "QcomMacosLogin").symlink_to("QcomMacosUser")
        original = Path.iterdir

        def allowed(path):
            self.assertIn(path, (self.users, self.template, nested))
            return original(path)

        with patch.object(Path, "iterdir", allowed), patch.object(Path, "open", side_effect=AssertionError), \
                patch.object(os, "readlink", side_effect=AssertionError):
            state = volume.metadata(self.root)
        self.assertEqual(state, dict(
            first_home=dict(uid=501, gid=20, mode="0750", file_id=(self.users / "synthetic-private").stat().st_ino),
            setup_done=True,
            user_template=dict(regular=1, symlinks=2),
            services=dict(renderd=dict(helper=True, launch_daemon=True),
                          account=dict(helper=True, launch_daemon=False),
                          loginlog=dict(helper=False, launch_daemon=False))))

    def test_absent_ambiguous_and_symlinked_entries(self):
        (self.root / "private/var/db").mkdir(parents=True)
        (self.root / "private/var/db/.AppleSetupDone").symlink_to("elsewhere")
        (self.users / "only-link").symlink_to("../Library")
        state = volume.metadata(self.root)
        self.assertIsNone(state["first_home"])
        self.assertFalse(state["setup_done"])
        for name in ("first", "second"):
            (self.users / name).mkdir()
        with self.assertRaisesRegex(ValueError, "不唯一"):
            volume.metadata(self.root)

    def test_ignores_other_uids_and_refuses_mapped_ownership(self):
        other = self.users / "other"
        other.mkdir()
        self.owners[other] = 502
        self.assertIsNone(volume.metadata(self.root)["first_home"])
        self.owners[self.users] = 501
        with self.assertRaisesRegex(ValueError, "属主"):
            volume.metadata(self.root)

    def test_refuses_writable_mount_and_redirected_parents(self):
        self.flags.f_flag = 0
        with self.assertRaisesRegex(ValueError, "只读"):
            volume.metadata(self.root)
        self.flags.f_flag = os.ST_RDONLY
        for relative in ("Users", "Library/User Template", "Library", "private", "Library/LaunchDaemons"):
            with self.subTest(relative=relative):
                path = self.root / relative
                saved = self.root / "saved"
                if path.exists():
                    path.rename(saved)
                path.symlink_to("..")
                with self.assertRaises(ValueError):
                    volume.metadata(self.root)
                path.unlink()
                if saved.exists():
                    saved.rename(path)


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.scratch = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(patch.object(volume.signin, "CAPTURES", self.scratch))
        self.enterContext(patch.object(device, "TRIAL", self.scratch / "lock"))
        self.enterContext(patch("trial_lock.TRIAL", device.TRIAL))
        self.enterContext(patch("trial_lock.BACKUPS", self.scratch / "backups"))
        self.enterContext(patch.object(volume.sys, "platform", "darwin"))
        self.enterContext(patch.object(volume.subprocess, "Popen", side_effect=AssertionError))
        self.enterContext(patch.object(os, "statvfs", return_value=SimpleNamespace(f_flag=os.ST_RDONLY)))
        self.board = self.enterContext(patch.object(device, "inspect_board"))
        self.fixed = self.enterContext(patch.object(device, "check_fixed"))
        self.boot = self.enterContext(patch.object(device, "shell"))
        self.blocks = self.enterContext(patch.object(device, "read_blocks"))
        self.digest = self.enterContext(patch.object(device, "store_digest"))
        self.restore = self.enterContext(patch.object(volume.apfs_data_forensics, "restore"))
        mount = self.scratch / "data-ro"
        mount.mkdir()
        self.mount = self.enterContext(patch.object(volume.apfs_data_forensics, "volume", return_value=nullcontext(mount)))
        self.output = self.enterContext(redirect_stdout(StringIO()))
        self.errors = self.enterContext(redirect_stderr(StringIO()))
        self.prepare(0)

    def prepare(self, index):
        self.info = trial(index)
        self.capture = self.scratch / self.info["tag"]
        self.capture.mkdir()
        self.result = self.capture / "volume-state.json"
        (self.capture / "trial.json").write_text(json.dumps(self.info))
        header = bytearray((1 + device.BITMAP) * device.BLOCK)
        struct.pack_into("<8sIIQ32sI", header, 0, b"SHNGDATA", 1, 64, device.PAGES,
                         bytes.fromhex(self.info["seed_identity"]), self.info["store_generation"])
        struct.pack_into("<I", header, 60, zlib.crc32(header[:60]))
        header[device.BLOCK] = 1 << index
        (self.capture / "store.bin").write_bytes(header)
        self.blocks.return_value = bytes(header)
        self.digest.return_value = self.info["store_after"]
        self.boot.return_value = self.info["boot_id_after"]
        self.board.return_value = self.info["boot_after"]

    def invoke(self):
        return volume.main(["--tag", self.info["tag"]])

    def test_two_snapshots_bind_header_digest_and_boot_under_lock(self):
        with device.trial_lock(device.TRIAL), self.assertRaisesRegex(SystemExit, "in progress"):
            self.invoke()
        self.board.assert_not_called()
        for index in range(2):
            if index:
                self.prepare(index)
            self.assertEqual(self.invoke(), 0)
            state = json.loads(self.result.read_text())
            for key in ("tag", "store_after", "boot_id_after", "store_generation"):
                self.assertEqual(state[key], self.info[key])
            self.assertEqual(state["header_sha256"], hashlib.sha256(self.blocks.return_value).hexdigest())
            image, _, identity, header, adb, start = self.restore.call_args.args
            self.assertEqual((identity, header, adb, start), (self.info["seed_identity"], self.blocks.return_value,
                                                              device.ADB, device.STORE - device.USER_FIRST))
            self.mount.assert_called_with(image)
            self.assertFalse(image.parent.exists())
        self.assertEqual(self.fixed.call_args_list, [call()] * 2)
        self.assertEqual(self.blocks.call_args_list, [call(device.STORE, 1 + device.BITMAP)] * 4)
        self.assertEqual(self.boot.call_args_list, [call("cat /proc/sys/kernel/random/boot_id")] * 4)
        self.assertEqual(self.digest.call_count, 4)

    def test_changed_board_before_or_during_restore_stops_before_mount(self):
        for probe, bad in ((self.boot, self.info["boot_id"]), (self.digest, "f" * 64),
                           (self.blocks, self.blocks.return_value[:-1] + b"x")):
            for during in (False, True):
                with self.subTest(probe=probe, during=during):
                    self.restore.reset_mock()
                    probe.side_effect = [probe.return_value, bad] if during else [bad]
                    self.assertEqual(self.invoke(), 1)
                    probe.side_effect = None
                    self.assertEqual(self.restore.call_count, int(during))
                    self.mount.assert_not_called()
                    self.assertFalse(self.result.exists())

    def test_bad_capture_never_reaches_board(self):
        for fields in (dict(ram_trial="setup"), dict(store_generation=2), dict(store_after=""),
                       dict(boot_id_after=self.info["boot_id"]), dict(tag="q8b-00000000")):
            with self.subTest(fields=fields):
                (self.capture / "trial.json").write_text(json.dumps(self.info | fields))
                self.assertEqual(self.invoke(), 1)
        (self.capture / "trial.json").write_text(json.dumps(self.info))
        store = self.capture / "store.bin"
        store.rename(self.capture / "elsewhere")
        store.symlink_to("elsewhere")
        self.assertEqual(self.invoke(), 1)
        self.board.assert_not_called()

    def test_failed_retry_preserves_evidence_and_hides_paths(self):
        self.result.write_text("previous")
        self.mount.side_effect = PermissionError("synthetic-private")
        self.assertEqual(self.invoke(), 1)
        self.assertEqual(self.result.read_text(), "previous")
        self.assertNotIn("synthetic-private", self.errors.getvalue() + self.output.getvalue())
        self.assertFalse(self.restore.call_args.args[0].parent.exists())

    def test_detach_failure_never_recursively_cleans_the_mounted_tree(self):
        @contextmanager
        def stuck_mount(image):
            mount = image.parent / "data-ro"
            mount.mkdir()
            (mount / "sentinel").touch()
            yield mount
            raise OSError("detach failed")

        self.enterContext(patch.object(tempfile, "tempdir", str(self.scratch)))
        self.mount.side_effect = stuck_mount
        self.assertEqual(self.invoke(), 1)
        image = self.restore.call_args.args[0]
        self.assertTrue((image.parent / "data-ro/sentinel").is_file())
        self.assertFalse(self.result.exists())


if __name__ == "__main__":
    unittest.main()
