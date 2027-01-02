"""用小型 FAT32 镜像核对首装文件、可移植运行时和开发入口。"""
from contextlib import ExitStack
import gzip
import hashlib
import os
from pathlib import Path
import runpy
import secrets
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import zipfile

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), *sys.path]):
    import install_boot as boot
    from mk_edl_bundle import read_efi_file
    from mk_esp_image import run_mtools, sha256_file
    from recovery_content import CHUNK, SYSTEM_BYTES


class InstallBootTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(patch.object(sys, "path", [str(SCRIPTS / "lib"), *sys.path]))
        self.root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.esp = self.root / "esp.img"
        self.recovery = self.root / "QcomMacos-RadxaQ8B-ResetData.efi"
        self.handoff = self.root / "handoff.bin"
        self.index = hashlib.shake_256(b"System").digest(len(range(0, SYSTEM_BYTES, CHUNK)) * 32)
        self.app = (b"MZ" + "CABLE.RDY".encode("utf-16le") + b"Q8BCableIndexV01" + self.index
                    + hashlib.shake_256(b"Recovery").digest(512 << 10))
        self.recovery.write_bytes(self.app)
        stack.enter_context(patch.multiple(boot, ESP_BYTES=40 << 20, BUFFER=32 << 10,
                                           SYSTEM_INDEX=hashlib.sha256(self.index).hexdigest()))
        with self.esp.open("xb") as image:
            image.truncate(boot.ESP_BYTES)
        run_mtools(["mformat", "-F", "-i", str(self.esp), "::"])
        run_mtools(["mmd", "-i", str(self.esp), "::/EFI", "::/EFI/BOOT", "::/EFI/Q8B"])
        self.put("BOOT/BOOTAA64.EFI", "CABLE.EFI\0CABLE.RDY\0CABLE.IDX".encode("utf-16le"))
        self.put("Q8B/usb.cpio.gz", gzip.compress(b"070701 Q8B-CABLE-2"))
        self.put("Q8B/AUTO_BOOT.FLAG", b"1")

    def put(self, name, data):
        run_mtools(["mcopy", "-o", "-i", str(self.esp), "-", f"::/EFI/{name}"], data)

    def cable_files(self, image):
        listing = run_mtools(["mdir", "-a", "-b", "-i", str(image), "::/EFI/Q8B/"])
        names = [line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()]
        return {name: read_efi_file(image, "Q8B/" + name) for name in names if name.startswith("CABLE.")}

    def test_relocated_zip_materializes_both_variants_without_mtools(self):
        original = sha256_file(self.esp)
        self.assertEqual(boot.build_handoff(self.esp, self.recovery, self.handoff), self.index)
        self.assertLess(self.handoff.stat().st_size, len(self.app) + len(self.index) + (64 << 10))
        expected = sha256_file(self.recovery)
        self.recovery.unlink()
        session = secrets.token_hex(16)
        package = self.root / "install.zip"
        with zipfile.ZipFile(package, "x") as archive:
            for module in ("install_boot.py", "ufs_layout.py", "recovery_usb.py", "release_names.py"):
                archive.write(SCRIPTS / "lib" / module, module)
            archive.writestr("__main__.py", """\
from pathlib import Path
import sys
import install_boot
esp = Path("esp.img")
install_boot.ESP_BYTES = esp.stat().st_size
install_boot.export_reset(esp, Path("handoff.bin"), Path("reset.efi"), expected=sys.argv[1])
install_boot.materialize(esp, Path("handoff.bin"), Path("ready.img"))
install_boot.materialize(esp, Path("handoff.bin"), Path("cable.img"), session=sys.stdin.read())
""")
        subprocess.run([sys.executable, "-I", "-S", "-B", package, expected], cwd=self.root, check=True,
                       env=dict(os.environ, PATH=""), input=session, text=True)
        self.assertEqual((self.root / "reset.efi").read_bytes(), self.app)
        ready = self.root / "ready.img"
        cable = self.root / "cable.img"
        self.assertEqual(self.cable_files(ready), {"CABLE.EFI": self.app, "CABLE.RDY": self.index})
        self.assertEqual(self.cable_files(cable), {"CABLE.EFI": self.app, "CABLE.IDX": self.index,
                                                   "CABLE.ID": session.encode("ascii")})
        next_session = secrets.token_hex(16)
        another = self.root / "another.img"
        boot.materialize(self.esp, self.handoff, another, session=next_session)
        self.assertEqual(read_efi_file(another, "Q8B/CABLE.ID"), next_session.encode("ascii"))
        self.assertEqual(read_efi_file(cable, "Q8B/CABLE.ID"), session.encode("ascii"))
        for image in (ready, cable):
            self.assertEqual(image.stat().st_size, boot.ESP_BYTES)
            self.assertEqual(read_efi_file(image, "Q8B/AUTO_BOOT.FLAG"), b"1")
        self.assertEqual(sha256_file(self.esp), original)
        self.assertEqual(self.cable_files(self.esp), {})
        self.assertNotIn(session.encode("ascii"), self.handoff.read_bytes())

    def test_export_reset_follows_fragment_order_and_inherits_unchanged_sectors(self):
        with self.esp.open("rb") as image:
            cluster = image.read(boot.SECTOR)[13] * boot.SECTOR
        chain = "::/EFI/Q8B/CABLE.EFI <104-106> <100>"
        with patch("mk_esp_image.run_mtools", return_value=chain):
            mapping = boot._reset_map(self.esp, 3 * cluster + 4)
        high, length, low, tail = struct.unpack("<IIII", mapping)
        self.assertEqual((high - low, length, tail), (4 * cluster, 3 * cluster, 4))
        with self.esp.open("r+b") as image:
            image.seek(high + cluster)
            image.write(b"B" * cluster)
        with zipfile.ZipFile(self.handoff, "x") as archive:
            archive.comment = sha256_file(self.esp).encode("ascii")
            archive.writestr(f"ready/{low}", b"tail".ljust(cluster, b"!"))
            archive.writestr(f"ready/{high - cluster}", b"X" * cluster + b"A" * cluster)
            archive.writestr(f"ready/{high + 2 * cluster}", b"C" * cluster)
            archive.writestr(f"cable/{low}", b"D" * cluster)
            archive.writestr("reset.map", mapping)
        app = b"A" * cluster + b"B" * cluster + b"C" * cluster + b"tail"
        output = self.root / "reset.efi"
        boot.export_reset(self.esp, self.handoff, output, expected=hashlib.sha256(app).hexdigest())
        self.assertEqual(output.read_bytes(), app)

    def test_export_reset_checks_digest_and_preserves_existing_files(self):
        boot.build_handoff(self.esp, self.recovery, self.handoff)
        output = self.root / "reset.efi"
        with self.assertRaisesRegex(ValueError, "digest"):
            boot.export_reset(self.esp, self.handoff, output, expected="0" * 64)
        self.assertFalse(output.exists())
        with self.assertRaises(FileExistsError):
            boot.export_reset(self.esp, self.handoff, self.recovery, expected="0" * 64)
        self.assertEqual(self.recovery.read_bytes(), self.app)
        self.put("Q8B/BOOT_ARGS.TXT", b"different release")
        with self.assertRaisesRegex(ValueError, "clean ESP"):
            boot.export_reset(self.esp, self.handoff, output, expected=sha256_file(self.recovery))
        self.assertFalse(output.exists())

    def test_legacy_handoff_still_installs_and_export_requires_valid_map(self):
        boot.build_handoff(self.esp, self.recovery, self.handoff)
        legacy = self.root / "legacy.bin"
        with zipfile.ZipFile(self.handoff) as archive, zipfile.ZipFile(legacy, "x") as old:
            old.comment = archive.comment
            for entry in archive.infolist():
                if entry.filename != "reset.map":
                    old.writestr(entry.filename, archive.read(entry))
        ready = self.root / "ready.img"
        boot.materialize(self.esp, legacy, ready)
        self.assertEqual(self.cable_files(ready), {"CABLE.EFI": self.app, "CABLE.RDY": self.index})
        output = self.root / "reset.efi"
        expected = sha256_file(self.recovery)
        with self.assertRaisesRegex(ValueError, "map"):
            boot.export_reset(self.esp, legacy, output, expected=expected)
        self.assertFalse(output.exists())
        with zipfile.ZipFile(legacy, "a") as old:
            old.writestr("reset.map", struct.pack("<II", boot.ESP_BYTES, 1))
        with self.assertRaisesRegex(ValueError, "extent"):
            boot.export_reset(self.esp, legacy, output, expected=expected)
        self.assertFalse(output.exists())

    def test_invalid_session_mixed_release_and_out_of_bounds_leave_no_image(self):
        boot.build_handoff(self.esp, self.recovery, self.handoff)
        output = self.root / "install.img"
        for session in ("", "a" * 31, "A" * 32, "é" * 32, "a" * 33):
            with self.subTest(session=session), self.assertRaisesRegex(ValueError, "session"):
                boot.materialize(self.esp, self.handoff, output, session=session)
        with self.assertRaises(FileExistsError):
            boot.materialize(self.esp, self.handoff, self.esp)
        with zipfile.ZipFile(self.handoff, "a") as archive:
            archive.writestr(f"cable/{boot.ESP_BYTES}", bytes(boot.SECTOR))
        with self.assertRaisesRegex(ValueError, "extent"):
            boot.materialize(self.esp, self.handoff, output, session=secrets.token_hex(16))
        self.assertFalse(output.exists())
        self.put("Q8B/BOOT_ARGS.TXT", b"different release")
        with self.assertRaisesRegex(ValueError, "clean ESP"):
            boot.materialize(self.esp, self.handoff, output)
        self.assertFalse(output.exists())

    def test_reject_stale_loader_writer_recovery_and_system_index(self):
        for old, reason in (("CABLE.RDY".encode("utf-16le"), "Recovery support"),
                            (b"Q8BCableIndexV01", "Recovery support"), (self.index, "System index")):
            self.recovery.write_bytes(self.app.replace(old, bytes(len(old)), 1))
            with self.subTest(reason=reason), self.assertRaisesRegex(ValueError, reason):
                boot.handoff_index(self.esp, self.recovery)
        self.recovery.write_bytes(self.app)
        self.put("Q8B/usb.cpio.gz", gzip.compress(b"Q8B-CABLE-1"))
        with self.assertRaisesRegex(ValueError, "USB System writer"):
            boot.handoff_index(self.esp, self.recovery)
        self.put("BOOT/BOOTAA64.EFI", b"old")
        with self.assertRaisesRegex(ValueError, "Q8BStart"):
            boot.handoff_index(self.esp, self.recovery)

    def test_reject_private_files_before_packaging(self):
        self.put("Q8B/PRIVATE.LOG", b"fixture")
        with self.assertRaisesRegex(ValueError, "clean production"):
            boot.build_handoff(self.esp, self.recovery, self.handoff)
        self.assertFalse(self.handoff.exists())

    def test_development_prepare_keeps_media_check_ram_file_and_session(self):
        ram = self.root / "RadxaQ8BRamFastboot.efi"
        ram.write_bytes(b"RAM")
        system = self.root / "userdata-root.img"
        verify = Mock(return_value={})
        with patch("ram_boot.check_application") as check:
            prepare = runpy.run_path(str(SCRIPTS / "40-deploy/install-cable.py"))["prepare"]
        with patch.object(runpy, "run_path", return_value={"verify_media": verify}):
            staged, index, session = prepare(self.esp, self.recovery, system, self.root, ram)
        verify.assert_called_once_with(system, self.esp, full_hash=False)
        check.assert_called_once_with(ram)
        self.assertEqual(index.read_bytes(), self.index)
        self.assertRegex(session, "^[0-9a-f]{32}$")
        self.assertEqual(read_efi_file(staged, "Q8B/RAMFB.EFI"), ram.read_bytes())
        self.assertEqual(self.cable_files(staged), {"CABLE.EFI": self.app, "CABLE.IDX": self.index,
                                                  "CABLE.ID": session.encode("ascii")})
