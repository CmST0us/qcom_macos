"""OS-1 file-only replay with a 2 MiB FAT32 ESP and a three-block root image."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib
from io import BytesIO, StringIO
from pathlib import Path
import shutil
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

rehearsal = importlib.import_module("rehearse-ufs-install")
from mk_edl_bundle import build_gpt_4k, write_rawprogram_and_patch  # noqa: E402
from mk_esp_image import run_mtools, sha256_file  # noqa: E402
from ufs_layout import Layout, INIT_DATA, NO_PATCH  # noqa: E402

BLOCK = 4096
TOTAL = 12_288
EFI = 256
USER = EFI + 512
ROOT_BLOCKS = 3
BOOT = b"MZ" + bytes(range(256)) * 12


def make_release(directory):
    write_rawprogram_and_patch(directory, BLOCK, TOTAL, EFI, USER - EFI, USER, ROOT_BLOCKS, 8192, 16)
    main, backup = build_gpt_4k(TOTAL, EFI, USER - 1, USER, TOTAL - 257)
    (directory / "gpt_main0.bin").write_bytes(main)
    (directory / "gpt_backup0.bin").write_bytes(backup)
    (directory / "zero_4k.bin").write_bytes(bytes(BLOCK))

    root = bytearray(ROOT_BLOCKS * BLOCK)
    struct.pack_into("<8sIIQ", root, 0, b"SHNGROOT", 2, 1, len(root))
    root[-1] = 0xAB
    struct.pack_into("<32sQQII32s", root, 24, b"OS", BLOCK, 2 * BLOCK, 512, 1,
                     hashlib.sha256(root[BLOCK:]).digest())
    root[BLOCK - 32:BLOCK] = hashlib.sha256(root[:BLOCK - 32]).digest()
    (directory / "userdata-root.img").write_bytes(root)

    image = directory / "esp.img"
    image.write_bytes(bytes((USER - EFI) * BLOCK))
    run_mtools(["mformat", "-F", "-i", str(image), "::"])
    run_mtools(["mmd", "-i", str(image), "::/EFI", "::/EFI/BOOT", "::/EFI/Q8B"])
    for name, data in (("BOOT/BOOTAA64.EFI", BOOT), ("Q8B/Q8BStart.efi", BOOT), ("Q8B/AUTO_BOOT.FLAG", b"1")):
        run_mtools(["mcopy", "-i", str(image), "-", f"::/EFI/{name}"], data)
    (directory / "SHA256SUMS").write_text("".join(
        f"{sha256_file(path)}  {path.name}\n" for path in sorted(directory.iterdir())))


class RehearsalTests(unittest.TestCase):
    def setUp(self):
        self.assertFalse(rehearsal.BUILD.is_symlink())
        rehearsal.BUILD.mkdir(exist_ok=True)
        temp = tempfile.TemporaryDirectory(prefix="rehearse-install-test-", dir=rehearsal.BUILD)
        self.addCleanup(temp.cleanup)
        self.work = Path(temp.name)
        self.release = self.work / "release"
        self.release.mkdir()
        self.build = self.work / "build"
        self.build.mkdir()
        layout = patch.multiple(rehearsal, TOTAL=TOTAL, USER_FIRST=USER, ROOT_BLOCKS=ROOT_BLOCKS, BUILD=self.build)
        layout.start()
        self.addCleanup(layout.stop)
        make_release(self.release)

    def test_install_fault_and_verified_restore(self):
        before = {path: sha256_file(path) for path in self.release.iterdir()}
        good = (self.release / "esp.img").read_bytes()
        recover = rehearsal.recover

        def inspect_fault(disk, backup, hashes):
            self.assertEqual(Path(disk.name).parent.parent, self.build)
            self.assertEqual(disk.seek(0, 2), TOTAL * BLOCK)
            disk.seek(EFI * BLOCK)
            self.assertEqual(disk.read(len(good)), good.replace(BOOT, b"L" + BOOT[1:], 1))
            self.assertEqual(rehearsal.fat_read(disk, "::/EFI/Q8B/Q8BStart.efi"), BOOT)
            backup.seek(0)
            self.assertEqual(backup.read(), good)
            with self.assertRaisesRegex(ValueError, "esp.img readback"):
                rehearsal.verify_install(disk, hashes)
            with patch.object(rehearsal, "release_file", side_effect=AssertionError):
                elapsed = recover(disk, backup, hashes)
            disk.seek(EFI * BLOCK)
            self.assertEqual(disk.read(len(good)), good)
            return elapsed

        output = StringIO()
        with patch.object(rehearsal, "recover", side_effect=inspect_fault) as restore, redirect_stdout(output):
            self.assertEqual(rehearsal.main(["--release", str(self.release)]), 0)
        restore.assert_called_once()
        self.assertIn("6 programs, 15 patches", output.getvalue())
        self.assertIn("fault detected", output.getvalue())
        self.assertIn("PASS", output.getvalue())
        self.assertEqual(before, {path: sha256_file(path) for path in self.release.iterdir()})
        self.assertEqual(list(self.build.iterdir()), [])

    def test_damaged_backup_aborts_and_cleans_up_after_fault(self):
        recover = rehearsal.recover

        def damage_backup(disk, backup, hashes):
            backup.seek(0)
            backup.write(b"broken")
            with patch.object(rehearsal, "copy_region", side_effect=AssertionError):
                return recover(disk, backup, hashes)

        output = StringIO()
        with patch.object(rehearsal, "recover", side_effect=damage_backup), \
                redirect_stdout(output), redirect_stderr(output):
            self.assertEqual(rehearsal.main(["--release", str(self.release)]), 1)
        self.assertIn("fault detected", output.getvalue())
        self.assertIn("backup SHA-256 mismatch", output.getvalue())
        self.assertNotIn("PASS", output.getvalue())
        self.assertEqual(list(self.build.iterdir()), [])

    def test_interrupted_upgrade_restores_baseline_and_preserves_data(self):
        self.check_upgrade(1500, 12)

    def test_v2_efi_recovery_preserves_the_committed_data_header(self):
        layout = Layout(total=TOTAL, efi_blocks=USER - EFI, root_blocks=256, log_blocks=8192)
        root = bytearray(layout.root_blocks * BLOCK)
        struct.pack_into("<8sIIQ", root, 0, b"SHNGROOT", 2, 1, len(root))
        root[BLOCK - 32:BLOCK] = hashlib.sha256(root[:BLOCK - 32]).digest()
        main, backup = layout.gpt()
        for name, content in (("userdata-root.img", root), ("gpt_main0.bin", main), ("gpt_backup0.bin", backup),
                              ("init-data-v2.bin", INIT_DATA), ("patch0.xml", NO_PATCH),
                              ("rawprogram-install.xml", layout.xml(first_install=True)),
                              ("rawprogram0.xml", layout.xml(first_install=False))):
            (self.release / name).write_bytes(content)
        (self.release / "SHA256SUMS").write_text("".join(
            f"{sha256_file(path)}  {path.name}\n" for path in sorted(self.release.iterdir())
            if path.name != "SHA256SUMS"))
        with patch.multiple(rehearsal, FULL=layout, ROOT_BLOCKS=layout.root_blocks):
            self.check_upgrade(layout.store_first, layout.data_pages)

    def check_upgrade(self, start, pages):
        candidate = self.work / "candidate"
        shutil.copytree(self.release, candidate)
        image = candidate / "esp.img"
        # Change two separate sectors, including a file on the candidate ESP.
        run_mtools(["mcopy", "-i", str(image), "-", "::/EFI/Q8B/version"], b"B")
        with image.open("r+b") as stream:
            stream.seek(67)
            stream.write(b"test")
        data = dict(data_pages=pages, store_first_lba=start, data_sha256="seed",
                    data_volume_uuid="uuid", log_reserve_mib=1)
        old = dict(sha256=rehearsal.image_hashes(self.release), partitions=[], storage=data)
        new = dict(old, sha256={**old["sha256"], "esp.img": sha256_file(image)})
        verify = importlib.import_module("verify-resident-release")
        output = StringIO()
        with patch.object(verify, "verify_release", side_effect=[(old, False), (new, True)]), \
                redirect_stdout(output):
            rehearsal.rehearse(candidate, self.release)
        lines = [line.split("sha256=")[-1] for line in output.getvalue().splitlines() if "Data bytes=" in line]
        self.assertEqual(len(lines), 4)
        self.assertEqual(len(set(lines)), 1)
        self.assertIn("[Rehearsal] PASS", output.getvalue())
        self.assertEqual(list(self.build.iterdir()), [])
        with self.assertRaisesRegex(ValueError, "different ESP"):
            rehearsal.upgrade_window(old, old)
        for key in data:
            with self.subTest(key=key), self.assertRaisesRegex(ValueError, "Data identity"):
                rehearsal.upgrade_window(old, dict(new, storage={**data, key: "other"}))
        with self.assertRaisesRegex(ValueError, "Data identity"):
            rehearsal.upgrade_window(old, dict(new, sha256={**new["sha256"], "userdata-root.img": "other"}))

    def test_applies_file_and_disk_patches_to_their_own_ranges(self):
        # The production values are already correct. Make each fix observable.
        for name, header, entries in (("gpt_main0.bin", 1, 2), ("gpt_backup0.bin", 4, 0)):
            path = self.release / name
            source = bytearray(path.read_bytes())
            for offset in ((32, 48) if header == 1 else (24, 48, 72)):
                struct.pack_into("<Q", source, header * BLOCK + offset, 0)
            struct.pack_into("<Q", source, entries * BLOCK + 168, 0)
            struct.pack_into("<I", source, header * BLOCK + 88, 0)
            path.write_bytes(source)
        programs, patches = rehearsal.checked_plan(self.release, self.work)
        with (self.work / "disk").open("x+b") as disk:
            with patch.object(rehearsal, "apply_patch", wraps=rehearsal.apply_patch) as apply:
                rehearsal.install(disk, self.release, programs, patches)
            self.assertEqual(apply.call_count, 15)
            rehearsal.verify_gpt(disk)
            for lba in (16, TOTAL - 8448):
                disk.seek(lba * BLOCK)
                self.assertEqual(disk.read(BLOCK), bytes(BLOCK))
        self.assertEqual((self.release / "gpt_main0.bin").read_bytes()[BLOCK + 32:BLOCK + 40], bytes(8))

    def test_readback_rejects_damage_and_valid_crc_wrong_layout(self):
        programs, patches = rehearsal.checked_plan(self.release, self.work)
        hashes = rehearsal.image_hashes(self.release)
        with (self.work / "disk").open("x+b") as disk:
            rehearsal.install(disk, self.release, programs, patches)
            for offset, error in (
                    (BLOCK + 32, "PrimaryGPT header"), (2 * BLOCK + 33, "PrimaryGPT entries"),
                    ((TOTAL - 1) * BLOCK + 32, "BackupGPT header"), ((TOTAL - 5) * BLOCK + 33, "BackupGPT entries"),
                    (16 * BLOCK + 1, "Log head"), ((TOTAL - 8448) * BLOCK + 4095, "Log head"),
                    (USER * BLOCK - 1, "esp.img readback"), (USER * BLOCK + 128, "SHNGROOT"),
                    ((USER + ROOT_BLOCKS) * BLOCK - 1, "userdata-root.img readback")):
                with self.subTest(offset=offset):
                    disk.seek(offset)
                    byte = disk.read(1)
                    disk.seek(offset)
                    disk.write(bytes([byte[0] ^ 1]))
                    with self.assertRaisesRegex(ValueError, error):
                        rehearsal.verify_install(disk, hashes)
                    disk.seek(offset)
                    disk.write(byte)
            wrong, _ = build_gpt_4k(TOTAL, EFI, USER - 2, USER, TOTAL - 257)
            disk.seek(0)
            disk.write(wrong)
            with self.assertRaisesRegex(ValueError, "partition layout"):
                rehearsal.verify_gpt(disk)

    def test_plan_rejected_before_programming(self):
        for name, old, new in (
                ("rawprogram0.xml", 'partition_number="0"', 'partition_number="1"'),
                ("rawprogram0.xml", 'file_sector_offset="0"', 'file_sector_offset="1"'),
                ("rawprogram0.xml", 'start_sector="256"', 'start_sector="255"'),
                ("rawprogram0.xml", "esp.img", "../x.yy"),
                ("rawprogram0.xml", "SECTORS-8448.", "SECTORS-8449."),
                ("patch0.xml", "CRC32(2,16384)", "CRC32(3,16384)"),
                ("patch0.xml", 'byte_offset="168"', 'byte_offset="169"'),
                ("patch0.xml", "</patches>", "<patch/></patches>")):
            with self.subTest(new=new), patch.object(rehearsal, "install", side_effect=AssertionError):
                path = self.release / name
                original = path.read_text()
                path.write_text(original.replace(old, new, 1))
                with self.assertRaisesRegex(ValueError, name):
                    rehearsal.rehearse(self.release)
                path.write_text(original)
                self.assertEqual(list(self.build.iterdir()), [])

    def test_rejects_output_argument_linked_input_and_insufficient_space(self):
        with redirect_stderr(StringIO()), self.assertRaises(SystemExit) as error:
            rehearsal.main(["--release", str(self.release), "--disk", str(self.work / "outside")])
        self.assertEqual(error.exception.code, 2)
        self.assertFalse((self.work / "outside").exists())
        with patch.object(rehearsal.shutil, "disk_usage", return_value=SimpleNamespace(free=0)), \
                patch.object(rehearsal, "install", side_effect=AssertionError):
            with self.assertRaisesRegex(ValueError, "Insufficient"):
                rehearsal.rehearse(self.release)
        self.assertEqual(list(self.build.iterdir()), [])
        image = self.release / "esp.img"
        image.rename(self.release / "other.img")
        image.symlink_to("other.img")
        with self.assertRaisesRegex(ValueError, "regular release file"):
            rehearsal.rehearse(self.release)
        self.assertEqual(list(self.build.iterdir()), [])

    def test_install_refuses_existing_data_before_truncation(self):
        programs, patches = rehearsal.checked_plan(self.release, self.work)
        with (self.work / "occupied").open("x+b") as occupied:
            occupied.write(b"keep")
            occupied.flush()
            with self.assertRaisesRegex(ValueError, "new, unshared regular file"):
                rehearsal.install(occupied, self.release, programs, patches)
            occupied.seek(0)
            self.assertEqual(occupied.read(), b"keep")

    def test_short_inputs_cannot_pass_readback(self):
        hashes = rehearsal.image_hashes(self.release)
        disk = BytesIO(b"sentinel")
        with self.assertRaisesRegex(ValueError, "backup SHA-256"):
            rehearsal.recover(disk, BytesIO(b"partial"), hashes)
        self.assertEqual(disk.getvalue(), b"sentinel")
        with self.assertRaisesRegex(ValueError, "Short read"):
            rehearsal.sha256(BytesIO(b"partial"), 0, BLOCK)
        (self.release / "userdata-root.img").write_bytes(bytes(BLOCK))
        with self.assertRaisesRegex(ValueError, "size for userdata-root.img"):
            rehearsal.rehearse(self.release)
        self.assertEqual(list(self.build.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
