"""Small APFS metadata fixtures. All elevation, formatting and mounts are simulated."""
from contextlib import ExitStack, contextmanager
import errno
import hashlib
import importlib
import io
import os
from pathlib import Path
import plistlib
from struct import pack, pack_into, unpack_from
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / name) for name in ("lib", "30-storage", "50-verify")] + sys.path):
    import apfs_partition as apfs
    import test_apfs_seed_layout as objects
    from legacy_ufs import FULL
    from ufs_layout import BLOCK
    builder = importlib.import_module("build-apfs-data")

BLOCKS = 96
SIZE = BLOCKS * BLOCK
PRODUCTION_DIGEST = apfs.TEMPLATE_DIGEST
LAYOUT = SimpleNamespace(data_pages=BLOCKS, data_bytes=SIZE, store_first=8, page_first=8, log_first=8 + BLOCKS)
CONTENT = b"original system account".ljust(BLOCK, b"\0")
LINK = b"/System/Library/Templates/Data/Library/Apple"


def template_digest():
    digest = hashlib.sha256()
    digest.update(b"Apple\0" + pack("<IIH", 0, 0, 0o120755) + LINK + b"\0")
    digest.update(b"Users\0" + pack("<IIH", 0, 80, 0o40755) + b"\0")
    digest.update(b"account.plist\0" + pack("<IIH", 0, 0, 0o100600) + b"\0")
    digest.update(hashlib.sha256(CONTENT).digest())
    digest.update(hashlib.sha256().digest() * 2)
    return digest.hexdigest()


def file_tree():
    page = objects.obj(1028, 6, 2, 14)
    records = []
    for oid, parent, name, gid, mode in ((2, 1, b"root", 0, 0o40755), (3, 1, b"private-dir", 0, 0o40700),
                                         (10, 2, b"Apple", 0, 0o120755), (11, 2, b"Users", 80, 0o40755),
                                         (12, 2, b"account.plist", 0, 0o100600)):
        inode = bytearray(92)
        pack_into("<QQ", inode, 0, parent, oid)
        pack_into("<IIH", inode, 72, 0, gid, mode)
        records.append((pack("<Q", 3 << 60 | oid), inode))
        records.append((pack("<QI", 9 << 60 | parent, len(name) + 1) + name + b"\0", pack("<Q", oid)))
    attr = b"com.apple.fs.symlink\0"
    records.append((pack("<QH", 4 << 60 | 10, len(attr)) + attr, pack("<HH", 6, len(LINK) + 1) + LINK + b"\0"))
    records.append((pack("<QQ", 8 << 60 | 12, 0), pack("<QQQ", BLOCK, 90, 0)))
    size = len(records) * 8
    start, end = 56 + size, BLOCK - 40
    key_pos = val_pos = 0
    for index, (key, value) in enumerate(records):
        val_pos += len(value)
        pack_into("<4H", page, 56 + index * 8, key_pos, len(key), val_pos, len(value))
        page[start + key_pos:start + key_pos + len(key)] = key
        page[end - val_pos:end - val_pos + len(value)] = value
        key_pos += len(key)
    pack_into("<HHI4H", page, 32, 3, 0, len(records), 0, size, key_pos, end - val_pos - start - key_pos)
    pack_into("<6IQQ", page, end, 0x42, BLOCK, 0, 0, 0, 0, len(records), 1)
    return page


def fixture():
    pages = objects.fixture()
    for index in (0, objects.DESC + 1):
        pack_into("<Q", pages[index], 40, BLOCKS)
    pack_into("<QQ", pages[objects.VOLUME], 128, 73, 1028)
    pack_into("<Q", pages[objects.VOLUME], 264, 1)
    pages[73] = objects.obj(73, 6, 0x4000000B)
    pack_into("<4IQ", pages[73], 32, 0, 0, 0x40000002, 0x40000002, 74)
    pages[74] = pages[objects.ROOT].copy()
    pack_into("<Q", pages[74], 8, 74)
    pack_into("<Q", pages[74], 504, 1028)
    pack_into("<Q", pages[74], 4048, 75)
    pages[75] = file_tree()
    raw = bytearray(SIZE)
    for addr, page in pages.items():
        page[:8] = objects.fletcher64(page[8:])
        raw[addr * BLOCK:(addr + 1) * BLOCK] = page
    raw[90 * BLOCK:91 * BLOCK] = CONTENT
    return raw


def change(raw, addr, offset, fmt, value):
    start = addr * BLOCK
    pack_into(fmt, raw, start + offset, value)
    raw[start:start + 8] = objects.fletcher64(raw[start + 8:start + BLOCK])


class PartitionTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.work = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.raw = self.work / "raw"
        self.image = self.work / "data.simg"
        self.content = fixture()
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(builder, "FULL", LAYOUT))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", template_digest()))

    def encode(self):
        self.raw.write_bytes(self.content)
        self.image.unlink(missing_ok=True)
        builder.pack_image(self.raw, self.image, BLOCKS)

    def test_full_geometry_and_zero_crc(self):
        self.assertEqual((FULL.store_first, FULL.log_first, FULL.data_pages), (4430080, 31237888, 26807808))
        for initial in (0, 0xffffffff, zlib.crc32(CONTENT)):
            for n in (0, 1, 3, 31, 128):
                self.assertEqual(apfs.crc_zeros(initial, n), zlib.crc32(bytes(BLOCK * n), initial))
            left = apfs.crc_zeros(initial, FULL.data_pages - 31)
            self.assertEqual(apfs.crc_zeros(left, 31), apfs.crc_zeros(initial, FULL.data_pages))

    def test_sparse_interoperability_offsets_and_roundtrip(self):
        for last in (0, 1):
            self.content[-BLOCK:] = bytes([last]) * BLOCK
            self.encode()
            encoded = self.image.read_bytes()
            fields = unpack_from("<I4H4I", encoded)
            self.assertEqual(fields[:7], (0xed26ff3a, 1, 0, 28, 12, BLOCK, BLOCKS))
            self.assertEqual(fields[-1], zlib.crc32(self.content))
            extents = []
            output = bytearray()
            pos = 28
            for _ in range(fields[7]):
                kind, reserved, count, size = unpack_from("<HHII", encoded, pos)
                self.assertEqual(reserved, 0)
                if kind == 0xcac1:
                    extents.append((len(output) // BLOCK, count, pos + 12))
                    output += encoded[pos + 12:pos + size]
                else:
                    self.assertEqual((kind, size), (0xcac3, 12))
                    output += bytes(count * BLOCK)
                pos += size
            self.assertEqual(pos, len(encoded))
            self.assertEqual(output, self.content)
            self.assertEqual(apfs.validate_image(self.image, BLOCKS), extents)
            self.assertEqual(extents[0], (0, 1, 40))
            self.raw.write_bytes(b"old bytes" * BLOCK)
            builder._restore(self.image, self.raw)
            self.assertEqual(self.raw.read_bytes(), self.content)

    def test_empty_checkpoint_slots_must_overwrite_a_previous_install(self):
        self.encode()
        runs = apfs.validate_image(self.image, BLOCKS)
        self.assertIn((objects.DESC, 8), [(first, count) for first, count, _ in runs])
        # The same expanded CRC can conceal old checkpoints on an actual disk.
        self.image.unlink()
        with patch.object(apfs, "checkpoint_descriptors", return_value=(objects.DESC, objects.DESC + 2)):
            builder.pack_image(self.raw, self.image, BLOCKS)
        with self.assertRaisesRegex(ValueError, "sparse hole"):
            apfs.validate_image(self.image, BLOCKS)

    def test_used_header_is_independent_of_template_policy(self):
        page = self.content[:BLOCK]
        change(page, 0, 16, "<Q", 54321)
        change(page, 0, 192, "<Q", 1032)
        change(page, 0, 512, "<16s", b".AppleSetupDone")
        apfs.validate_superblock(page, BLOCKS)
        for offset, value in ((8, 2), (16, 0), (24, 1), (32, 0), (36, 512), (40, BLOCKS - 1)):
            bad = page.copy()
            change(bad, 0, offset, "<I", value)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                apfs.validate_superblock(bad, BLOCKS)
        for bad in (page[:-1], page + b"!", bytes(8) + page[8:]):
            with self.assertRaises(ValueError):
                apfs.validate_superblock(bad, BLOCKS)

    def test_sparse_header_chunk_and_payload_damage(self):
        self.encode()
        good = self.image.read_bytes()
        cases = [(0, 0), (4, 2), (6, 1), (8, 32), (10, 14), (12, 512), (16, BLOCKS + 1), (20, 0),
                 (24, 0), (28, 0xcac2), (28, 0xcac4), (28, 0xcac3), (30, 1), (32, 0), (36, 12),
                 (40 + BLOCK + 4, 0xffffffff), (40 + BLOCK + 8, 13), (len(good) - 20, 1)]
        for offset, value in cases:
            bad = bytearray(good)
            pack_into("<H" if offset in (4, 6, 8, 10, 28, 30) else "<I", bad, offset, value)
            self.image.write_bytes(bad)
            with self.subTest(offset=offset, value=value), self.assertRaises(ValueError):
                apfs.validate_image(self.image, BLOCKS)
        for bad in (good[:11], good[:-1], good + b"x", self.content):
            self.image.write_bytes(bad)
            with self.assertRaises(ValueError):
                apfs.validate_image(self.image, BLOCKS)
        self.image.write_bytes(good)
        with self.assertRaises(ValueError):
            apfs.validate_image(self.image, BLOCKS + 1)
        link = self.work / "link"
        link.symlink_to(self.image)
        with self.assertRaises(ValueError):
            apfs.validate_image(link, BLOCKS)

    def test_recomputed_checksums_do_not_authorize_template_changes(self):
        for addr, offset, fmt, value in (
                (0, 192, "<Q", 1027), (objects.DESC, 36, "<I", 2), (objects.DESC + 1, 40, "<Q", BLOCKS - 1),
                (objects.ROOT, 4048, "<Q", 999), (objects.VOLUME, 704, "<4s", b"Test"),
                (objects.VOLUME, 264, "<Q", 8), (objects.VOLUME, 216, "<Q", 1), (74, 4048, "<Q", 76),
                (75, 56, "<H", 65535), (75, 4056 - 3 * 92 - 2 * 8 + 72, "<I", 501)):
            self.content = fixture()
            change(self.content, addr, offset, fmt, value)
            self.encode()
            with self.subTest(addr=addr, offset=offset), self.assertRaises(ValueError):
                apfs.validate_image(self.image, BLOCKS)
        self.content = fixture()
        self.content[90 * BLOCK] ^= 1
        self.encode()
        with self.assertRaisesRegex(ValueError, "unconfigured"):
            apfs.validate_image(self.image, BLOCKS)

    def test_rejects_setup_overrides_even_across_page_boundaries(self):
        for marker in (b".AppleSetupDone", b".skipbuddy", b"ShadowHashData", b"SkipSetupItems",
                       b"kcpassword", b"autoLoginUser"):
            self.content = fixture()
            offset = 4 * BLOCK - 3
            self.content[offset:offset + len(marker)] = marker
            self.encode()
            with self.subTest(marker=marker), self.assertRaisesRegex(ValueError, "Setup Assistant"):
                apfs.validate_image(self.image, BLOCKS)

    def test_real_pin_rejects_an_otherwise_valid_small_tree(self):
        self.encode()
        with patch.object(apfs, "TEMPLATE_DIGEST", PRODUCTION_DIGEST), \
                self.assertRaisesRegex(ValueError, "unconfigured"):
            apfs.validate_image(self.image, BLOCKS)

    def test_sparse_io_error_stops_encoding(self):
        self.raw.write_bytes(self.content)
        with patch.object(os, "lseek", side_effect=OSError(errno.EIO, "read failed")), self.assertRaises(OSError):
            builder.pack_image(self.raw, self.image, BLOCKS)

    def test_reuse_and_rejection_never_request_privileges(self):
        self.encode()
        with patch.object(sys, "platform", "linux"):
            self.assertTrue(builder.build(self.image))
            self.image.write_bytes(b"damaged")
            with self.assertRaises(ValueError):
                builder.build(self.image)
            self.assertEqual(self.image.read_bytes(), b"damaged")
            self.image.unlink()
            with self.assertRaisesRegex(ValueError, "macOS"):
                builder.build(self.image)

    def test_privileged_child_only_receives_output_stream(self):
        self.encode()
        good = self.image.read_bytes()
        dest = self.work / "out" / "data.simg"

        def emit(command, stdout, check):
            self.assertEqual(command[:5], ["sudo", "--", sys.executable, "-I", "-B"])
            self.assertEqual(command[-1], "--emit")
            self.assertNotIn(str(dest), command)
            self.assertTrue(check)
            self.assertFalse(dest.exists())
            stdout.write(good)

        with patch.object(builder, "_check_inputs"), patch.object(os, "geteuid", return_value=501), \
                patch.object(subprocess, "run", side_effect=emit) as run:
            builder.build(dest)
            builder.build(dest)
            self.assertEqual(run.call_count, 1)
        self.assertEqual(dest.read_bytes(), good)
        self.assertEqual(dest.stat().st_uid, os.geteuid())
        self.assertEqual(list(dest.parent.iterdir()), [dest])

    def test_failed_worker_never_publishes(self):
        with patch.object(builder, "_check_inputs"), patch.object(os, "geteuid", return_value=501), \
                patch.object(subprocess, "run", side_effect=subprocess.CalledProcessError(1, "worker")), \
                self.assertRaises(subprocess.CalledProcessError):
            builder.build(self.image)
        self.assertFalse(list(self.work.iterdir()))

    def test_copy_preserves_local_files_and_links_signed_bundles_as_a_unit(self):
        source = self.work / "template"
        mount = self.work / "mount"
        mount.mkdir()
        for name in ("Library/Apple/bundle/executable", "Library/Preferences/settings",
                     "Library/Keychains/default", "Library/Other/resource", "private/etc/file", "Users/Shared/file"):
            path = source / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.touch()
        (source / "alias").symlink_to("Library", target_is_directory=True)
        (mount / "Library/Other").mkdir(parents=True)
        with patch.object(subprocess, "run") as run, patch.object(os, "lchown") as chown:
            builder._populate(source, mount)
        local = set((self.work / "files.txt").read_text().splitlines())
        expected = {"alias", "Library", "Library/Preferences", "Library/Preferences/settings",
                    "Library/Keychains", "Library/Keychains/default", "Library/Other",
                    "private", "private/etc", "private/etc/file", "Users", "Users/Shared",
                    "Users/Shared/file"}
        self.assertEqual(local, {"."} | {"./" + name for name in expected})
        self.assertEqual([entry.args[0][0] for entry in run.call_args_list], ["mkbom", "ditto"])
        self.assertEqual(run.call_args_list[-1].args[0][-4:], ["--bom", self.work / "files.bom", source, mount])
        self.assertEqual(chown.call_count, 2)
        for relative in ("Library/Apple", "Library/Other/resource"):
            self.assertEqual(os.readlink(mount / relative), "/System/Library/Templates/Data/" + relative)
            info = (source / relative).stat()
            chown.assert_any_call(mount / relative, info.st_uid, info.st_gid)

    def test_template_reuses_only_a_readonly_system_and_leaves_it_attached(self):
        source = self.work / "os"
        for name in ("sbin/launchd", "usr/share/firmlinks"):
            path = source / name
            path.parent.mkdir(parents=True)
            path.touch()
        (source / builder.TEMPLATE).mkdir(parents=True)
        image = {"writeable": False, "system-entities": [{"mount-point": str(source)}]}
        with patch.object(builder, "_images", return_value=[image]), patch.object(Path, "is_mount", return_value=True), \
                patch.object(os, "statvfs", return_value=SimpleNamespace(f_flag=os.ST_RDONLY)):
            with builder._template(self.work / "private") as path:
                self.assertEqual(path, source / builder.TEMPLATE)
            image["writeable"] = True
            with self.assertRaisesRegex(ValueError, "writable"), builder._template(self.work / "private"):
                self.fail("Writable system template was accepted")


class NativeVolumeTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.active = None
        self.calls = []
        self.physical = False
        self.failed_check = False
        self.image = fixture()
        stack.enter_context(patch.object(builder, "FULL", LAYOUT))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", template_digest()))
        stack.enter_context(patch.object(sys, "platform", "darwin"))
        stack.enter_context(patch.object(os, "geteuid", return_value=0))
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(subprocess, "check_output", side_effect=self.simulate))
        stack.enter_context(patch.object(subprocess, "run", side_effect=self.simulate))
        stack.enter_context(patch.object(builder, "_template", self.template))
        stack.enter_context(patch.object(Path, "is_mount", side_effect=lambda: bool(self.active and self.mounted)))
        stack.enter_context(patch.object(os, "statvfs", side_effect=lambda path: SimpleNamespace(
            f_flag=os.ST_RDONLY if self.readonly else 0)))

    @contextmanager
    def template(self, point):
        self.source = point / builder.TEMPLATE
        self.source.mkdir(parents=True)
        yield self.source

    def simulate(self, command, **kwargs):
        program = command[0]
        self.calls.append(list(command))
        if command[:2] == ("hdiutil", "attach"):
            self.assertIsNone(self.active)
            self.raw = Path(command[-1])
            self.assertEqual(self.raw.stat().st_size, SIZE)
            self.readonly = "-readonly" in command
            self.mounted = "-mountpoint" in command
            self.active = {"image-path": str(self.raw), "writeable": not self.readonly,
                           "system-entities": [{"dev-entry": str(Path(os.devnull).with_name("disk41"))}]}
            if self.mounted:
                self.assertIn("-owners", command)
                self.mount = Path(command[command.index("-mountpoint") + 1])
                (self.mount / "Users/Shared").mkdir(parents=True, exist_ok=True)
            return plistlib.dumps(self.active)
        if command[:2] == ("hdiutil", "info"):
            return plistlib.dumps(dict(images=[self.active] if self.active else []))
        if program == "diskutil":
            if command[-1] == "disk41":
                return plistlib.dumps(dict(DeviceIdentifier="disk41", ParentWholeDisk="disk41",
                                           VirtualOrPhysical="Physical" if self.physical else "Virtual",
                                           BusProtocol="Disk Image", Size=SIZE, TotalSize=SIZE,
                                           Writable=not self.readonly, MountPoint=""))
            if command[1] == "info":
                return plistlib.dumps(dict(DeviceIdentifier="disk42s1", ParentWholeDisk="disk42",
                                           MountPoint=str(self.mount), GlobalPermissionsEnabled=True))
            volume = dict(DeviceIdentifier="disk42s1", Name="Data", Roles=[])
            container = dict(ContainerReference="disk42", PhysicalStores=[dict(DeviceIdentifier="disk41")],
                             Volumes=[volume], CapacityCeiling=SIZE)
            return plistlib.dumps(dict(Containers=[container]))
        if program == "newfs_apfs":
            self.assertEqual(command, ["newfs_apfs", "-b", "4096", "-i", "-v", "Data", "disk41"])
            self.assertEqual(self.raw.read_bytes(), bytes(SIZE))
            self.raw.write_bytes(self.image)
        elif program == "mkbom":
            self.assertEqual(command[1:3], ["-s", "-i"])
            self.assertTrue(command[3].is_file())
            command[4].touch()
        elif program == "ditto":
            self.assertTrue(self.mounted and not self.readonly)
            self.assertTrue(command[-3].is_file())
            self.assertEqual(command[-2:], [self.source, self.mount])
            (self.mount / ".fseventsd").mkdir()
        elif program == "fsck_apfs":
            self.assertTrue(self.readonly and not self.mounted)
            self.assertEqual(command, ["fsck_apfs", "-n", str(Path(os.devnull).with_name("rdisk41"))])
            self.assertEqual(self.raw.read_bytes(), self.image)
            if self.failed_check:
                raise subprocess.CalledProcessError(1, command)
        elif command == ["hdiutil", "detach", "disk41"]:
            self.active = None
        else:
            self.fail(f"Unexpected command {command}")
        return b""

    def test_native_first_install_and_readonly_roundtrip(self):
        result = io.BytesIO()
        builder._produce(result)
        self.assertEqual(result.getvalue()[72:76], b"NXSB")
        self.assertEqual(sum(c[0] == "newfs_apfs" for c in self.calls), 1)
        self.assertFalse(any(c[:2] == ["hdiutil", "create"] for c in self.calls))
        self.assertTrue(self.readonly and self.mounted)
        self.assertEqual(sum(c[0] == "fsck_apfs" for c in self.calls), 1)
        self.assertFalse(self.raw.parent.exists())

    def test_refuses_unrelated_device_before_format(self):
        self.physical = True
        with self.assertRaisesRegex(ValueError, "private"):
            builder._produce(io.BytesIO())
        self.assertFalse(any(c[0] == "newfs_apfs" for c in self.calls))
        self.assertIsNone(self.active)

    def test_failed_fsck_detaches_and_returns_no_bytes(self):
        self.failed_check = True
        result = io.BytesIO()
        with self.assertRaises(subprocess.CalledProcessError):
            builder._produce(result)
        self.assertIsNone(self.active)
        self.assertFalse(result.getvalue())
        self.assertFalse(self.raw.parent.exists())


if __name__ == "__main__":
    unittest.main()
