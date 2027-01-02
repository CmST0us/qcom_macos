"""OS-1 release checks using synthetic files and the existing resident M5 stage fixture."""
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import replace
import hashlib
import importlib.util
import io
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from test_resident_package_policy import adreno_stage_fixture, legacy_data_payload
import legacy_ufs
from uuid import UUID
import mk_edl_bundle as edl
import mk_esp_image as esp

spec = importlib.util.spec_from_file_location("verify_resident_release", Path(__file__).with_name("verify-resident-release.py"))
release_verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(release_verify)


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
        self.cfg = esp.image_config(release_verify.LEGACY_CONFIG, 3)
        self.info = dict(
            target="radxa-q8b-macos27-edl-adreno-host-usb-dpu3-vpu", layout="standalone", boot_mode="auto",
            boot_profile="adreno-metal", usb_fastboot=True, userdata_linked=False, lun=0, sector_size=4096,
            total_sectors=31246336, partitions=[
                dict(label="efi", first_lba=256, last_lba=131327, sectors=131072),
                dict(label="userdata", first_lba=131328, last_lba=31246079, image_sectors=4297728),
            ],
            storage=dict(data_pages=2621440, log_reserve_mib=1024, store_first_lba=28362415),
            native_graphics=dict(gpu_mode=4, memory_mib=12256, addon_files=6, usb_host=True, dpu_mode=3, video=True),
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
        hashes = {name: esp.sha256_file(self.release / name) for name in release_verify.FILES}
        self.info["sha256"] = hashes
        (self.release / "build-info.json").write_text(json.dumps(self.info))
        (self.release / "SHA256SUMS").write_text("".join(f"{hashes[name]}  {name}\n" for name in sorted(hashes)))

    def check_files(self):
        info = release_verify.read_manifest(self.release)
        release_verify.verify_files(self.release, info["sha256"], release_verify.install_plan(self.cfg, info))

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
            self.assertEqual(release_verify.main(["--release", str(self.release)]), 1)
        self.assertIn("userdata-root.img", output.getvalue())

    def test_fixed_layout_and_profile_reject_coercion_or_drift(self):
        efi, userdata = self.info["partitions"]
        for record, field, value in (
                (self.info, "lun", False), (self.info, "sector_size", 512), (self.info, "total_sectors", 31246335),
                (self.info, "layout", "dualboot"), (self.info, "boot_mode", "oneshot"),
                (self.info, "boot_profile", "cpu-metal"), (self.info, "target", "radxa-q8b-macos27-edl-adreno"),
                (self.info, "usb_fastboot", 1), (self.info, "userdata_linked", True),
                (efi, "first_lba", 257), (userdata, "first_lba", 23658752), (userdata, "last_lba", 31246080),
                (self.info["storage"], "store_first_lba", 28362416), (self.info["storage"], "log_reserve_mib", 512),
                (self.info["native_graphics"], "usb_host", False), (self.info["native_graphics"], "video", 1),
                (self.info["native_graphics"], "dpu_mode", 2), (self.info["native_graphics"], "addon_files", 8)):
            with self.subTest(field=field), patch.dict(record, {field: value}):
                with self.assertRaisesRegex(ValueError, field):
                    release_verify.install_plan(self.cfg, self.info)
        userdata["image_sectors"] += 1
        self.write_xml()
        self.seal()
        with self.assertRaisesRegex(ValueError, "image_sectors"):
            self.check_files()

    def test_ufs_plan_binds_transport_to_target_and_requires_full_storage(self):
        storage = dict(legacy_ufs.FULL.store(), kernel_sha256="a" * 64, os_sha256="b" * 64)
        self.info.update(layout_version=edl.LAYOUT_VERSION, partitions=legacy_ufs.FULL.partitions(), storage=storage)
        release_verify.install_plan(self.cfg, self.info)
        with patch.dict(storage, transport="auto"), self.assertRaisesRegex(ValueError, "transport"):
            release_verify.install_plan(self.cfg, self.info)
        cfg = esp.image_config(release_verify.CONFIG, 3)
        self.info["target"] = "q8b-macos27-adreno-host-usb-dpu3-vpu"
        with self.assertRaisesRegex(ValueError, "transport"):
            release_verify.install_plan(cfg, self.info)
        storage["transport"] = "auto"
        release_verify.install_plan(cfg, self.info)
        self.info["target"] = "radxa-q8b-macos"
        release_verify.install_plan(cfg, self.info)
        for key in tuple(storage):
            with self.subTest(missing=key), patch.dict(storage), self.assertRaises(ValueError):
                del storage[key]
                release_verify.install_plan(cfg, self.info)
        for field, value in (("transport", "nvme"), ("data_pages", float(legacy_ufs.FULL.data_pages)),
                             ("data_uuid", "seed"), ("os_sha256", "bad"), ("unknown", 0)):
            with self.subTest(field=field), patch.dict(storage, {field: value}), self.assertRaises(ValueError):
                release_verify.install_plan(cfg, self.info)

    def test_archived_fastboot_help_recognizes_the_previous_installer_filename(self):
        plan = edl.install_files()
        name = "flash-fastboot.sh"
        previous = plan[name].replace(b"QcomMacos-Installer.zip", b"Q8B-Install.zip")
        self.assertNotEqual(previous, plan[name])
        (self.release / name).write_bytes(previous)
        release_verify.verify_files(self.release, {name: hashlib.sha256(previous).hexdigest()}, plan)
        changed = previous + b"exit 0\n"
        (self.release / name).write_bytes(changed)
        with self.assertRaisesRegex(ValueError, "LUN0"):
            release_verify.verify_files(self.release, {name: hashlib.sha256(changed).hexdigest()}, plan)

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

    def prepare_native_stage(self, stage):
        from extract_raw_windows import inputs

        _, windows, policies = inputs()
        index = struct.pack("<8s9Q", b"VROOTB01", 1, 3, 1712, 80, 544, 624, 544, 1168, 544)
        vroot = index + b"".join(policies[w.name]["manifest.header.bin"] for w in windows)
        kernel = (stage / "kernel.macho").read_bytes() + b" ".join(release_verify.policy.NVME_MARKERS)
        kernel += b" q8b-boot\0" + policies["OS"]["trusted-key.bin"]
        manifest = stage / "manifest.json"
        info = json.loads(manifest.read_bytes())
        for name, data in (("kernel.macho", kernel), ("kernel.macho.vroot", vroot)):
            (stage / name).write_bytes(data)
            info["files"][name] = dict(bytes=len(data), sha256=hashlib.sha256(data).hexdigest())
        manifest.write_text(json.dumps(info))
        return windows, policies

    def build_resident_esp(self, transport=None):
        usb = {"usb.efi": b"recovery", "usb.dtb": b"board"}
        pins = {name: (name, hashlib.sha256(data).hexdigest()) for name, data in usb.items()}
        initramfs = runpy.run_path(str(release_verify.ROOT / "scripts/10-firmware/usb-fastboot.py"))["initramfs"]
        stage_fixture = adreno_stage_fixture(usb_host=True, dpu_mode=3, video=True)
        with redirect_stdout(io.StringIO()), stage_fixture as (stage, _, _):
            firmware = stage.parent
            start = "[Q8BStart]".encode("utf-16le")
            if transport:
                self.roots = self.prepare_native_stage(stage)
                start += b"BootHealth: accepted" + UUID(legacy_ufs.FULL.partitions()[-1]["guid"]).bytes_le
                start += b"[Q8BStart] storage=auto\0q8b-ufs-lun\0" if transport == "auto" else b"[Q8BStart] NVMe nsid="
            files = {"QcomMacosStart.efi": efi_fixture(start),
                     "QcomMacosFastboot.efi": efi_fixture("[Q8BFastboot]".encode("utf-16le")),
                     "DarwinBoot.efi": efi_fixture(b"DARWINBOOT"),
                     "usb.cpio.gz": initramfs(b"cannot clear standalone boot counter"), **usb}
            for name, content in files.items():
                (firmware / name).write_bytes(content)
            image = self.release / "esp.img"
            config = release_verify.CONFIG if transport == "auto" else release_verify.LEGACY_CONFIG
            args = SimpleNamespace(config=config, dpu=3, video=True, usb_host=True, out=image, stage_dir=stage,
                                   firmware_dir=firmware, usb_dir=firmware, auto_storage=transport == "auto",
                                   nvme=transport == "nvme")
            esp.build_esp(args, firmware)
            meta = json.loads(image.with_suffix(".json").read_bytes())
        if transport:
            self.info = meta
        else:
            image.with_suffix(".json").unlink()
            self.info["native_graphics"] = meta["native_graphics"]
            self.info["storage"].update(meta["storage"])
        return image, pins

    def test_same_auto_esp_in_ufs_bundle_and_nvme_install(self):
        import apfs_partition
        import shngroot

        with patch.object(sys, "path", [str(release_verify.ROOT / "scripts/40-deploy"), *sys.path]):
            nvme = importlib.import_module("install-nvme")
        image, pins = self.build_resident_esp("auto")
        receipt = image.with_suffix(".json")
        original = receipt.read_bytes()
        system = self.release / shngroot.IMAGE
        # Keep the real signed ESP policies and scale the synthetic SHNGROOT to one MiB.
        layout = replace(legacy_ufs.FULL, root_blocks=esp.ALIGN)
        header = bytearray(shngroot.layout(self.roots[0])[0])
        struct.pack_into("<Q", header, 16, layout.root_blocks * edl.BLOCK)
        header[-32:] = hashlib.sha256(header[:-32]).digest()
        system.write_bytes(header.ljust(layout.root_blocks * edl.BLOCK, b"\0"))
        digest = esp.sha256_file(system)
        bundle = self.release / "ufs"
        bundle.mkdir()
        data = self.release / edl.DATA_IMAGE
        data.write_bytes(b"Data fixture")
        args = SimpleNamespace(config=release_verify.CONFIG, dpu=3, video=True, usb_host=True, usb_fastboot=True,
                               esp_image=image, userdata_image=system, data_image=data, out_dir=bundle)
        tools = {name: name.encode() for name in edl.TOOL_PINS}

        def install_files(directory, data_image):
            files = {**edl.install_files(), **tools, edl.DATA_IMAGE: data_image.read_bytes()}
            for name, content in files.items():
                (directory / name).write_bytes(content)
            return list(files)

        with (patch.dict(sys.modules, {"verify-resident-release": release_verify}),
              patch.object(legacy_ufs, "FULL", layout),
              patch.multiple(edl, TOOL_PINS={k: hashlib.sha256(v).hexdigest() for k, v in tools.items()},
                             write_install_files=install_files),
              patch.multiple(release_verify, ROOT_SECTORS=layout.root_blocks, USB_BLOBS=pins),
              patch.multiple(shngroot, IMAGE_SHA256=digest, layout=lambda windows: (header, {})),
              patch.object(apfs_partition, "validate_image"),
              patch.multiple(nvme, EFI_BLOCKS=layout.efi_blocks, ROOT_BLOCKS=layout.root_blocks, IMAGE_SHA256=digest)):
            edl.build_bundle(args, bundle)
            release = release_verify.read_manifest(bundle)
            self.assertEqual(release["target"], "radxa-q8b-macos")
            self.assertEqual(release["sha256"]["esp.img"], self.info["sha256"])
            self.assertEqual(release["storage"], dict(self.info["storage"], **layout.store(),
                                                      os_sha256=self.roots[0][0].sha256))
            with self.assertRaisesRegex(ValueError, "esp.json"):
                release_verify.verify_boot(image, release, 512, root_policies=self.roots, nvme=True)
            with patch.object(nvme.runpy, "run_path", return_value=vars(release_verify)):
                checked = nvme.verify_media(system, image, full_hash=True)
            self.assertEqual(set(checked), {system, image, receipt})
            self.assertEqual(receipt.read_bytes(), original)

    def test_automatic_storage_requires_matching_fat_selector_loader_and_license(self):
        image, pins = self.build_resident_esp("auto")
        with patch.dict(release_verify.USB_BLOBS, pins):
            def verify():
                return release_verify.verify_boot(image, self.info, 512, root_policies=self.roots)

            def copy(name, data):
                esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/" + name], data)

            self.assertTrue(verify())
            storage = self.info["storage"]
            for extra in (dict(os_sha256="0" * 64), legacy_ufs.FULL.store(), dict(transport="nvme")):
                with self.subTest(extra=extra), patch.dict(storage, extra), self.assertRaises(SystemExit):
                    verify()
            graphics = self.info["native_graphics"]
            args = graphics["boot_args"]
            for selector in ("", "q8b-nvme=1", "q8b-disk=auto q8b-nsid=1", "q8b-disk=auto q8b-disk=auto"):
                changed = args.replace("q8b-disk=auto", selector)
                copy("Q8B/BOOT_ARGS.TXT", changed.encode())
                with self.subTest(selector=selector), patch.dict(graphics, boot_args=changed), self.assertRaises(SystemExit):
                    verify()
            copy("Q8B/BOOT_ARGS.TXT", args.encode())
            copy("Q8B/NVME-LICENSE.TXT", b"truncated")
            with self.assertRaisesRegex(ValueError, "许可"):
                verify()
            copy("Q8B/NVME-LICENSE.TXT", esp.NVME_LICENSE.read_bytes())
            stale = edl.read_efi_file(image, "Q8B/Q8BStart.efi").replace(b"storage=auto", b"NVMe nsid=")
            for name in ("Q8B/Q8BStart.efi", "BOOT/BOOTAA64.EFI"):
                copy(name, stale)
            with self.assertRaisesRegex(ValueError, "storage=auto"):
                verify()
            with image.open("r+b") as stream:
                stream.seek(32)
                stream.write(struct.pack("<I", (image.stat().st_size // 512) - 1))
            with self.assertRaisesRegex(ValueError, "FAT32"):
                edl.validate_adreno_esp(image, self.info, **release_verify.PROFILE)

    def test_static_nvme_is_bound_to_its_consumer_and_selector(self):
        image, pins = self.build_resident_esp("nvme")
        with patch.dict(release_verify.USB_BLOBS, pins):
            self.assertTrue(release_verify.verify_boot(image, self.info, 512, root_policies=self.roots, nvme=True))
            with self.assertRaises(SystemExit):
                release_verify.verify_boot(image, self.info, 512, root_policies=self.roots)
            with patch.dict(self.info["storage"], transport="auto"), self.assertRaises(SystemExit):
                release_verify.verify_boot(image, self.info, 512, root_policies=self.roots, nvme=True)

    def test_reject_counter_and_mixed_health_versions(self):
        image, pins = self.build_resident_esp()
        with patch.dict(release_verify.USB_BLOBS, pins):
            def copy(name, data):
                esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/" + name], data)

            loader = efi_fixture("[Q8BStart]".encode("utf-16le") + b"BootHealth: accepted")
            copy("Q8B/Q8BStart.efi", loader)
            copy("BOOT/BOOTAA64.EFI", loader)
            with self.assertRaisesRegex(ValueError, "回执协议"):
                release_verify.verify_boot(image, self.info, 512)
            copy("Q8B/BOOT_FAIL.CNT", b"3")
            with self.assertRaisesRegex(ValueError, "BOOT_FAIL"):
                release_verify.verify_boot(image, self.info, 512)

    def test_cli_checks_the_package_read_only(self):
        # Keep the actual ESP geometry (sparse file) and scale just the synthetic SHNGROOT to one block.
        image, pins = self.build_resident_esp()
        # This fixture intentionally exercises the historical two-partition package.
        volume = UUID(int=1)
        payload = esp.read_adreno_esp(image, usb_fastboot=True)
        legacy = legacy_data_payload(payload, volume)
        for name, content in legacy.items():
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], content)
        original = self.info["native_graphics"]["original_trustcache_sha256"]
        self.info["native_graphics"] = esp.adreno_metadata({**payload, **legacy}, original, str(volume),
                                                          legacy=True, **release_verify.PROFILE)
        self.info["storage"] = dict(data_pages=2621440, log_reserve_mib=1024, store_first_lba=28362415,
                                    data_volume_uuid=str(volume),
                                    data_sha256=hashlib.sha256(legacy["scratch-data.img"]).hexdigest(),
                                    kernel_sha256=hashlib.sha256(legacy["kernel.macho"]).hexdigest())
        self.info["partitions"][1]["image_sectors"] = 1
        self.write_xml()
        header = struct.pack("<8sIIQ", b"SHNGROOT", 2, 1, 4096).ljust(4064, b"\0")
        root = self.release / "userdata-root.img"
        root.write_bytes(header + hashlib.sha256(header).digest())
        self.seal()
        before = release_verify.snapshot(self.release)
        output = io.StringIO()
        with patch.object(release_verify, "ROOT_SECTORS", 1), patch.dict(release_verify.USB_BLOBS, pins), redirect_stdout(output):
            self.assertEqual(release_verify.main(["--release", str(self.release)]), 0)
        self.assertIn("SHA-256 10/10", output.getvalue())
        self.assertIn(self.info["storage"]["kernel_sha256"], output.getvalue())
        self.assertEqual(release_verify.snapshot(self.release), before)
        self.assertEqual({path.name for path in self.release.iterdir()}, set(before))
        with self.assertRaisesRegex(ValueError, "SHNGROOT"):
            release_verify.verify_root(root)
        root.write_bytes(header + bytes(32))
        with patch.object(release_verify, "ROOT_SECTORS", 1), self.assertRaisesRegex(ValueError, "SHNGROOT"):
            release_verify.verify_root(root)

    def test_resident_fat_must_match_boot_and_recovery_inputs(self):
        image, pins = self.build_resident_esp()
        with self.assertRaisesRegex(ValueError, "USB Fastboot"):
            release_verify.verify_boot(image, self.info, 512)
        with patch.dict(self.info["storage"], kernel_sha256="0" * 64), self.assertRaisesRegex(SystemExit, "metadata"):
            release_verify.verify_boot(image, self.info, 512)
        with patch.dict(self.info["native_graphics"], boot_args="q8v=1"), self.assertRaisesRegex(SystemExit, "metadata"):
            release_verify.verify_boot(image, self.info, 512)
        with patch.dict(release_verify.USB_BLOBS, pins):
            boot_args = self.info["native_graphics"]["boot_args"]
            unsafe = boot_args + " data-reset=1"
            copy_args = ["mcopy", "-o", "-i", str(image), "-", "::/EFI/Q8B/BOOT_ARGS.TXT"]
            esp.run_mtools(copy_args, unsafe.encode("ascii"))
            with patch.dict(self.info["native_graphics"], boot_args=unsafe), self.assertRaisesRegex(SystemExit, "unsafe"):
                release_verify.verify_boot(image, self.info, 512)
            esp.run_mtools(copy_args, boot_args.encode("ascii"))
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/EFI/BOOT/BOOTAA64.EFI"], b"other")
            with self.assertRaisesRegex(ValueError, "BOOTAA64"):
                release_verify.verify_boot(image, self.info, 512)
            flag = "::/EFI/Q8B/BOOT_XNU.FLAG"
            esp.run_mtools(["mcopy", "-i", str(image), "-", flag], b"1")
            with self.assertRaisesRegex(SystemExit, "auto boot flag"):
                release_verify.verify_boot(image, self.info, 512)
            esp.run_mtools(["mattrib", "-i", str(image), "+h", flag])
            with self.assertRaisesRegex((SystemExit, ValueError), "auto boot flag|单次启动"):
                release_verify.verify_boot(image, self.info, 512)


class FastbootRescue(unittest.TestCase):
    TCP = "tcp:127.0.0.1:15554"
    USB = "Q8B-MACOS-01"
    STATUS = "(bootloader) esp=ok lun0=ok auto_boot=yes gpt_parts=4"

    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.package = Path(directory.name)
        self.script = self.package / "flash-fastboot.sh"
        self.script.write_bytes(edl.install_files()[self.script.name])
        self.image = self.package / "esp.img"
        self.log = self.package / "calls"
        self.fastboot = self.package / "fastboot"
        self.fastboot.write_text(r"""#!/usr/bin/env bash
set -eu
echo "$*" >> "$FB_LOG"
[ "$1" = -s ]
shift 2
case "$*" in
  "getvar all") echo "$FB_VARS" >&2 ;;
  "oem status") echo "$FB_STATUS" >&2 ;;
  "-S 0 flash efi "*)
    [ "$#" = 5 ]
    cmp "$5" esp.img
    if [ "$FB_FAIL" = flash ]; then exit 1; fi ;;
  reboot) ;;
  *) exit 99 ;;
esac
[ "$*" != "$FB_FAIL" ]
""")
        self.fastboot.chmod(0o755)
        self.variables = {"product": "Q8B-SC8280XP", "serialno": self.USB,
                          "is-userspace": "no", "max-download-size": "0x24000000"}
        for part in legacy_ufs.FULL.partitions():
            name = part["label"]
            self.variables["partition-type:" + name] = {"efi": "vfat", "macos-data": "apfs"}.get(name, "raw")
            self.variables["partition-size:" + name] = hex(part["sectors"] * edl.BLOCK)

    def invoke(self, *args, serial=TCP, status=STATUS, fail="", extra=""):
        variables = "".join(f"(bootloader) {k}: {v}\n" for k, v in self.variables.items())
        self.log.write_text("")
        env = dict(os.environ, PATH=str(self.package) + os.pathsep + os.environ["PATH"],
                   QCOM_MACOS_PYTHON=sys.executable, FASTBOOT_BIN=str(self.fastboot), ANDROID_SERIAL=serial,
                   FB_LOG=str(self.log), FB_VARS=variables + extra, FB_STATUS=status, FB_FAIL=fail,
                   FLASH_CONFIRM="1")
        result = subprocess.run(["bash", self.script, *args], cwd=self.package.parent, env=env,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=30)
        prefix = f"-s {serial or self.USB} "
        self.calls = self.log.read_text().splitlines()
        self.assertTrue(all(line.startswith(prefix) for line in self.calls), self.calls)
        self.calls = [line[len(prefix):] for line in self.calls]
        return result

    def refused(self, message, **options):
        result = self.invoke("--yes", **options)
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertIn(message, result.stdout)
        self.assertTrue(all(call in ("getvar all", "oem status") for call in self.calls), self.calls)

    def test_preview_and_invalid_arguments_never_contact_fastboot(self):
        for args in ((), ("--dry-run",)):
            result = self.invoke(*args)
            self.assertEqual(result.returncode, 0, result.stdout)
            self.assertIn("EFI rescue only", result.stdout)
            self.assertIn("QcomMacos-Installer.zip --install --dry-run", result.stdout)
            self.assertIn("ANDROID_SERIAL=tcp:", result.stdout)
            self.assertEqual(self.calls, [])
        for args in (("--yes", "--dry-run"), ("--dry-run", "--yes"), ("--install",), ("--yes", "efi")):
            self.assertEqual(self.invoke(*args).returncode, 2)
            self.assertEqual(self.calls, [])

    def test_usb_file_mode_only_offers_verified_standalone_driver_recovery(self):
        status = ("(bootloader) transport=usb udc=a600000.usb root=initramfs\n"
                  "(bootloader) esp=ok\n(bootloader) boot=standalone")
        self.variables = {k: v for k, v in self.variables.items() if not k.startswith("partition-")}
        self.variables.update({"is-userspace": "yes", "partition-type:darwinboot": "file"})
        self.refused('fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"', serial="", status=status)
        self.assertEqual(self.calls, ["getvar all", "oem status"])
        for wrong in ("esp=ok", "boot=standalone", "transport=usb"):
            self.refused("mounted standalone", serial=self.USB, status=status.replace(wrong, "unknown"))
        self.refused("mounted standalone", status=status)
        self.variables["partition-type:darwinboot"] = "raw"
        self.refused("partition-type:darwinboot", serial=self.USB, status=status)

    def test_incompatible_targets_fail_before_any_write(self):
        for name, value in (("product", "Q8B-SC8280XP-other"), ("serialno", "other"),
                            ("is-userspace", ""), ("max-download-size", "0x1fffffff"),
                            ("max-download-size", "0x24000000junk"), ("partition-type:efi", "file"),
                            ("partition-size:efi", "0x10000000"), ("partition-size:macos-system", "0x1"),
                            ("partition-type:macos-data", "raw"), ("partition-type:macos-data", "vfat"),
                            ("partition-size:q8b-log", "")):
            with self.subTest(name=name, value=value), patch.dict(self.variables, {name: value}):
                self.refused(name)
        self.refused("Duplicate", extra="(bootloader) product: Q8B-SC8280XP")
        self.refused("ANDROID_SERIAL", serial="udp:127.0.0.1:5554")
        self.refused("ANDROID_SERIAL", serial=self.USB)
        self.refused("LUN 0", status=self.STATUS.replace("lun0=ok", "lun0=missing"))
        self.refused("LUN 0", status=self.STATUS.replace("gpt_parts=4", "gpt_parts=2"))
        self.refused("LUN 0", status=self.STATUS + "\n(bootloader) transport=usb")
        for command in ("getvar all", "oem status"):
            self.refused(command + " failed", fail=command)

    def prepare_image(self):
        # Use the real GPT v3 length with sparse backing. No system image is present.
        with self.image.open("wb") as stream:
            stream.truncate(legacy_ufs.FULL.efi_blocks * edl.BLOCK)
        esp.run_mtools(["mformat", "-F", "-i", str(self.image), "::"])
        digest = esp.sha256_file(self.image)
        info = dict(layout_version=3, layout="standalone", lun=0, sector_size=edl.BLOCK,
                    boot_mode="auto", boot_profile="adreno-metal", sha256={"esp.img": digest})
        (self.package / "build-info.json").write_text(json.dumps(info))
        (self.package / "SHA256SUMS").write_text(f"{digest}  esp.img\n")

    def test_only_a_complete_raw_efi_flash_can_trigger_reboot(self):
        self.prepare_image()
        for failure, code in (("", 0), ("flash", 1)):
            with self.subTest(failure=failure):
                result = self.invoke("--yes", fail=failure)
                self.assertEqual(result.returncode, code, result.stdout)
                self.assertEqual(self.calls[:2], ["getvar all", "oem status"])
                self.assertTrue(self.calls[2].startswith("-S 0 flash efi "), self.calls)
                snapshot = Path(self.calls[2].split(" ", 4)[-1])
                self.assertEqual(snapshot.name, "esp.img")
                self.assertFalse(snapshot.exists())
                self.assertEqual(self.calls[3:], [] if failure else ["reboot"])

    def test_efi_size_geometry_and_digest_are_checked_before_flash(self):
        self.prepare_image()
        sums = self.package / "SHA256SUMS"
        original = sums.read_text()
        for invalid in ("", original * 2, "0" * 64 + "  esp.img\n"):
            sums.write_text(invalid)
            self.refused("SHA256SUMS")
        sums.write_text(original)
        with self.image.open("r+b") as stream:
            stream.seek(-1, 2)
            stream.write(b"X")
        self.refused("esp.img SHA-256")
        with self.image.open("r+b") as stream:
            stream.seek(11)
            stream.write(b"\0\x10")
        self.refused("FAT32")
        with self.image.open("r+b") as stream:
            stream.write(struct.pack("<I", 0xED26FF3A))
        self.refused("Android sparse")
        self.image.write_bytes(b"truncated")
        self.refused("esp.img file or size")


if __name__ == "__main__":
    unittest.main()
