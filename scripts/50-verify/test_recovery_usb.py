"""Q8B Recovery writer tests. All inventories are synthetic, all I/O is file-backed."""
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import ctypes
from dataclasses import replace
import hashlib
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
from unittest.mock import Mock, patch
import zipfile
import zlib

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), *sys.path]):
    import recovery_fat as fat
    import recovery_media as media
    import recovery_usb as usb

WRITER = SCRIPTS / "40-deploy/write-recovery-usb.py"
BUILDER = SCRIPTS / "30-storage/build-recovery-media.py"
MIB = 1 << 20


def firmware(index=media.SYSTEM_INDEX_SHA256, *, ufs=False):
    data = bytearray(512)
    data[:2] = b"MZ"
    data[60] = 64
    data[64:70] = b"PE\0\0\x64\xaa"
    data[88:90] = b"\x0b\x02"
    data[156] = 10
    data.extend("Q8B Recovery started\0Wired install\0Wired update\0Q8B listening 54572".encode("utf-16le"))
    if ufs:
        data.extend("\0UFS LUN 0\0".encode("utf-16le"))
    return bytes(data) + bytes.fromhex(index)


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def receipts(folder, metadata):
    manifest = folder / usb.MANIFEST
    manifest.write_bytes((json.dumps(metadata) + "\n").encode())
    sums = f"{metadata['sha256']}  {metadata['image']}\n{sha(manifest)}  {usb.MANIFEST}\n"
    (folder / usb.SUMS).write_bytes(sums.encode("ascii"))


def cli(entry, *args, cwd):
    return subprocess.run([sys.executable, "-I", "-B", str(entry), *map(str, args)], cwd=cwd,
                          capture_output=True, text=True, check=True).stdout


@contextmanager
def flip(path, offset):
    with path.open("r+b", buffering=0) as stream:
        stream.seek(offset)
        byte = stream.read(1)
        stream.seek(offset)
        stream.write(bytes([byte[0] ^ 1]))
        try:
            yield
        finally:
            stream.seek(offset)
            stream.write(byte)


def target(size):
    return usb.Disk("sdb", "Example USB", "FLASH123", size, ("8:16", 47, "boot", "1-4", "7"))


class FileDevice:
    def __init__(self, stream):
        self.stream = stream
        self.events = []

    def transfer(self, offset, view, write):
        self.events.append(("write" if write else "read", offset, len(view)))
        self.stream.seek(offset)
        if write:
            return self.stream.write(view)
        return self.stream.readinto(view)

    def flush(self):
        self.events.append(("flush",))
        self.stream.flush()
        os.fsync(self.stream.fileno())


class ReleaseTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        work = tempfile.TemporaryDirectory()
        cls.addClassCleanup(work.cleanup)
        cls.root = Path(work.name).resolve()
        cls.folder = cls.root / "portable release"
        loader = cls.root / "boot.efi"
        cls.loader_bytes = firmware(ufs=True)
        loader.write_bytes(cls.loader_bytes)
        cls.image = cls.folder / usb.RECOVERY_IMAGES["minimal"]
        if os.name == "nt":
            # The producer uses POSIX directory locking. The writer is portable.
            info = fat.write_image(cls.image, {media.LOADER: cls.loader_bytes})
            receipts(cls.folder, dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B",
                                      system_build="26C5035r", layout_version=3, kind="minimal",
                                      installation_target="J3 NVMe", logical_sector_bytes=512, data_mode="none",
                                      data_bytes=0, firmware_sha256=sha(loader), image=cls.image.name,
                                      sha256=sha(cls.image), **info))
        else:
            cli(BUILDER, "minimal", "--loader", loader, "--out", cls.folder, cwd=cls.root)
        cls.meta = json.loads((cls.folder / usb.MANIFEST).read_bytes())
        cls.size = cls.meta["bytes"]

    def test_relocated_zip_and_extracted_entry_without_repository(self):
        self.assertEqual(self.meta["installation_target"], "J3 NVMe")
        archive = self.folder / "USB writer.zip"
        cli(WRITER, "--package", archive, cwd=self.root)
        with zipfile.ZipFile(archive) as bundle:
            self.assertEqual(set(bundle.namelist()), {"__main__.py", "recovery_usb.py", "release_names.py", WRITER.name})
            bundle.extractall(self.root / "tools")
        self.assertIn(self.meta["sha256"], cli(archive, "--verify-only", cwd=self.root))
        self.assertIn(self.meta["sha256"], cli(self.root / "tools" / WRITER.name, "--verify-only",
                                               "--release", self.folder, cwd=self.root))
        with self.assertRaises(subprocess.CalledProcessError):
            cli(WRITER, "--package", archive, cwd=self.root)

    def test_previous_release_name_and_kind_specific_images(self):
        self.assertEqual(self.meta["image"], "qcom_macos-radxa_q8b-recovery_network.img")
        with tempfile.TemporaryDirectory(dir=self.root) as temp:
            folder = Path(temp)
            legacy = folder / "Q8B-Recovery.img"
            os.link(self.image, legacy)
            receipts(folder, dict(self.meta, image=legacy.name))
            with usb.open_release(folder) as release:
                self.assertEqual(Path(release.image.name), legacy)
            receipts(folder, dict(self.meta, image=usb.RECOVERY_IMAGES["install"]))
            with self.assertRaisesRegex(ValueError, "filename"), usb.open_release(folder):
                self.fail("Accepted an installer filename for a network image")

    def test_reject_inconsistent_receipts_before_probing(self):
        manifest = self.folder / usb.MANIFEST
        sums = self.folder / usb.SUMS
        original = manifest.read_bytes(), sums.read_bytes()
        self.addCleanup(manifest.write_bytes, original[0])
        self.addCleanup(sums.write_bytes, original[1])
        with patch.object(usb, "inventory") as probe, redirect_stderr(io.StringIO()):
            for change in ({"board": "wrong"}, {"layout_version": 2}, {"esp_offset": 0},
                           {"installation_target": usb.UNIVERSAL_TARGET}, {"installation_target": "UFS LUN 0"},
                           {"kind": "install"}, {"bytes": self.size + 512}, {"image": "../other"},
                           {"offsets": {usb.LOADER: 0}}, {"firmware_sha256": "0" * 64},
                           {"logical_sector_bytes": 4096}, {"data_bytes": True}, {"sha256": "a" * 64}):
                with self.subTest(change=change):
                    receipts(self.folder, {**self.meta, **change})
                    self.assertEqual(usb.main(["--release", str(self.folder)]), 1)
            for damaged in (b"", original[1] * 2, original[1][1:], original[1].replace(b"release", b"unknown")):
                manifest.write_bytes(original[0])
                sums.write_bytes(damaged)
                self.assertEqual(usb.main(["--release", str(self.folder)]), 1)
            manifest.write_bytes(b'{"image":"bad",' + original[0][1:])
            with self.assertRaisesRegex(ValueError, "Duplicate"), usb.open_release(self.folder):
                pass
            sums.unlink()
            self.assertEqual(usb.main(["--release", str(self.folder)]), 1)
            probe.assert_not_called()

    @unittest.skipIf(os.name == "nt", "Symlink creation may require Windows privileges")
    def test_reject_symlinked_inputs(self):
        for path in (self.image, self.folder / usb.MANIFEST, self.folder / usb.SUMS):
            moved = self.root / path.name
            path.rename(moved)
            try:
                path.symlink_to(moved)
                with self.assertRaisesRegex(ValueError, "regular"), usb.open_release(self.folder):
                    pass
            finally:
                path.unlink(missing_ok=True)
                moved.rename(path)

    def test_bad_gpts_fat_default_path_firmware_and_unused_tail(self):
        loader = self.meta["offsets"][usb.LOADER]
        with self.image.open("rb") as stream:
            stream.seek(MIB + 36)
            fat_bytes = struct.unpack("<I", stream.read(4))[0] * 512
        for pos, reason in ((450, "MBR"), (512 + 16, "GPT"), (1024, "GPT"),
                            (self.size - 512, "GPT"), (self.size - 1024, "GPT"),
                            (MIB + 11, "boot sector"), (MIB + 6 * 512, "boot sector"),
                            (MIB + 32 * 512 + 8, "chain"), (MIB + 32 * 512 + 8 + fat_bytes, "chain"),
                            (loader - 4096 + 64, "default boot path"), (loader, "firmware"),
                            (self.size - MIB, "SHA-256")):
            with self.subTest(pos=pos), flip(self.image, pos), self.assertRaisesRegex(ValueError, reason):
                with usb.open_release(self.folder):
                    self.fail("Accepted corrupted release")

    def test_read_only_default_cli_and_explicit_confirmation(self):
        disk = target(self.size)
        with usb.open_release(self.folder) as release, patch.object(usb, "inventory", return_value=[disk]), \
                patch.object(usb, "_exclusive") as writer, redirect_stdout(io.StringIO()) as output, \
                redirect_stderr(io.StringIO()):
            with patch.object(usb, "open_release") as source:
                source.return_value.__enter__.return_value = release
                self.assertEqual(usb.main([]), 0)
                self.assertEqual(usb.main(["--target", disk.name, "--dry-run"]), 0)
                self.assertIn(disk.identity(release), output.getvalue())
                self.assertIn(str(disk.capacity), output.getvalue())
                self.assertIn("installation_target=J3 NVMe", output.getvalue())
                for args in (["--write"], ["--write", "--target", disk.name, "--confirm-id", "wrong"],
                             ["--confirm-id", disk.identity(release)], ["--write", "--dry-run"], ["--wri"]):
                    with self.assertRaises(SystemExit):
                        usb.main(args)
            options = dict(write=True, target=disk.name, confirm_id=disk.identity(release), confirm_bytes=disk.capacity)
            for change in (dict(target=None), dict(target=str(self.image)), dict(confirm_bytes=disk.capacity + 512),
                           dict(confirm_id=""), dict(confirm_id=replace(disk, serial="FLASH999").identity(release))):
                with self.assertRaises(ValueError):
                    usb.deploy(release, **{**options, **change})
            writer.assert_not_called()

    def test_recheck_before_exclusive_and_after_lock(self):
        disk = target(self.size)
        with usb.open_release(self.folder) as release, redirect_stdout(io.StringIO()):
            options = dict(write=True, target=disk.name, confirm_id=disk.identity(release), confirm_bytes=disk.capacity)
            for changed in ([], [replace(disk, capacity=disk.capacity + 512)], [replace(disk, serial="FLASH999")],
                            [replace(disk, connection=("8:16", 48, "boot", "1-4", "8"))]):
                with patch.object(usb, "inventory", side_effect=[[disk], changed]), \
                        patch.object(usb, "_exclusive") as writer, self.assertRaisesRegex(ValueError, "reconnected"):
                    usb.deploy(release, **options)
                writer.assert_not_called()
            with patch.object(usb, "inventory", return_value=[disk]), \
                    patch.object(usb, "_exclusive", side_effect=OSError("busy")), \
                    self.assertRaisesRegex(OSError, "busy"):
                usb.deploy(release, **options)
            device = Mock()

            @contextmanager
            def swapped(*_):
                with flip(self.folder / usb.SUMS, 0):
                    yield device

            with patch.object(usb, "inventory", return_value=[disk]), patch.object(usb, "_exclusive", swapped), \
                    self.assertRaisesRegex(ValueError, "Release changed"):
                usb.deploy(release, **options)
            device.transfer.assert_not_called()

    def test_file_backed_end_to_end_and_real_end_of_disk(self):
        with usb.open_release(self.folder) as release, redirect_stdout(io.StringIO()):
            for extra in (0, 512, 3 * MIB + 512):
                disk = target(self.size + extra)
                with self.subTest(extra=extra), tempfile.TemporaryFile(dir=self.root) as file:
                    file.truncate(disk.capacity)
                    file.seek(self.size - usb.BACKUP)
                    file.write(b"!" * usb.BACKUP)
                    if extra > usb.BACKUP:
                        file.seek(self.size)
                        file.write(b"guard")
                    device = FileDevice(file)
                    with patch.object(usb, "inventory", return_value=[disk]), patch.object(usb, "_exclusive") as lock:
                        lock.return_value.__enter__.return_value = device
                        if not extra:
                            result = usb.main(["--release", str(self.folder), "--target", disk.name, "--write",
                                               "--confirm-id", disk.identity(release),
                                               "--confirm-bytes", str(disk.capacity)])
                            self.assertEqual(result, 0)
                        else:
                            usb.deploy(release, target=disk.name, write=True, confirm_id=disk.identity(release),
                                       confirm_bytes=disk.capacity)
                        lock.return_value.__exit__.assert_called_once()
                    writes = [item[1] for item in device.events if item[0] == "write"]
                    self.assertEqual(writes[-2:], [disk.capacity - usb.BACKUP, 0])
                    self.assertEqual(device.events.count(("flush",)), 3)
                    self.assertEqual(file.seek(0, 2), disk.capacity)
                    self.assert_gpt(file, disk.capacity)
                    file.seek(MIB)
                    self.assertEqual(file.read(512), usb._read(release.image, MIB, 512))
                    file.seek(self.meta["offsets"][usb.LOADER])
                    self.assertEqual(file.read(len(self.loader_bytes)), self.loader_bytes)
                    file.seek(self.size - usb.BACKUP)
                    self.assertEqual(file.read(min(usb.BACKUP, extra)), bytes(min(usb.BACKUP, extra)))
                    if extra > usb.BACKUP:
                        self.assertEqual(file.read(5), b"guard")
                    if not extra:
                        file.seek(0)
                        self.assertEqual(hashlib.file_digest(file, "sha256").hexdigest(), self.meta["sha256"])
            self.assertEqual(sha(self.image), self.meta["sha256"])

    def assert_gpt(self, file, capacity):
        last = capacity // 512 - 1
        file.seek(458)
        self.assertEqual(struct.unpack("<I", file.read(4))[0], min(last, 0xffffffff))
        file.seek(1024)
        entries = file.read(16384)
        self.assertEqual(struct.unpack_from("<QQ", entries, 32), (2048, self.size // 512 - 2049))
        for here, other, table in ((1, last, 2), (last, 1, last - 32)):
            file.seek(here * 512)
            header = file.read(512)
            crc = zlib.crc32(header[:16] + bytes(4) + header[20:92])
            self.assertEqual(struct.unpack_from("<IIQQQQ", header, 16), (crc, 0, here, other, 2048, last - 2048))
            self.assertEqual(struct.unpack_from("<QIII", header, 72), (table, 128, 128, zlib.crc32(entries)))
            file.seek(table * 512)
            self.assertEqual(file.read(16384), entries)

    def test_capacity_limits_and_saturated_pmbr(self):
        with usb.open_release(self.folder) as release, redirect_stdout(io.StringIO()):
            small = target(self.size - 512)
            with patch.object(usb, "inventory", return_value=[small]), patch.object(usb, "_exclusive") as writer, \
                    self.assertRaisesRegex(ValueError, "Insufficient"):
                usb.deploy(release, target=small.name, write=True, confirm_id=small.identity(release),
                           confirm_bytes=small.capacity)
            writer.assert_not_called()
        for size in (self.size - 512, self.size + 1, 1 << 63):
            with self.assertRaises(ValueError):
                usb._gpt(self.size, size)
        primary, backup = usb._gpt(self.size, 3 << 40)
        self.assertEqual(primary[458:462], bytes([255]) * 4)
        self.assertEqual(struct.unpack_from("<Q", backup, len(backup) - 512 + 24)[0], (3 << 31) - 1)


class MediaTests(unittest.TestCase):
    @unittest.skipIf(os.name == "nt", "The media builder uses POSIX directory locking")
    def test_minimal_disk_advertises_ufs_only_with_wired_support(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            loader = root / "boot.efi"
            loader.write_bytes(firmware(ufs=True) + "--storage ufs --disk ".encode("utf-16le"))
            target = root / "minimal"
            cli(BUILDER, "minimal", "--loader", loader, "--out", target, "--require-ufs", cwd=root)
            with usb.open_release(target) as package:
                self.assertEqual(package.metadata["installation_target"], usb.UNIVERSAL_TARGET)

    def test_rescue_and_both_install_modes_use_the_media_producer(self):
        system = bytes(4096) + b"System"
        system_sha = hashlib.sha256(system).hexdigest()
        index = hashlib.sha256(bytes.fromhex(system_sha)).hexdigest()
        with tempfile.TemporaryDirectory() as folder, \
                patch.multiple(usb, SYSTEM_SHA=system_sha, SYSTEM_INDEX=index, SYSTEM_SIZE=len(system)), \
                patch.multiple(media, SYSTEM_BYTES=len(system), INDEX_BYTES=32, SYSTEM_INDEX_SHA256=index):
            root = Path(folder)
            boot, source, loader = root / "boot", root / "system", root / "loader"
            loader.write_bytes(firmware(index, ufs=True))
            source.write_bytes(system)
            with boot.open("wb") as stream:
                stream.truncate(512 * MIB)
            metadata = dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                            layout_version=3, logical_sector_bytes=512,
                            firmware_sha256=sha(loader), system_sha256=system_sha, system_index_sha256=index,
                            boot_sha256=sha(boot))
            image = root / usb.RECOVERY_IMAGES["install"]
            data = root / "data"
            data.write_bytes(bytes(8192))
            runtime = {name: root / name for name in media.RUNTIME_FILES}
            for name, path in runtime.items():
                path.write_bytes(name.encode("ascii"))
            with patch.object(media, "write_image") as write, self.assertRaisesRegex(ValueError, "--require-ufs"):
                media.make_image(image, loader=loader, boot=boot, system=source, runtime=runtime,
                                 ufs_esp=True, require_ufs=True, expected_sha256=system_sha)
            write.assert_not_called()
            for kind, mode, kwargs, universal in (("rescue", "none", dict(repair_only=True), True),
                                                  ("install", "prebuilt", dict(data=data, data_blocks=128), False),
                                                  ("install", "on-board", dict(runtime=runtime), False),
                                                  ("install", "on-board", dict(runtime=runtime), True)):
                with self.subTest(mode=mode, universal=universal), \
                        patch.object(media, "_extents", return_value=[(0, 4096, 0), (2, 4096, 4096)]):
                    image = root / usb.RECOVERY_IMAGES[kind]
                    if mode == "on-board" and universal:
                        runtime["KERNEL.BIN"].write_bytes(b"kernel\0q8b-ufs-lun\0")
                    layout = media.make_image(image, loader=loader, boot=boot, system=source,
                                              expected_sha256=system_sha, ufs_esp=True, **kwargs)
                    expected = "UFS LUN 0 + J3 NVMe" if universal else "J3 NVMe"
                    self.assertEqual(layout["installation_target"], expected)
                    with image.open("rb") as stream:
                        header = usb._read(stream, layout["offsets"]["Q8B/MEDIA.BIN"], media.HEADER.size + 32)
                    self.assertEqual(header[:8], b"Q8BMED03" if universal else b"Q8BMED01")
                    self.assertEqual(header[-32:], hashlib.sha256(header[:-32]).digest())
                    receipt = dict(metadata, kind=kind, image=image.name, data_mode=mode,
                                   data_bytes=kwargs.get("data_blocks", 0) * 4096,
                                   sha256=sha(image), **layout)
                    if mode == "on-board":
                        entries = {name: {"bytes": path.stat().st_size, "sha256": sha(path)}
                                   for name, path in runtime.items()}
                        receipt["runtime"] = dict(format="q8b-recovery-runtime-v1", board=metadata["board"],
                                                  system_build=metadata["system_build"], files=entries,
                                                  template_sha256=usb.TEMPLATE_SHA)
                    receipts(root, receipt)
                    with usb.open_release(root) as release:
                        self.assertEqual(release.metadata, receipt)
                    other = usb.NVME_TARGET if universal else usb.UNIVERSAL_TARGET
                    receipts(root, dict(receipt, installation_target=other))
                    with self.assertRaisesRegex(ValueError, "media header|installation target"), usb.open_release(root):
                        self.fail("Accepted a target inconsistent with the media header")


class TransferFailureTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name)
        path = root / usb.RECOVERY_IMAGES["minimal"]
        size = 3 * MIB
        data = bytes(size - usb.PRIMARY - usb.BACKUP)
        with path.open("wb") as stream:
            stream.truncate(size)
        image = path.open("rb", buffering=0)
        self.addCleanup(image.close)
        self.release = usb.Release(image, dict(bytes=size), {path: usb._revision(path.stat())},
                                   ((usb.PRIMARY, len(data), hashlib.sha256(data).digest()),))
        self.disk = target(size + MIB)
        file = tempfile.TemporaryFile(dir=root)
        self.addCleanup(file.close)
        file.truncate(self.disk.capacity)
        self.device = FileDevice(file)

    def test_failed_flush_and_short_transfers_stop_immediately(self):
        for phase in ("write", "read", "flush"):
            with self.subTest(phase=phase):
                device = FileDevice(self.device.stream)
                actual = device.transfer

                def transfer(offset, view, write):
                    length = actual(offset, view, write)
                    return length - int(phase == ("write" if write else "read"))

                device.transfer = transfer
                if phase == "flush":
                    device.flush = Mock(side_effect=OSError("flush failed"))
                with self.assertRaises(OSError):
                    usb._write(device, self.disk, self.release)
                self.assertFalse(any(item[0] == "write" and item[1] == 0 for item in device.events))

    def test_readback_fault_in_payload_old_gpt_mirror_or_primary(self):
        for address in (usb.PRIMARY, 3 * MIB - usb.BACKUP, self.disk.capacity - usb.BACKUP, 0):
            with self.subTest(address=address):
                device = FileDevice(self.device.stream)
                actual = device.transfer

                def corrupt(offset, view, write):
                    length = actual(offset, view, write)
                    if not write and offset == address:
                        view[-1] ^= 1
                    return length

                device.transfer = corrupt
                with self.assertRaisesRegex(OSError, "readback"):
                    usb._write(device, self.disk, self.release)
                self.assertEqual(any(item[0] == "write" and item[1] == 0 for item in device.events), address == 0)

    def test_wrong_source_chunk_never_written(self):
        with patch.object(usb, "_read", return_value=b"bad"), self.assertRaisesRegex(ValueError, "Source changed"):
            usb._write(self.device, self.disk, self.release)
        self.assertEqual(self.device.events, [])

    @unittest.skipIf(os.name == "nt", "POSIX file descriptors")
    def test_posix_transfer_on_regular_files(self):
        import fcntl

        for platform in ("linux", "darwin"):
            with self.subTest(platform=platform), tempfile.TemporaryFile() as stream, \
                    patch.object(sys, "platform", platform), \
                    patch.object(fcntl, "ioctl", return_value=(47).to_bytes(8, sys.byteorder)) as ioctl:
                stream.truncate(self.disk.capacity)
                usb._write(usb._UnixDevice(stream.fileno(), self.disk), self.disk, self.release)
                stream.seek(512)
                self.assertEqual(stream.read(8), b"EFI PART")
                if platform == "darwin":
                    self.assertEqual(ioctl.call_count, 3)
                    ioctl.assert_called_with(stream.fileno(), 0x20006416)

    def test_windows_aligned_transfers_on_regular_file(self):
        stream = self.device.stream
        kernel = Mock()

        def seek(handle, offset, result, whence):
            stream.seek(offset.value)
            return True

        def transfer(handle, buffer, length, count, overlapped, *, write):
            self.assertEqual(buffer.value % 4096, 0)
            view = (ctypes.c_char * length).from_address(buffer.value)
            transferred = stream.write(view) if write else stream.readinto(view)
            ctypes.cast(count, ctypes.POINTER(ctypes.c_uint32))[0] = transferred
            return True

        kernel.SetFilePointerEx.side_effect = seek
        kernel.ReadFile.side_effect = lambda *args: transfer(*args, write=False)
        kernel.WriteFile.side_effect = lambda *args: transfer(*args, write=True)
        kernel.FlushFileBuffers.side_effect = lambda handle: stream.flush() is None
        usb._write(usb._WindowsDevice(kernel, 1), self.disk, self.release)
        self.assertEqual(kernel.FlushFileBuffers.call_count, 3)
        stream.seek(self.disk.capacity - 512)
        self.assertEqual(stream.read(8), b"EFI PART")


class InventoryTests(unittest.TestCase):
    def test_duplicate_or_missing_identity_rejected(self):
        disk = target(1 << 30)
        for devices in ([disk, replace(disk, name="sdc")], [disk, replace(disk, serial="other")],
                        [replace(disk, serial="")], [replace(disk, serial="0000")],
                        [replace(disk, capacity=1)], [replace(disk, model="bad\nname")],
                        [replace(disk, connection=("",))]):
            self.assertEqual(usb._usable(devices), [])

    @unittest.skipIf(os.name == "nt", "Synthetic POSIX device tree")
    def test_linux_fake_sysfs_mount_swap_holder_and_source(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        root = Path(work.name).resolve()
        sysfs, proc = root / "sys", root / "proc"
        port = sysfs / "devices/usb1/1-4"
        block = port / "storage/block/sdb"
        (sysfs / "block").mkdir(parents=True)
        (sysfs / "bus/usb").mkdir(parents=True)
        (sysfs / "dev/block/8:1").mkdir(parents=True)
        (sysfs / "dev/block/8:17").mkdir()
        (block / "holders").mkdir(parents=True)
        (block / "sdb1/holders").mkdir(parents=True)
        (sysfs / "block/sdb").symlink_to(block)
        (port / "subsystem").symlink_to(sysfs / "bus/usb")
        values = {port / "idVendor": "beef", port / "serial": "FLASH123", port / "devnum": "7",
                  port / "removable": "removable", block / "dev": "8:16", block / "sdb1/dev": "8:17",
                  block / "diskseq": "47", block / "size": str(1 << 21), block / "device/model": "Example USB",
                  block / "queue/logical_block_size": "512", block / "ro": "0", block / "removable": "1",
                  proc / "sys/kernel/random/boot_id": "boot", proc / "self/mountinfo": "1 0 8:1 / / rw\n",
                  proc / "swaps": "Filename Type Size Used Priority\n"}
        for path, value in values.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(value)

        def inventory(paths=()):
            return list(usb._linux_disks(paths, sysfs=sysfs, proc=proc))

        with patch.object(usb, "_dev", return_value="8:1"):
            self.assertEqual(inventory(), [target(1 << 30)])
            for path, invalid in ((block / "ro", "1"), (block / "removable", "0"), (port / "removable", "fixed"),
                                  (port / "removable", "unknown"), (block / "queue/logical_block_size", "4096"),
                                  (proc / "self/mountinfo", "1 0 8:1 / / rw\n2 1 8:17 / other rw")):
                path.write_text(invalid)
                self.assertEqual(inventory(), [])
                path.write_text(values[path])
            holder = block / "sdb1/holders/dm-0"
            holder.touch()
            self.assertEqual(inventory(), [])
            holder.unlink()
            (proc / "swaps").write_text(values[proc / "swaps"] + f"{root} file 1 1 1\n")
            with patch.object(usb, "_dev", side_effect=["8:1", "8:17"]):
                self.assertEqual(inventory(), [])
            (proc / "swaps").write_text(values[proc / "swaps"])
            with patch.object(usb, "_dev", side_effect=["8:17", "8:1"]):
                self.assertEqual(inventory([root]), [])
            (block / "diskseq").unlink()
            self.assertEqual(inventory(), [])

    def test_mac_usb_registry_partition_and_host_exclusion(self):
        node = {"Whole": True, "Writable": True, "Removable": True, "Preferred Block Size": 512,
                "BSD Name": "disk4", "BSD Minor": 4, "Size": 1 << 30, "IORegistryEntryID": 123}
        tree = [{"idVendor": 10, "idProduct": 99, "USB Product Name": "Flash Disk", "USB Serial Number": "USB123",
                 "IORegistryEntryID": 55, "locationID": 67, "IORegistryEntryChildren": [node]}]
        volume = {"DeviceIdentifier": "disk4s1", "Mounted": False, "ParentWholeDisk": "disk4"}
        disk = dict(DeviceIdentifier="disk4", Whole=True, Internal=False, BusProtocol="USB", RemovableMedia=True,
                    DeviceBlockSize=512, TotalSize=1 << 30, Writable=True, VirtualOrPhysical="Physical",
                    ParentWholeDisk="disk4")
        listing = {"AllDisksAndPartitions": [{"DeviceIdentifier": "disk4", "Partitions": [volume]}]}

        def query(action, *args):
            if action == "list":
                return listing
            return disk if args[-1] == "disk4" else volume

        mounts = [b"disk1s1 on / (apfs)"]

        def system_command(command, **kwargs):
            if command[0].name == "mount":
                return b"\n".join(mounts)
            return plistlib.dumps(tree)

        with patch.object(usb.subprocess, "check_output", side_effect=system_command), \
                patch.object(usb, "_diskutil", side_effect=query), \
                patch.object(Path, "stat", return_value=SimpleNamespace(st_dev=1, st_rdev=42)):
            self.assertEqual([d.name for d in usb._mac_disks([])], ["disk4"])
            mounts.append(b"disk4s2 on removable (msdos)")
            self.assertEqual(list(usb._mac_disks([])), [])
            mounts.pop()
            with patch.dict(tree[0], {"USB Serial Number": ""}):
                self.assertEqual(list(usb._mac_disks([])), [])
            for change in ({"Internal": True}, {"Internal": None}, {"RemovableMedia": False}, {"Writable": False},
                           {"VirtualOrPhysical": "Virtual"}, {"BusProtocol": "PCI"}, {"DeviceBlockSize": 4096}):
                with patch.dict(disk, change):
                    self.assertEqual(list(usb._mac_disks([])), [])
            for change in ({"Mounted": True}, {"Content": "Apple_APFS"}, {"MountPoint": "busy"},
                           {"ParentWholeDisk": "disk5"}):
                with patch.dict(volume, change):
                    self.assertEqual(list(usb._mac_disks([])), [])
            with patch.object(Path, "stat", return_value=SimpleNamespace(st_dev=42, st_rdev=42)):
                self.assertEqual(list(usb._mac_disks([])), [])

    def test_windows_raw_policy_and_open_handle_checks(self):
        row = dict(usb=7, style=0, sector=512, partitions=0, boot=False, system=False, startup=False,
                   cluster=False, offline=False, readonly=False, number=3, serial="USB123", model="Flash Disk",
                   size=1 << 30, pnp="USBSTOR", parent="USB", arrival=123)
        with patch.object(usb, "_powershell", return_value=json.dumps([row])) as powershell:
            disk, = usb._windows_disks([Path("test.img")])
            self.assertEqual(disk.name, "PhysicalDrive3")
            self.assertIn("test.img", powershell.call_args.kwargs["Q8B_USB_INPUTS"])
            for change in ({"usb": 8}, {"style": 2}, {"partitions": 1}, {"boot": True}, {"system": True},
                           {"startup": True}, {"readonly": True}, {"offline": True}, {"sector": 4096},
                           {"arrival": None}, {"parent": ""}, {"serial": None}):
                powershell.return_value = json.dumps([{**row, **change}])
                self.assertEqual(list(usb._windows_disks([])), [])
        desc = bytearray(40)
        desc[10] = 1
        struct.pack_into("<II", desc, 24, 40, 7)
        replies = {0x2d1400: bytes(desc) + b"USB123\0", 0x2d0c14: struct.pack("<IBBBB", 8, 1, 0, 1, 0),
                   0x2d1080: struct.pack("<III", 7, 3, 0), 0x700a0: bytes(20) + struct.pack("<IQ", 512, 1 << 30),
                   0x70050: struct.pack("<II", 2, 0)}
        device = usb._WindowsDevice(None, None)
        device.ioctl = lambda code, *args: replies[code]
        with patch.object(usb, "_powershell", return_value="123") as query:
            device.check(disk)
            for key, response in ((0x2d1400, bytes(desc) + b"new\0"), (0x2d0c14, bytes(8)),
                                  (0x2d1080, struct.pack("<III", 7, 4, 0)), (0x700a0, bytes(32)),
                                  (0x70050, struct.pack("<II", 1, 1))):
                with patch.dict(replies, {key: response}), self.assertRaises(ValueError):
                    device.check(disk)
            query.return_value = "124"
            with self.assertRaisesRegex(ValueError, "reconnected"):
                device.check(disk)

    @unittest.skipIf(os.name == "nt", "POSIX handle checks")
    def test_unix_exclusive_open_validates_live_handle_and_releases_on_failure(self):
        import fcntl

        linux = target(1 << 30)
        mac = replace(linux, name="disk4", connection=(123, 55, 67, "4"))
        for platform, disk, mode, ioctls in (
                ("linux", linux, stat.S_IFBLK, {0x80081280: 47, 0x1268: 512, 0x80081272: 1 << 30, 0x125e: 0}),
                ("darwin", mac, stat.S_IFCHR, {0x40046418: 512, 0x40086419: 1 << 21, 0x40086421: 1, 0x4004641d: 1})):
            def ioctl(fd, code, data):
                return ioctls[code].to_bytes(len(data), sys.byteorder)

            opened = SimpleNamespace(st_mode=mode, st_rdev=4)
            with self.subTest(platform=platform), patch.object(sys, "platform", platform), \
                    patch.object(os, "O_DIRECT", 0x4000, create=True), patch.object(os, "O_EXLOCK", 32, create=True), \
                    patch.object(os, "open", return_value=123) as op, patch.object(os, "close") as close, \
                    patch.object(os, "fstat", return_value=opened), patch.object(usb, "_dev", return_value="8:16"), \
                    patch.object(os, "minor", return_value=4), patch.object(fcntl, "ioctl", side_effect=ioctl), \
                    patch.object(fcntl, "flock") as flock, \
                    patch.object(usb, "inventory", return_value=[linux]) as devices, \
                    patch.object(usb, "_mac_media", return_value=[mac]) as registry:
                with usb._exclusive(disk, None) as handle:
                    self.assertEqual(handle.fd, 123)
                    close.assert_not_called()
                    if platform == "linux":
                        flock.assert_called_once_with(123, fcntl.LOCK_EX | fcntl.LOCK_NB)
                        with patch.dict(ioctls, {0x80081280: 48}), patch.object(os, "write") as write, \
                                self.assertRaisesRegex(ValueError, "media changed"):
                            handle.transfer(0, bytes(512), True)
                        write.assert_not_called()
                close.assert_called_once_with(123)
                flags = op.call_args.args[1]
                self.assertTrue(flags & (os.O_EXCL if platform == "linux" else os.O_EXLOCK))
                self.assertTrue(flags & os.O_NOFOLLOW)
                changed = {0x80081280: 48} if platform == "linux" else {0x40086421: 0}
                with patch.dict(ioctls, changed), self.assertRaises(ValueError), usb._exclusive(disk, None):
                    self.fail("Unlocked or replaced target accepted")
                devices.return_value = registry.return_value = []
                with self.assertRaisesRegex(ValueError, "reconnected"), usb._exclusive(disk, None):
                    self.fail("Stale target accepted")
                self.assertEqual(close.call_count, 3)

    def test_win32_exclusive_open_and_close_on_identity_failure(self):
        kernel = Mock()
        kernel.CreateFileW.return_value = 0x123456789
        disk = replace(target(1 << 30), name="PhysicalDrive3")
        with patch.object(sys, "platform", "win32"), \
                patch.object(ctypes, "WinDLL", return_value=kernel, create=True), \
                patch.object(usb._WindowsDevice, "check", side_effect=ValueError("reconnected")), \
                self.assertRaisesRegex(ValueError, "reconnected"), usb._exclusive(disk, None):
            self.fail("Accepted mismatched device")
        self.assertEqual(kernel.CreateFileW.call_args.args[2], 0)
        self.assertEqual(kernel.CloseHandle.call_args.args[0].value, 0x123456789)
        kernel.WriteFile.assert_not_called()


if __name__ == "__main__":
    unittest.main()
