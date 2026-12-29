"""Use the pinned DBR codec on synthetic pages. All macOS disk commands are simulated."""
from contextlib import ExitStack, redirect_stderr
import errno
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from uuid import UUID


SCRIPT = Path(__file__).resolve().parents[1] / "30-storage/grow-data-seed.py"
spec = importlib.util.spec_from_file_location("grow_data_seed", SCRIPT)
grow = importlib.util.module_from_spec(spec)
spec.loader.exec_module(grow)

PAGE = 4096
BASE = 10 * 1024**3
BLOCKS = 26806988
TARGET = 109801422848
CONTAINER = UUID(int=1)
VOLUME = UUID(int=2)
OTHER = UUID(int=3)
RESIZE = ["diskutil", "apfs", "resizeContainer", "disk42", "0"]
FSCK = ["fsck_apfs", "-n", "/dev/rdisk41"]
DETACH = ["hdiutil", "detach", "disk41"]


def fixture():
    pages = bytearray(2 * PAGE)
    struct.pack_into("<4sIQ", pages, 32, b"NXSB", PAGE, BASE // PAGE)
    pages[72:88] = CONTAINER.bytes
    struct.pack_into("<Q", pages, 184, 1024)
    pages[PAGE + 32:PAGE + 36] = b"APSB"
    pages[PAGE + 240:PAGE + 256] = VOLUME.bytes
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, PAGE, BASE, 1, 0, len(pages)) + pages


class GrowDataSeedTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory(prefix="test-q8b-grow-"))).resolve()
        stack.enter_context(redirect_stderr(io.StringIO()))
        stack.enter_context(patch.object(sys, "platform", "darwin"))
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(subprocess, "check_output", side_effect=self.simulate))
        self.base = root / "base.dbr"
        self.base.write_bytes(fixture())
        self.output = root / "destination/data.dbr"
        self.receipt = root / "destination/data.dbr.json"
        self.calls = []
        self.attached = False
        self.still_attached = False
        self.failure = None
        self.blocks = BLOCKS
        self.changed_uuid = None
        self.entities = [{"dev-entry": "/dev/disk42", "content-hint": "EF57347C-0000-11AA-AA11-00306543ECAC"},
                         {"dev-entry": "/dev/disk42s1"}, {"dev-entry": "/dev/disk41"}]
        self.media = dict(DeviceIdentifier="disk41", ParentWholeDisk="disk41", VirtualOrPhysical="Virtual",
                          BusProtocol="Disk Image", MountPoint="", Size=TARGET, TotalSize=TARGET)
        self.volume = dict(DeviceIdentifier="disk42s1", Name="Data", APFSVolumeUUID=str(VOLUME))
        self.container = dict(ContainerReference="disk42", PhysicalStores=[dict(DeviceIdentifier="disk41")],
                              APFSContainerUUID=str(CONTAINER), Volumes=[self.volume], CapacityCeiling=TARGET)

    def simulate(self, command, **kwargs):
        self.calls.append(command)
        if command == self.failure:
            raise subprocess.CalledProcessError(1, command)
        if command[:2] == ["hdiutil", "attach"]:
            self.assertFalse(self.attached)
            self.attached = True
            self.raw = Path(command[-1])
            self.assertEqual(self.raw.parent.parent, self.output.parent)
            self.assertEqual(self.raw.stat().st_size, TARGET)
            self.assertLess(self.raw.stat().st_blocks * 512, 1024**2)
            options = ["-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-nobrowse", "-plist"]
            self.media["Writable"] = RESIZE not in self.calls
            if not self.media["Writable"]:
                options.append("-readonly")
                self.assertEqual(self.raw.name, "restored.raw")
            self.assertEqual(command[2:-1], options)
            return plistlib.dumps({"system-entities": self.entities})
        if command == ["hdiutil", "info", "-plist"]:
            images = [{"image-path": "unrelated.raw", "system-entities": [{"dev-entry": "/dev/disk1"}]}]
            if self.attached:
                images.append({"image-path": str(self.raw), "system-entities": self.entities,
                               "writeable": self.media["Writable"]})
            return plistlib.dumps(dict(images=images))
        if command == ["diskutil", "info", "-plist", "disk41"]:
            return plistlib.dumps(self.media)
        if command == ["diskutil", "apfs", "list", "-plist", "disk42"]:
            return plistlib.dumps(dict(Containers=[self.container]))
        if command == RESIZE:
            self.assertTrue(self.attached and self.media["Writable"])
            with self.raw.open("r+b") as stream:
                stream.seek(40)
                stream.write(struct.pack("<Q", self.blocks))
                if self.changed_uuid is not None:
                    stream.seek(self.changed_uuid)
                    stream.write(OTHER.bytes)
                stream.seek(TARGET - 1)
                stream.write(b"Q")
            return b""
        if command == FSCK:
            self.assertTrue(self.attached)
            self.assertFalse(self.media["Writable"])
            with self.raw.open("rb") as stream:
                stream.seek(TARGET - 1)
                self.assertEqual(stream.read(1), b"Q")
            return b""
        if command == DETACH:
            self.assertTrue(self.attached)
            self.attached = self.still_attached
            return b""
        self.fail(f"unexpected command {command}")

    def build(self):
        return grow.grow(self.base, TARGET, self.output)

    def test_sparse_seek_failure_after_first_extent_stops_before_publication(self):
        for code in (errno.EIO, errno.EINVAL):
            self.calls.clear()
            # There is another nonzero page at TARGET - PAGE.
            seeks = [0, 2 * PAGE, OSError(code, "SEEK_DATA failed")]
            with self.subTest(code=code), patch.object(os, "lseek", side_effect=seeks) as seek:
                with self.assertRaises(OSError) as raised:
                    self.build()
                self.assertEqual(raised.exception.errno, code)
                self.assertEqual(seek.call_args.args[1:], (2 * PAGE, os.SEEK_DATA))
                self.assertNotIn(FSCK, self.calls)
                self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_only_seek_data_enxio_ends_the_scan(self):
        self.assertIsNot(grow.GROW["packed_ramdisk"].data_ranges, grow.data_ranges)
        with self.base.open("rb") as source:
            end = OSError(errno.ENXIO, "no more data")
            with patch.object(os, "lseek", side_effect=[0, PAGE, end]):
                self.assertEqual(list(grow.packed_ramdisk.data_ranges(source, TARGET)), [(0, PAGE)])
            with patch.object(os, "lseek", side_effect=[0, end]), self.assertRaises(OSError):
                list(grow.packed_ramdisk.data_ranges(source, TARGET))

    def test_exact_sparse_round_trip_and_reuse(self):
        report = self.build()
        self.assertFalse(report["reused"])
        self.assertEqual((report["bytes"], report["blocks"]), (TARGET, BLOCKS))
        self.assertNotEqual(TARGET % 1024**3, 0)
        self.assertEqual((report["container_uuid"], report["volume_uuid"]), (str(CONTAINER), str(VOLUME)))
        self.assertEqual(self.base.read_bytes(), fixture())
        self.assertEqual([c for c in self.calls if c in (RESIZE, DETACH, FSCK)], [RESIZE, DETACH, FSCK, DETACH])
        self.assertFalse(self.attached)
        self.assertEqual(set(self.output.parent.iterdir()), {self.output, self.receipt})
        self.assertEqual(json.loads(self.receipt.read_bytes()), {k: v for k, v in report.items() if k != "reused"})
        before = self.output.stat()
        self.assertEqual(before.st_mode & 0o777, 0o600)
        self.assertEqual(before.st_nlink, 1)
        data = self.output.read_bytes()
        size, extents = grow.packed_ramdisk.regions(data)
        self.assertEqual(size, TARGET)
        self.assertEqual(struct.unpack_from("<Q", extents[0][1], 40)[0], BLOCKS)
        self.assertEqual(extents[-1][0], TARGET - PAGE)
        self.assertEqual(report["encoded_sha256"], hashlib.sha256(data).hexdigest())
        self.assertEqual(report["seed_identity"], grow.packed_ramdisk.seed_identity(size, extents))
        self.assertNotEqual(report["seed_identity"], report["base_seed_identity"])
        self.calls.clear()
        self.assertEqual(self.build(), dict(report, reused=True))
        self.assertEqual(self.calls, [])
        after = self.output.stat()
        self.assertEqual((before.st_ino, before.st_ctime_ns), (after.st_ino, after.st_ctime_ns))

    def test_linux_copied_pair_needs_no_mac_commands_or_writes(self):
        report = self.build()
        self.calls.clear()
        copied = self.base.parent / "copy.dbr"
        shutil.copyfile(self.output, copied)
        shutil.copyfile(self.receipt, copied.with_name("copy.dbr.json"))
        with patch.object(sys, "platform", "linux"), patch.object(Path, "mkdir", side_effect=AssertionError):
            self.assertEqual(grow.grow(self.base, TARGET, copied), dict(report, reused=True))
            with self.assertRaisesRegex(ValueError, "macOS"):
                grow.grow(self.base, TARGET, self.base.parent / "missing.dbr")
        self.assertEqual(self.calls, [])

    def test_refuses_invalid_sizes_and_malformed_input_before_attach(self):
        for size in (0, -PAGE, BASE, BASE - PAGE, TARGET + 1, TARGET + 0.0, 1024**4 + PAGE):
            with self.subTest(size=size), self.assertRaises(ValueError):
                grow.grow(self.base, size, self.output)
        for offset in (0, 48 + 32, 48 + 40, 48 + 192, 48 + PAGE + 32):
            blob = bytearray(fixture())
            blob[offset] ^= 1
            self.base.write_bytes(blob)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                self.build()
        self.assertEqual(self.calls, [])

    def test_one_block_short_stops_before_packing(self):
        self.blocks -= 1
        with patch.object(grow.packed_ramdisk, "pack", side_effect=AssertionError("packed rounded size")):
            with self.assertRaisesRegex(ValueError, "26806987 blocks, expected 26806988"):
                self.build()
        self.assertEqual(self.calls.count(DETACH), 1)
        self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_rejects_changed_container_or_volume_after_resize(self):
        for self.changed_uuid in (72, PAGE + 240):
            self.calls.clear()
            with self.subTest(offset=self.changed_uuid), self.assertRaisesRegex(ValueError, "UUID"):
                self.build()
            self.assertNotIn(FSCK, self.calls)
            self.assertEqual(self.calls.count(DETACH), 1)
            self.assertFalse(self.output.exists())

    def test_physical_media_never_resized_or_detached(self):
        self.media["VirtualOrPhysical"] = "Physical"
        with self.assertRaisesRegex(ValueError, "disk image"):
            self.build()
        self.assertNotIn(RESIZE, self.calls)
        self.assertNotIn(DETACH, self.calls)

    def test_foreign_volume_cannot_be_resized(self):
        self.volume["APFSVolumeUUID"] = str(OTHER)
        with self.assertRaisesRegex(ValueError, "Data volume"):
            self.build()
        self.assertNotIn(RESIZE, self.calls)
        self.assertEqual(self.calls.count(DETACH), 1)

    def test_read_only_capacity_must_match_before_fsck(self):
        self.container["CapacityCeiling"] -= PAGE
        with self.assertRaisesRegex(ValueError, "capacity"):
            self.build()
        self.assertNotIn(FSCK, self.calls)
        self.assertEqual(self.calls.count(DETACH), 2)
        self.assertFalse(self.output.exists())

    def test_command_failures_cannot_publish(self):
        for self.failure in (RESIZE, FSCK, DETACH):
            self.calls.clear()
            with self.subTest(command=self.failure), self.assertRaises(subprocess.CalledProcessError):
                self.build()
            self.assertEqual(self.calls.count(DETACH), 2 if self.failure == FSCK else 1)
            self.assertEqual(list(self.output.parent.iterdir()), [])

    def test_detach_success_requires_image_to_disappear(self):
        self.still_attached = True
        with self.assertRaisesRegex(ValueError, "still attached"):
            self.build()
        self.assertEqual(self.calls.count(DETACH), 1)
        self.assertFalse(self.output.exists())
        self.assertFalse(self.receipt.exists())

    def test_reuse_binds_both_payloads_and_the_requested_size(self):
        self.build()
        original = self.output.read_bytes()
        self.calls.clear()
        with self.assertRaises(ValueError):
            grow.grow(self.base, TARGET + PAGE, self.output)
        self.base.write_bytes(fixture()[:-1] + b"X")
        with self.assertRaisesRegex(ValueError, "verified base"):
            self.build()
        self.base.write_bytes(fixture())
        self.output.write_bytes(original[:-1] + b"X")
        with self.assertRaisesRegex(ValueError, "verified receipt"):
            self.build()
        self.output.write_bytes(original)
        self.receipt.unlink()
        with self.assertRaisesRegex(ValueError, "requires its .json"):
            self.build()
        self.assertEqual(self.calls, [])
        self.assertEqual(self.output.read_bytes(), original)

    def test_receipt_must_be_complete_unambiguous_and_single_link(self):
        self.build()
        self.calls.clear()
        valid = self.receipt.read_bytes()
        for data in (b"{}", b"!" * 4097, valid.replace(b'"blocks":', b'"blocks": 1, "blocks":'),
                     valid.replace(b'"bytes": 109801422848', b'"bytes": 109801422848.0'),
                     valid.replace(b'"seed_identity": "', b'"seed_identity": "a')):
            self.receipt.write_bytes(data)
            with self.subTest(data=data[:32]), self.assertRaises(ValueError):
                self.build()
        self.receipt.unlink()
        self.receipt.symlink_to(self.base)
        with self.assertRaises(ValueError):
            self.build()
        self.assertEqual(self.calls, [])

    def test_publish_receipt_first_and_retry_after_interruption(self):
        rename = grow.rename_exclusive

        def interrupt(source, destination, directory):
            if destination == self.output:
                self.assertFalse(self.attached)
                self.assertIn(FSCK, self.calls)
                self.assertEqual(json.loads(self.receipt.read_bytes())["bytes"], TARGET)
                self.assertFalse(self.output.exists())
                raise OSError("interrupted")
            rename(source, destination, directory)
            self.assertFalse(source.exists())
            self.assertEqual(destination.stat().st_nlink, 1)

        with patch.object(grow, "rename_exclusive", interrupt), self.assertRaisesRegex(OSError, "interrupted"):
            self.build()
        self.assertEqual(list(self.output.parent.iterdir()), [])
        self.calls.clear()
        self.assertFalse(self.build()["reused"])
        self.assertTrue(self.build()["reused"])

    def test_recovers_matching_orphan_but_preserves_foreign_receipt(self):
        report = self.build()
        self.output.unlink()
        original = self.receipt.lstat()
        self.calls.clear()
        with patch.object(grow, "rename_exclusive", side_effect=OSError(errno.EIO, "commit failed")):
            with self.assertRaises(OSError):
                self.build()
        self.assertFalse(self.output.exists())
        grow.check_unchanged(self.receipt, original)
        self.calls.clear()
        self.assertEqual(self.build(), report)
        grow.check_unchanged(self.receipt, original)
        self.assertIn(FSCK, self.calls)
        self.output.unlink()
        self.receipt.write_bytes(b"{}")
        self.calls.clear()
        with self.assertRaises(ValueError):
            self.build()
        self.assertEqual(self.receipt.read_bytes(), b"{}")
        self.assertEqual(self.calls, [])

    def test_orphan_receipt_pins_both_hashes_across_retries(self):
        self.build()
        self.output.unlink()
        saved = json.loads(self.receipt.read_bytes())
        for field in ("encoded_sha256", "seed_identity"):
            self.calls.clear()
            orphan = grow.encode({**saved, field: "0" * 64})
            self.receipt.write_bytes(orphan)
            original = self.receipt.lstat()
            with self.subTest(field=field), self.assertRaisesRegex(ValueError, "existing receipt"):
                self.build()
            self.assertIn(FSCK, self.calls)
            self.assertFalse(self.output.exists())
            grow.check_unchanged(self.receipt, original)
            self.assertEqual(self.receipt.read_bytes(), orphan)

    def test_interruption_at_commit_leaves_a_reusable_pair(self):
        rename = grow.rename_exclusive

        def interrupt(source, destination, directory):
            rename(source, destination, directory)
            if destination == self.output:
                self.assertFalse(source.exists())
                self.assertEqual(destination.stat().st_nlink, 1)
                raise KeyboardInterrupt

        with patch.object(grow, "rename_exclusive", interrupt), self.assertRaises(KeyboardInterrupt):
            self.build()
        self.calls.clear()
        self.assertTrue(self.build()["reused"])
        self.assertEqual(self.calls, [])

    def test_racing_output_and_replaced_base_fail_closed(self):
        rename = grow.rename_exclusive

        def race(source, destination, directory):
            if destination == racing:
                destination.symlink_to(self.base)
            rename(source, destination, directory)

        for racing in (self.output, self.receipt):
            self.calls.clear()
            with patch.object(grow, "rename_exclusive", race), self.assertRaises(FileExistsError):
                self.build()
            self.assertTrue(racing.is_symlink())
            self.assertEqual(list(self.output.parent.iterdir()), [racing])
            self.assertEqual(self.base.read_bytes(), fixture())
            racing.unlink()
        self.calls.clear()
        pack = grow.packed_ramdisk.pack

        def replace_base(raw, candidate):
            self.base.write_bytes(fixture()[:-1] + b"X")
            return pack(raw, candidate)

        with patch.object(grow.packed_ramdisk, "pack", replace_base), self.assertRaisesRegex(ValueError, "changed"):
            self.build()
        self.assertEqual(list(self.output.parent.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
