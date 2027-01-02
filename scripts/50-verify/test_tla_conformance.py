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
import board_config  # noqa: E402
import mk_edl_bundle as edl  # noqa: E402
import mk_esp_image as esp  # noqa: E402
import resident_package_policy as policy  # noqa: E402
import verify_tla_conformance as tla  # noqa: E402
from legacy_ufs import FULL  # noqa: E402
from ufs_layout import DATA_IMAGE  # noqa: E402


def replace_source(filename, marker, replacement):
    read = Path.read_text

    def altered(path, *args, **kwargs):
        text = read(path, *args, **kwargs)
        return text.replace(marker, replacement) if path.name == filename else text

    return patch.object(Path, "read_text", altered)


class InstallPlanTests(unittest.TestCase):
    def test_independent_image_and_v3_profile(self):
        tla.check_ufs_plan()
        board = esp.parse_kv_config(ROOT / "configs" / board_config.RESIDENT)
        for key, value in (("QCOM_MACOS_TARGET_NAME", "radxa-q8b-macos27-edl-adreno"), ("QCOM_MACOS_STORAGE", "ufs"),
                           ("QCOM_MACOS_FLASH_METHOD", "edl"), ("QCOM_MACOS_UFS_LAYOUT", "3"), ("QCOM_MACOS_WANT_DATA_RAMDISK", "1")):
            with self.subTest(key=key), patch.object(esp, "parse_kv_config", return_value={**board, key: value}):
                with self.assertRaisesRegex(ValueError, "storage-independent"):
                    tla.check_ufs_plan()
        cfg = board_config.ufs_config(board)
        for stale in (dict(cfg, QCOM_MACOS_UFS_LAYOUT="2"), dict(cfg, QCOM_MACOS_SECTOR_SIZE="512")):
            with patch.object(board_config, "ufs_config", return_value=stale):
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


class BootDiskTests(unittest.TestCase):
    def test_conflicting_selectors_and_stale_receipts_are_detected(self):
        validate = policy.validate_boot_args

        def accepts_preset_nsid(args, **options):
            validate(args.replace(" q8b-nsid=7", ""), **options)

        with patch.object(policy, "validate_boot_args", accepts_preset_nsid):
            with self.assertRaisesRegex(ValueError, "q8b-nsid"):
                tla.check_apfs_payload()
        with patch.object(edl, "validate_native_storage", return_value=True):
            with self.assertRaisesRegex(ValueError, "invalid automatic ESP"):
                tla.check_apfs_payload()
        with patch.object(policy, "NVME_SUFFIX", policy.NVME_SUFFIX[:-1]):
            with self.assertRaisesRegex(ValueError, "truncated automatic handoff"):
                tla.check_apfs_payload()

    def test_nvme_namespace_must_match_before_native_io(self):
        tla.check_nvme_plan()
        with replace_source("NativeUfs.cpp", "selected != nsid", "selected == nsid"):
            with self.assertRaisesRegex(ValueError, "NativeUfs.cpp"):
                tla.check_nvme_plan()

    def test_automatic_disk_checks_guard_both_handoffs(self):
        with redirect_stdout(None):
            self.assertEqual(tla.check_boot_pipeline_conformance(), [])
        for filename, marker, replacement in (
            ("BootPipelineLifecycle.cfg", "BootDiskBinding", ""),
            ("BootPipelineLifecycle.tla", "rtc == IF available", r"rtc == IF nvme /\ available"),
            ("BootPipelineLifecycle.tla", r"prefix \o rtc \o nsid", r"prefix \o nsid \o rtc"),
            ("BootPipelineLifecycle.tla", "rtc == IF handoff.rtcAvailable",
             r"rtc == IF espParent = Nvme /\ handoff.rtcAvailable"),
            ("BootPipelineLifecycle.tla", r"\A available \in BOOLEAN", r"\A available \in {TRUE}"),
            ("BootPipelineLifecycle.tla", "Remaining > (IF window = OtherWindow THEN 0 ELSE RtcArgLength)",
             "Remaining > 0"),
            ("build_plan.py", 'args.append("--auto-storage")', 'args.append("--nvme")'),
            ("mk_esp_image.py", '"transport": "auto"', '"transport": "nvme"'),
            ("mk_edl_bundle.py", "AUTO_STORAGE_MARKER not in start", "False"),
            ("boot_log_reader.h", "!boot_log_same_parent(path, esp)", "0"),
            ("boot_log_reader.h", "media->nvme = media->nvme_path", "media->nvme = 1"),
            ("boot_log_reader.h", "aligned_end = (last + 1) / mib * mib", "aligned_end = last + 1"),
            ("boot_log_reader.h", "edges[QCOM_MACOS_LOG] = limit - log_blocks", "edges[QCOM_MACOS_LOG] = limit"),
            ("fb_storage.c", "boot_log_full_edges(media->BlockSize, media->LastBlock, edges)", "1"),
            ("fb_storage.c", "backup = last - GPT_TABLE_BYTES / block", "backup = last - 4"),
            ("stage_payload.py", "LOG_BLOCKS // ALIGN if native else 1024", "1024"),
            ("boot_log_reader.h", "!boot_log_check_layout(bs, header,", "boot_log_check_layout(bs, header,"),
            ("boot_log_reader.h", "status != BOOT_LOG_MEDIA_CHANGED", "1"),
            ("boot_args.h", "BOOT_ARGS_CAP = 1024", "BOOT_ARGS_CAP = 1023"),
            ("qcom_macos_start.c", "[Q8BStart] storage=auto", "[Q8BStart]"),
            ("qcom_macos_start.c", "if (selected) return DISK_INVALID;", ""),
            ("qcom_macos_start.c", "(media.automatic || media.apfs) && !media.verified", "0"),
            ("qcom_macos_start.c", "memcpy(args + offset, selected,", "memcpy(args, selected,"),
            ("qcom_macos_start.c", "--offset;", "++offset;"),
            ("qcom_macos_start.c", "lb_hex(&arg, media.nsid, 8)", "lb_hex(&arg, 1, 8)"),
            ("qcom_macos_start.c", "media.automatic ? RTC_ARG_LENGTH : 0",
             "media.automatic && media.nvme ? RTC_ARG_LENGTH : 0"),
            ("qcom_macos_start.c", "length + arg.len + reserve >= BOOT_ARGS_CAP",
             "length + arg.len + reserve > BOOT_ARGS_CAP"),
            ("qcom_macos_start.c", "if (length + RTC_ARG_LENGTH + arg.len < BOOT_ARGS_CAP)",
             "if (media.nvme && length + RTC_ARG_LENGTH + arg.len < BOOT_ARGS_CAP)"),
            ("qcom_macos_start.c", "length + RTC_ARG_LENGTH + arg.len < BOOT_ARGS_CAP",
             "length + RTC_ARG_LENGTH + arg.len <= BOOT_ARGS_CAP"),
            ("qcom_macos_start.c", "((UINT64)utc << 32) | seconds", "((UINT64)seconds << 32) | utc"),
            ("qcom_macos_start.c", "return length;", "return length + RTC_ARG_LENGTH;"),
            ("qcom_macos_start.c", "memcpy(boot_args, retry_args,", "memcpy(boot_args, boot_args,"),
            ("slot_payload.c", "UINT64 rtc = board_rtc(rt);", "if (!nsid) return;\n    UINT64 rtc = board_rtc(rt);"),
            ("slot_payload.c", "if (nsid) cursor = append_hex(cursor, NSID_ARG", "cursor = append_hex(cursor, NSID_ARG"),
            ("slot_payload.c", "RTC_ARG, rtc, 16", "RTC_ARG, rtc, 8"),
            ("BootLog.c", "if (installed) {",
             'if (installed) {\n    unsigned nvme = 0;\n'
             '    if (!PE_parse_boot_argn("q8b-nvme", &nvme, sizeof nvme) || nvme != 1) return;'),
            ("BootLog.c", "armdt_platform_clock_register(qcom_macos_read_clock, NULL);", ""),
        ):
            with self.subTest(marker=marker), replace_source(filename, marker, replacement):
                errors = tla.check_boot_pipeline_conformance()
                self.assertTrue(any(filename in error for error in errors), errors)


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
        for filename, marker, replacement in (
            ("RootLayout.h", "0xef, 0x57, 0x34, 0x7c", "0x00, 0x57, 0x34, 0x7c"),
            ("RootLayout.h", "end - kMiBBlocks - kLogBlocks", "end - kLogBlocks"),
            ("RootLayout.h", "first - kDataFirst", "first - kSystemFirst"),
            ("RootLayout.h", "end * scale - 1", "(end - 1) * scale"),
            ("NativeUfs.cpp", "hostRead4k (0, gStoreRegionFirst + rel", "hostRead4k (1, gStoreRegionFirst + rel"),
            ("NativeUfs.cpp", "blocks > gStoreRegionBlocks - rel", "blocks > gStoreRegionBlocks"),
            ("NativeUfsData.h", "count > qcomMacosV3::dataBlocks () - block", "count > qcomMacosV3::dataBlocks ()"),
            ("NativeUfsData.h", "while (online && available != allocated)", "while (false)"),
            ("RootCommands.h", "kBusyRetries = 50;", "kBusyRetries = 500;"),
            ("RootCommands.h", "lun != 0 || !src", "lun != 1 || !src"),
        ):
            with self.subTest(marker=marker), replace_source(filename, marker, replacement):
                with self.assertRaisesRegex(ValueError, filename):
                    tla.check_native_io()


if __name__ == "__main__":
    unittest.main()
