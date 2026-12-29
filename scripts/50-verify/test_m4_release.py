"""OS-1 release checks using synthetic files and the existing resident M5 stage fixture."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import runpy
import struct
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from test_m4_standalone import m5_stage_fixture
import mk_edl_bundle as edl
import mk_esp_image as esp

spec = importlib.util.spec_from_file_location("os1_release", Path(__file__).with_name("os1-release.py"))
os1 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(os1)


def efi_fixture(marker):
    header = bytearray(96)
    header[:2] = b"MZ"
    struct.pack_into("<I", header, 60, 64)
    struct.pack_into("<4sH", header, 64, b"PE\0\0", 0xAA64)
    struct.pack_into("<H", header, 88, 0x20B)
    return header + marker


class Release(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.release = Path(directory.name)
        self.cfg = esp.image_config(os1.CONFIG, 3)
        self.info = dict(
            target="q8b-macos27-edl-m5-host-usb-dpu3-vpu", layout="standalone", boot_mode="auto",
            boot_profile="m5-init", usb_fastboot=True, userdata_linked=False, lun=0, sector_size=4096,
            total_sectors=31246336, partitions=[
                dict(label="efi", first_lba=256, last_lba=131327, sectors=131072),
                dict(label="userdata", first_lba=131328, last_lba=31246079, image_sectors=4297728),
            ],
            m3b=dict(data_pages=2621440, log_reserve_mib=1024, store_first_lba=28362415),
            m5=dict(gpu_mode=4, memory_mib=12256, addon_files=6, usb_host=True, dpu_mode=3, video=True),
        )
        primary, backup = edl.build_gpt_4k(31246336, 256, 131327, 131328, 31246079)
        files = {"LICENSE.lz4": b"license", "gpt_main0.bin": primary, "gpt_backup0.bin": backup,
                 "zero_4k.bin": bytes(4096), "flash-edl.sh": edl.FLASH_EDL_SH.encode(),
                 "flash-fastboot.sh": edl.FLASH_FASTBOOT_SH.encode(), "esp.img": b"esp",
                 "userdata-root.img": b"root"}
        for name, contents in files.items():
            (self.release / name).write_bytes(contents)
        self.write_xml()
        self.seal()

    def write_xml(self):
        sectors = self.info["partitions"][1]["image_sectors"]
        edl.write_rawprogram_and_patch(self.release, 4096, 31246336, 256, 131072, 131328, sectors, 8192, 16)

    def seal(self):
        hashes = {name: esp.sha256_file(self.release / name) for name in os1.FILES}
        self.info["sha256"] = hashes
        (self.release / "build-info.json").write_text(json.dumps(self.info))
        (self.release / "SHA256SUMS").write_text("".join(f"{hashes[name]}  {name}\n" for name in sorted(hashes)))

    def check_files(self):
        info = os1.read_manifest(self.release)
        os1.verify_files(self.release, info["sha256"], os1.install_plan(self.cfg, info))

    def test_manifest_and_payload_must_agree_on_exactly_ten_files(self):
        self.check_files()
        path = self.release / "SHA256SUMS"
        lines = path.read_text().splitlines(keepends=True)
        for altered in (lines[1:], lines + lines[:1], [lines[1], *lines[1:]],
                        [lines[0].replace("LICENSE.lz4", "../other"), *lines[1:]]):
            path.write_text("".join(altered))
            with self.assertRaisesRegex(ValueError, "SHA256SUMS"):
                self.check_files()
        path.write_text("".join(lines))
        (self.release / "userdata-root.img").write_bytes(b"changed")
        with self.assertRaisesRegex(ValueError, "userdata-root.img SHA-256"):
            self.check_files()
        manifest = self.release / "build-info.json"
        manifest.write_text('{"lun":1,' + json.dumps(self.info)[1:])
        with self.assertRaisesRegex(ValueError, "重复"):
            self.check_files()
        del self.info["sha256"]["LICENSE.lz4"]
        manifest.write_text(json.dumps(self.info))
        with self.assertRaisesRegex(ValueError, "10 项"):
            self.check_files()

    def test_cli_refuses_linked_images_before_reading(self):
        image = self.release / "userdata-root.img"
        image.unlink()
        image.symlink_to("missing")
        output = io.StringIO()
        with redirect_stderr(output):
            self.assertEqual(os1.main(["--release", str(self.release)]), 1)
        self.assertIn("userdata-root.img", output.getvalue())

    def test_fixed_layout_and_profile_reject_coercion_or_drift(self):
        efi, userdata = self.info["partitions"]
        for record, field, value in (
                (self.info, "lun", False), (self.info, "sector_size", 512), (self.info, "total_sectors", 31246335),
                (self.info, "layout", "dualboot"), (self.info, "boot_mode", "oneshot"),
                (self.info, "boot_profile", "m4-init"), (self.info, "target", "q8b-macos27-edl-m5"),
                (self.info, "usb_fastboot", 1), (self.info, "userdata_linked", True),
                (efi, "first_lba", 257), (userdata, "first_lba", 23658752), (userdata, "last_lba", 31246080),
                (self.info["m3b"], "store_first_lba", 28362416), (self.info["m3b"], "log_reserve_mib", 512),
                (self.info["m5"], "usb_host", False), (self.info["m5"], "video", 1),
                (self.info["m5"], "dpu_mode", 2), (self.info["m5"], "addon_files", 8)):
            with self.subTest(field=field), patch.dict(record, {field: value}):
                with self.assertRaisesRegex(ValueError, field):
                    os1.install_plan(self.cfg, self.info)
        userdata["image_sectors"] += 1
        self.write_xml()
        self.seal()
        with self.assertRaisesRegex(ValueError, "image_sectors"):
            self.check_files()

    def test_rehashed_programs_and_patches_cannot_change_writes(self):
        for name, replacements in (
            ("rawprogram0.xml", (
                ('physical_partition_number="0"', 'physical_partition_number="1"'),
                ('SECTOR_SIZE_IN_BYTES="4096"', 'SECTOR_SIZE_IN_BYTES="512"'),
                ('file_sector_offset="0"', 'file_sector_offset="1"'),
                ('start_sector="16"', 'start_sector="17"'), ('start_sector="131328"', 'start_sector="131329"'),
                ("4297728", "4297729"), ("NUM_DISK_SECTORS-8448.", "NUM_DISK_SECTORS-8447."),
                ("NUM_DISK_SECTORS-5.", "NUM_DISK_SECTORS-6."), ("</data>", "<erase/></data>"),
            )),
            ("patch0.xml", (
                ('filename="DISK"', 'filename="esp.img"'), ('byte_offset="168"', 'byte_offset="160"'),
                ('size_in_bytes="8"', 'size_in_bytes="4"'), ("NUM_DISK_SECTORS-257.", "NUM_DISK_SECTORS-1."),
                ("CRC32(2,16384)", "CRC32(3,16384)"), ('start_sector="2"', 'start_sector="16"'),
                ('physical_partition_number="0"', 'physical_partition_number="2"'),
            )),
        ):
            path = self.release / name
            original = path.read_text()
            for old, new in replacements:
                with self.subTest(name=name, change=old):
                    self.assertIn(old, original)
                    path.write_text(original.replace(old, new, 1))
                    self.seal()
                    with self.assertRaisesRegex(ValueError, f"{name} .*LUN0"):
                        self.check_files()
            path.write_text(original)

    def test_rehashed_gpt_with_valid_crcs_and_wrong_ranges(self):
        primary, backup = edl.build_gpt_4k(31246336, 256, 131327, 131329, 31246079)
        for name, contents in (("gpt_main0.bin", primary), ("gpt_backup0.bin", backup),
                               ("zero_4k.bin", bytes(4095) + b"1"), ("flash-edl.sh", b"exit 0")):
            path = self.release / name
            original = path.read_bytes()
            path.write_bytes(contents)
            self.seal()
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, f"{name} .*LUN0"):
                self.check_files()
            path.write_bytes(original)

    def build_resident_esp(self):
        usb = {"usb.efi": b"recovery", "usb.dtb": b"board"}
        pins = {name: (name, hashlib.sha256(data).hexdigest()) for name, data in usb.items()}
        initramfs = runpy.run_path(str(os1.ROOT / "scripts/10-firmware/usb-fastboot.py"))["initramfs"]
        stage_fixture = m5_stage_fixture(usb_host=True, dpu_mode=3, video=True)
        with redirect_stdout(io.StringIO()), stage_fixture as (stage, _, _):
            firmware = stage.parent
            files = {"Q8BStart.efi": efi_fixture("[Q8BStart]".encode("utf-16le")),
                     "Q8BFastboot.efi": efi_fixture("[Q8BFastboot]".encode("utf-16le")),
                     "DarwinBoot.efi": efi_fixture(b"DARWINBOOT"), "usb.cpio.gz": initramfs(b"init"), **usb}
            for name, content in files.items():
                (firmware / name).write_bytes(content)
            image = self.release / "esp.img"
            args = SimpleNamespace(config=os1.CONFIG, dpu=3, video=True, usb_host=True, out=image,
                                   stage_dir=stage, firmware_dir=firmware, usb_dir=firmware)
            esp.build_esp(args, firmware)
            meta = json.loads(image.with_suffix(".json").read_bytes())
            image.with_suffix(".json").unlink()
        self.info["m5"] = meta["m5"]
        self.info["m3b"].update(meta["m3b"])
        return image, pins

    def test_reject_counter_and_mixed_health_versions(self):
        image, pins = self.build_resident_esp()
        with patch.dict(os1.USB_BLOBS, pins):
            def copy(name, data):
                esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/" + name], data)

            loader = efi_fixture("[Q8BStart]".encode("utf-16le") + b"BootHealth: accepted")
            copy("Q8B/Q8BStart.efi", loader)
            copy("BOOT/BOOTAA64.EFI", loader)
            with self.assertRaisesRegex(ValueError, "回执协议"):
                os1.verify_boot(image, self.info, 512)
            copy("Q8B/BOOT_FAIL.CNT", b"3")
            with self.assertRaisesRegex(ValueError, "BOOT_FAIL"):
                os1.verify_boot(image, self.info, 512)

    def test_cli_checks_the_package_read_only(self):
        # Keep the actual ESP geometry (sparse file) and scale just the synthetic SHNGROOT to one block.
        _, pins = self.build_resident_esp()
        self.info["partitions"][1]["image_sectors"] = 1
        self.write_xml()
        header = struct.pack("<8sIIQ", b"SHNGROOT", 2, 1, 4096).ljust(4064, b"\0")
        root = self.release / "userdata-root.img"
        root.write_bytes(header + hashlib.sha256(header).digest())
        self.seal()
        before = os1.snapshot(self.release)
        output = io.StringIO()
        with patch.object(os1, "ROOT_SECTORS", 1), patch.dict(os1.USB_BLOBS, pins), redirect_stdout(output):
            self.assertEqual(os1.main(["--release", str(self.release)]), 0)
        self.assertIn("SHA-256 10/10", output.getvalue())
        self.assertIn(self.info["m3b"]["kernel_sha256"], output.getvalue())
        self.assertEqual(os1.snapshot(self.release), before)
        self.assertEqual({path.name for path in self.release.iterdir()}, set(before))
        with self.assertRaisesRegex(ValueError, "SHNGROOT"):
            os1.verify_root(root)
        root.write_bytes(header + bytes(32))
        with patch.object(os1, "ROOT_SECTORS", 1), self.assertRaisesRegex(ValueError, "SHNGROOT"):
            os1.verify_root(root)

    def test_resident_fat_must_match_boot_and_recovery_inputs(self):
        image, pins = self.build_resident_esp()
        with self.assertRaisesRegex(ValueError, "USB Fastboot"):
            os1.verify_boot(image, self.info, 512)
        with patch.dict(self.info["m3b"], kernel_sha256="0" * 64), self.assertRaisesRegex(SystemExit, "metadata"):
            os1.verify_boot(image, self.info, 512)
        with patch.dict(self.info["m5"], boot_args="q8v=1"), self.assertRaisesRegex(SystemExit, "metadata"):
            os1.verify_boot(image, self.info, 512)
        with patch.dict(os1.USB_BLOBS, pins):
            boot_args = self.info["m5"]["boot_args"]
            unsafe = boot_args + " data-reset=1"
            copy_args = ["mcopy", "-o", "-i", str(image), "-", "::/EFI/Q8B/BOOT_ARGS.TXT"]
            esp.run_mtools(copy_args, unsafe.encode("ascii"))
            with patch.dict(self.info["m5"], boot_args=unsafe), self.assertRaisesRegex(SystemExit, "unsafe"):
                os1.verify_boot(image, self.info, 512)
            esp.run_mtools(copy_args, boot_args.encode("ascii"))
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/BOOT/BOOTAA64.EFI"], b"other")
            with self.assertRaisesRegex(ValueError, "BOOTAA64"):
                os1.verify_boot(image, self.info, 512)
            flag = "::/EFI/Q8B/BOOT_XNU.FLAG"
            esp.run_mtools(["mcopy", "-i", str(image), "-", flag], b"1")
            with self.assertRaisesRegex(SystemExit, "auto boot flag"):
                os1.verify_boot(image, self.info, 512)
            esp.run_mtools(["mattrib", "-i", str(image), "+h", flag])
            with self.assertRaisesRegex((SystemExit, ValueError), "auto boot flag|单次启动"):
                os1.verify_boot(image, self.info, 512)


if __name__ == "__main__":
    unittest.main()
