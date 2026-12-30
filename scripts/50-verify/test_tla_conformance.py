"""Small mutation tests for the production and development TLA+ bindings."""
from contextlib import redirect_stdout
from importlib import import_module
from pathlib import Path
import sys
import unittest
from unittest.mock import patch
from xml.etree import ElementTree as ET

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts" / folder) for folder in ("lib", "40-deploy")]
import mk_edl_bundle as edl  # noqa: E402
import mk_esp_image as esp  # noqa: E402
import resident_package_policy as policy  # noqa: E402
import verify_tla_conformance as tla  # noqa: E402
from ufs_layout import DATA_IMAGE, FULL  # noqa: E402


class InstallPlanTests(unittest.TestCase):
    def test_independent_image_and_v3_profile(self):
        tla.check_ufs_plan()
        cfg = esp.parse_kv_config(ROOT / "configs/q8b_macos27_edl_adreno_defconfig")
        for stale in (dict(cfg, Q8B_UFS_LAYOUT="2"), dict(cfg, Q8B_WANT_DATA_RAMDISK="1")):
            with patch.object(esp, "parse_kv_config", return_value=stale):
                with self.assertRaisesRegex(ValueError, "layout_version"):
                    tla.check_ufs_plan()
        with patch.object(edl, "install_files", return_value={**edl.install_files(), DATA_IMAGE: b"stale"}):
            with self.assertRaisesRegex(ValueError, "separate"):
                tla.check_ufs_plan()

    def test_rejects_redirected_or_unbounded_data_program(self):
        name = "rawprogram-install.xml"
        for key, value in (("physical_partition_number", "2"), ("SECTOR_SIZE_IN_BYTES", "512"),
                           ("sparse", "false"), ("num_partition_sectors", str(FULL.data_pages + 1)),
                           ("start_sector", str(FULL.store_first + 1)), ("filename", "scratch-data.img")):
            files = edl.install_files()
            root = ET.fromstring(files[name])
            root.find("program[@label='macos-data']").set(key, value)
            files[name] = ET.tostring(root)
            with self.subTest(key=key), patch.object(edl, "install_files", return_value=files):
                with self.assertRaisesRegex(ValueError, "target for macos-data"):
                    tla.check_ufs_plan()

    def test_no_extra_program_or_patch(self):
        for name, tag in (("rawprogram0.xml", "program"), ("patch0.xml", "patch")):
            files = edl.install_files()
            root = ET.fromstring(files[name])
            ET.SubElement(root, tag, filename=DATA_IMAGE, physical_partition_number="0")
            files[name] = ET.tostring(root)
            with self.subTest(name=name), patch.object(edl, "install_files", return_value=files):
                with self.assertRaisesRegex(ValueError, "ordered extents|no GPT patches"):
                    tla.check_ufs_plan()


class NativeDataTests(unittest.TestCase):
    def test_retry_and_live_identity(self):
        with redirect_stdout(None):
            tla.check_data_boot()

    def test_ignoring_live_header_or_failed_readback_is_detected(self):
        installer = import_module("install-ufs")
        with redirect_stdout(None), patch.object(installer, "validate_superblock", return_value=None):
            with self.assertRaisesRegex(ValueError, "accepted invalid GPT or Data"):
                tla.check_data_boot()
        original = installer.Installer.matches

        def stale_match(device, lba, *args, **kwargs):
            if lba == FULL.log_first - 1:
                return True
            return original(device, lba, *args, **kwargs)

        with redirect_stdout(None), patch.object(installer.Installer, "matches", stale_match):
            with self.assertRaisesRegex(ValueError, "failed RAW readback"):
                tla.check_data_boot()

    def test_native_and_legacy_selectors(self):
        tla.check_apfs_payload()
        with patch.object(policy, "validate_boot_args", return_value=None):
            with self.assertRaisesRegex(ValueError, "missing q8b-apfs"):
                tla.check_apfs_payload()
        with patch.object(policy, "GRAPHICS_MEMORY_MAP", policy.RAM_GRAPHICS_MEMORY_MAP):
            with self.assertRaisesRegex(ValueError, "RAMDisk"):
                tla.check_apfs_payload()
        with patch.object(policy, "validate_kernel", return_value=None):
            with self.assertRaisesRegex(ValueError, "Q8B UFS layout v3"):
                tla.check_apfs_payload()

    def test_driver_mapping_bounds_and_retry_limit(self):
        tla.check_native_io()
        read = Path.read_text
        for filename, marker, replacement in (
            ("RootLayout.h", "0xef, 0x57, 0x34, 0x7c", "0x00, 0x57, 0x34, 0x7c"),
            ("NativeUfs.cpp", "hostRead4k (0, gStoreRegionFirst + rel", "hostRead4k (1, gStoreRegionFirst + rel"),
            ("NativeUfs.cpp", "blocks > gStoreRegionBlocks - rel", "blocks > gStoreRegionBlocks"),
            ("NativeUfsData.h", "count > q8bV3::dataBlocks () - block", "count > q8bV3::dataBlocks ()"),
            ("NativeUfsData.h", "while (online && available != allocated)", "while (false)"),
            ("RootCommands.h", "kBusyRetries = 50;", "kBusyRetries = 500;"),
            ("RootCommands.h", "lun != 0 || !src", "lun != 1 || !src"),
        ):
            def altered(path, *args, **kwargs):
                text = read(path, *args, **kwargs)
                return text.replace(marker, replacement) if path.name == filename else text

            with self.subTest(marker=marker), patch.object(Path, "read_text", altered):
                with self.assertRaisesRegex(ValueError, filename):
                    tla.check_native_io()


if __name__ == "__main__":
    unittest.main()
