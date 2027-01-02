"""Check defconfig handling without building images or invoking a device backend."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "scripts/lib"
CONFIGS = ROOT / "configs"
sys.path.insert(0, str(LIB))
import board_config  # noqa: E402
import mk_esp_image  # noqa: E402


class BoardConfigTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.directory = Path(folder.name).resolve()
        self.path = self.directory / "fixture_defconfig"
        self.base = (CONFIGS / "radxa_q8b_macos27_edl_standalone_defconfig").read_text(encoding="utf-8")
        self.native = (CONFIGS / "radxa_q8b_macos27_edl_adreno_defconfig").read_text(encoding="utf-8")

    def cli(self, path):
        return subprocess.run([sys.executable, "-B", str(LIB / "board_config.py"), path],
                              cwd=self.directory, text=True, capture_output=True)

    def reject(self, text, reason):
        self.path.write_text(text, encoding="utf-8")
        with self.assertRaisesRegex(ValueError, reason):
            board_config.parse_kv_config(self.path)

    def test_all_defconfigs_match_the_esp_and_make_interfaces(self):
        configs = sorted(CONFIGS.glob("*_defconfig"))
        self.assertTrue(configs)
        for source in configs:
            with self.subTest(config=source.name):
                fixture = self.directory / source.name
                fixture.write_bytes(source.read_bytes())
                lines = [line for line in fixture.read_text(encoding="utf-8").splitlines()
                         if line.strip() and not line.lstrip().startswith("#")]
                expected = dict(line.split("=", 1) for line in lines)
                self.assertEqual(board_config.parse_kv_config(fixture), expected)
                self.assertEqual(mk_esp_image.image_config(fixture, 0), expected)
                result = self.cli(fixture.name)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, " ".join(lines) + "\n")
                self.assertEqual(result.stderr, "")

    def test_comments_crlf_and_reordered_assignments(self):
        lines = self.base.splitlines()
        self.path.write_bytes(("\t# fixture\r\n\r\n" + "\r\n".join(reversed(lines))).encode())
        self.assertEqual(board_config.parse_kv_config(self.path)["QCOM_MACOS_BOOT_PROFILE"], "smp")

    def test_resident_configuration_only_acquires_geometry_for_the_ufs_packager(self):
        neutral = (CONFIGS / board_config.RESIDENT).read_text()
        self.path.write_text(neutral)
        cfg = board_config.parse_kv_config(self.path)
        old = board_config.parse_kv_config(CONFIGS / board_config.LEGACY_RESIDENT)
        expected = dict(old, QCOM_MACOS_TARGET_NAME=board_config.RESIDENT_NAME, QCOM_MACOS_NETWORK="1",
                        QCOM_MACOS_BLUETOOTH="1", QCOM_MACOS_TYPEC="1", QCOM_MACOS_DISPLAY_AUDIO="1")
        self.assertEqual(board_config.ufs_config(cfg), expected)
        self.assertNotIn("QCOM_MACOS_SECTOR_SIZE", cfg)
        for field in ("QCOM_MACOS_FLASH_METHOD", "QCOM_MACOS_UFS_LAYOUT", "QCOM_MACOS_LUN0_TOTAL_SECTORS"):
            self.reject(neutral + f"\n{field}={old[field]}\n", "unknown.*" + field)
        self.reject(neutral.replace("512", "256"), "QCOM_MACOS_ESP_SIZE_MIB")
        self.reject(neutral.replace("radxa-q8b-macos", "radxa-q8b-macos-ufs"), "QCOM_MACOS_TARGET_NAME")
        self.reject(self.base.replace("radxa-q8b-macos27-edl-standalone", board_config.RESIDENT_NAME), "QCOM_MACOS_TARGET_NAME")

    def test_missing_duplicate_and_unknown_keys(self):
        for line in self.native.splitlines(keepends=True):
            if not line.startswith("QCOM_MACOS_"):
                continue
            key = line.split("=", 1)[0]
            with self.subTest(key=key):
                self.reject(self.native.replace(line, ""), "missing.*" + key)
                self.reject(self.native + "\n" + line, "duplicate.*" + key)
        for key in ("QCOM_MACOS_UNEXPECTED", "SHELL", "MAKEFLAGS"):
            with self.subTest(key=key):
                self.reject(self.base + f"\n{key}=other\n", "unknown.*" + key)

    def test_directives_injection_and_path_values(self):
        for line in ("include extra.mk", "export NAME=bad", "QCOM_MACOS_BOOT_MODE:=auto", "echo bad",
                     "QCOM_MACOS_TARGET_NAME =new", "\tcommand", "$(info bad)"):
            with self.subTest(line=line):
                self.reject(self.base + "\n" + line, "KEY=value")
        for value in ("", ".", "..", "../release", "sub/dir", "/root", r"sub\dir", "-flag",
                      "$(shell echo bad)", "$$NAME", "x;y", "x=y", "x#comment", "x\ty", "x y",
                      "x|y", "x\\", "x\x00", "x\u2028", "x\vy", "x\r#comment", "`echo bad`", "x" * 256):
            with self.subTest(value=value):
                self.reject(self.base.replace("radxa-q8b-macos27-edl-standalone", value), "QCOM_MACOS_TARGET_NAME")

    def test_geometry_must_match_the_layout_in_canonical_decimal(self):
        for value in ("0", "512", "+4096", "-4096", "04096", "0x1000", "4_096", "4096 ", "４０９６", "9" * 5000):
            with self.subTest(value=value[:20]):
                self.reject(self.base.replace("4096", value), "QCOM_MACOS_SECTOR_SIZE")
        dual = (CONFIGS / "radxa_q8b_macos27_dualboot_dev_defconfig").read_text(encoding="utf-8")
        for source in (self.base, dual):
            for line in source.splitlines():
                key, _, value = line.partition("=")
                if value.isdecimal():
                    with self.subTest(key=key, value=value):
                        self.reject(source.replace(line, f"{key}={int(value) + 1}"), key)
        # Even a matching block count must not move userdata into the Ubuntu slot.
        self.reject(dual.replace("23658752", "131328").replace("7587328", "31114752"), "QCOM_MACOS_USERDATA_FIRST_LBA")

    def test_conflicting_roles(self):
        for key, value in (("QCOM_MACOS_BOOT_MODE", "oneshot"), ("QCOM_MACOS_FLASH_METHOD", "adb-dev"),
                           ("QCOM_MACOS_WANT_DATA_RAMDISK", "1"), ("QCOM_MACOS_BOOT_PROFILE", "single"),
                           ("QCOM_MACOS_BOOT_PROFILE", "unknown"), ("QCOM_MACOS_FLASH_LAYOUT", "dualboot"),
                           ("QCOM_MACOS_TARGET_NAME", "radxa-q8b-macos27-edl-adreno"),
                           ("QCOM_MACOS_TARGET_NAME", "RADXA-Q8B-MACOS27-EDL-ADRENO")):
            with self.subTest(key=key, value=value):
                line = next(line for line in self.base.splitlines() if line.startswith(key + "="))
                self.reject(self.base.replace(line, f"{key}={value}"), key)
        self.reject(self.base + "\nQCOM_MACOS_UFS_LAYOUT=2\n", "QCOM_MACOS_UFS_LAYOUT")
        self.reject(self.native.replace("QCOM_MACOS_UFS_LAYOUT=3", "QCOM_MACOS_UFS_LAYOUT=2"), "QCOM_MACOS_UFS_LAYOUT")
        self.reject(self.native.replace("QCOM_MACOS_WANT_DATA_RAMDISK=0", "QCOM_MACOS_WANT_DATA_RAMDISK=1"), "QCOM_MACOS_WANT_DATA_RAMDISK")
        self.reject(self.native.replace("radxa-q8b-macos27-edl-adreno", "other"), "QCOM_MACOS_TARGET_NAME")

    def test_cli_and_esp_reject_the_whole_file_on_error(self):
        self.path.write_text(self.base + "\nQCOM_MACOS_BOOT_MODE=oneshot\n", encoding="utf-8")
        with self.assertRaisesRegex(ValueError, "duplicate.*QCOM_MACOS_BOOT_MODE"):
            mk_esp_image.parse_kv_config(self.path)
        result = self.cli(self.path)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(result.stdout, "")
        self.assertIn(self.path.name, result.stderr)
        self.assertIn("QCOM_MACOS_BOOT_MODE", result.stderr)
        self.assertNotIn("Traceback", result.stderr)

    def test_bad_files_and_paths(self):
        self.path.write_text(self.base, encoding="utf-8")
        link = self.directory / "link_defconfig"
        link.symlink_to(self.path.name)
        invalid = self.directory / "invalid_defconfig"
        invalid.write_bytes(b"\xff")
        traversal = self.directory / ".." / self.directory.name / self.path.name
        for path in (link, self.directory, "missing_defconfig", invalid, traversal):
            with self.subTest(path=path):
                result = self.cli(path)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(result.stdout, "")
                self.assertTrue(result.stderr.strip())
                self.assertNotIn("Traceback", result.stderr)


if __name__ == "__main__":
    unittest.main()
