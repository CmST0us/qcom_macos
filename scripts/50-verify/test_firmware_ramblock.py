"""Run the firmware and RamBlock build entry points against tiny, isolated sources."""
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest


SCRIPTS = Path(__file__).resolve().parents[1]
RAMBLOCK = "20-kernel/prepare-ramblock.sh"
UEFI = "10-firmware/build-uefi-apps.sh"
DARWIN = "10-firmware/build-darwinboot.sh"
DRIVER = "build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"


def snapshot(directory):
    return {p.relative_to(directory).as_posix(): p.read_bytes() if p.is_file() else None
            for p in directory.rglob("*")}


class BuildTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="q8b build ")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.build = self.root / "build"
        self.firmware = self.build / "firmware"
        self.unixnu = self.root / "third_party/UniXNU"
        self.driver = self.unixnu / DRIVER
        for name in (RAMBLOCK, UEFI, DARWIN, "lib/common.sh", "lib/artifact_publish.py", "lib/release_names.py"):
            target = self.root / "scripts" / name
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(SCRIPTS / name, target)
        self.write("third_party/lz4/lib/lz4.c", "int lz4(void) { return 0; }\n")

    def write(self, relative, contents):
        path = self.root / relative
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(contents)
        return path

    def build_script(self, script, *args, success=True):
        env = dict(os.environ, QCOM_MACOS_PYTHON=sys.executable, TMPDIR=str(self.root),
                   CLANG_MODULE_CACHE_PATH=str(self.root / "modules"))
        result = subprocess.run(["bash", self.root / "scripts" / script, *args], cwd=self.root,
                                env=env, text=True, stdin=subprocess.DEVNULL, capture_output=True)
        self.assertEqual(result.returncode == 0, success, result.stdout + result.stderr)
        return result

    def ramblock_sources(self):
        src = self.unixnu / "drivers/RamBlock"
        self.write(src / "LICENSE", "license\n")
        self.write(src / "Driver.cpp", '#include "Driver.h"\n')
        # Exercise an offset hunk, which can leave an extra .orig beside the header.
        self.write(src / "Driver.h", "#pragma once\n#define STEP 0\n")
        self.write(src / "Test/persist.cpp", '#include "../Driver.h"\nint main() { return STEP != 4; }\n')
        patches = Path("board/patches/ramblock")
        for i, name in enumerate(("init-empty", "ram-trial", "snapshot", "direct-store")):
            self.write(patches / f"{name}.patch",
                       f"--- a/Driver.h\n+++ b/Driver.h\n@@ -1 +1 @@\n-#define STEP {i}\n+#define STEP {i + 1}\n")
        self.write(patches / "QcomMacosRamTrial.h", "#define RESULT 0\n")
        self.write(patches / "QcomMacosSnapshot.h", "#define EXPECTED 4\n")
        self.write("board/scripts/test_qcom_macos_ram_trial.cpp",
                   '#include "Driver.h"\n#include "QcomMacosRamTrial.h"\n#include "QcomMacosSnapshot.h"\n'
                   "int main() { return STEP == EXPECTED ? RESULT : 1; }\n")
        return src

    def test_ramblock_replaces_corrupt_tree_and_drops_removed_headers(self):
        src = self.ramblock_sources()
        obsolete = self.write(src / "Removed.h", "old\n")
        sibling = self.write("build/data-boot/runtime/other", "keep")
        self.build_script(RAMBLOCK)
        output = self.build / "data-boot/RamBlock"
        self.assertTrue((output / "Removed.h").exists())
        obsolete.unlink()
        (output / "Driver.h").write_text("corrupt\n")
        (output / "Test/stale.cpp").touch()
        self.build_script(RAMBLOCK)
        self.assertEqual((output / "Driver.h").read_text(), "#pragma once\n#define STEP 4\n")
        self.assertEqual(set(snapshot(output)), {"LICENSE", "Driver.cpp", "Driver.h", "Test",
                                                 "Test/persist.cpp", "QcomMacosRamTrial.h", "QcomMacosSnapshot.h"})
        self.assertEqual((src / "Driver.h").read_text(), "#pragma once\n#define STEP 0\n")
        self.assertEqual(sibling.read_text(), "keep")
        self.assertEqual(set(output.parent.iterdir()), {output, sibling.parent})

    def test_bad_patch_or_failed_self_test_preserves_ramblock(self):
        src = self.ramblock_sources()
        self.build_script(RAMBLOCK)
        previous = snapshot(self.build)
        self.write(src / "Driver.cpp", "int changed;\n")
        self.write("board/patches/ramblock/QcomMacosRamTrial.h", "#define RESULT 7\n")
        self.assertEqual(self.build_script(RAMBLOCK, success=False).returncode, 7)
        self.assertEqual(snapshot(self.build), previous)
        self.write("board/patches/ramblock/QcomMacosRamTrial.h", "#define RESULT 0\n")
        self.write("board/patches/ramblock/snapshot.patch", "invalid patch\n")
        self.build_script(RAMBLOCK, success=False)
        self.assertEqual(snapshot(self.build), previous)

    def uefi_sources(self):
        for name in ("loader/qcom_macos_start", "probe/radxa_q8b_probe", "probe/radxa_q8b_ufs_probe",
                     "probe/radxa_q8b_ramtest", "fastboot/qcom_macos_fastboot"):
            self.write(f"firmware/{name}.c", "int efi_main(void) { return 0; }\n")
        for name in ("loader/kernel_volume", "fastboot/boot_image", "fastboot/fb_proto",
                     "fastboot/fb_storage", "fastboot/fb_tcp"):
            self.write(f"firmware/{name}.c", "")
        for name in ("test_fb_proto", "test_boot_image"):
            self.write(f"firmware/fastboot/{name}.c", "int main(void) { return 0; }\n")

    def test_uefi_images_have_zero_timestamps_and_reproducible_bytes(self):
        self.uefi_sources()
        self.write("build/firmware/DarwinBoot.efi", "driver")
        self.write("build/firmware/other.efi", "other")
        self.build_script(UEFI)
        images = snapshot(self.firmware)
        self.assertEqual(images.pop("DarwinBoot.efi"), b"driver")
        self.assertEqual(images.pop("other.efi"), b"other")
        self.assertEqual(set(images), {"QcomMacosStart.efi", "RadxaQ8BProbe.efi", "RadxaQ8BUfsProbe.efi",
                                       "RadxaQ8BRamTest.efi", "QcomMacosFastboot.efi"})
        for name, data in images.items():
            pe, = struct.unpack_from("<I", data, 60)
            self.assertEqual(data[pe:pe + 6], b"PE\0\0\x64\xaa", name)
            self.assertEqual(struct.unpack_from("<I", data, pe + 8)[0], 0, name)
        previous = snapshot(self.build)
        self.build_script(UEFI)
        self.assertEqual(snapshot(self.build), previous)
        self.assertEqual(list(self.build.iterdir()), [self.firmware])

    def test_host_test_and_last_app_failure_publish_nothing(self):
        self.uefi_sources()
        host_test = self.write("firmware/fastboot/test_boot_image.c", "int main(void) { return 7; }\n")
        self.assertEqual(self.build_script(UEFI, success=False).returncode, 7)
        self.assertEqual(snapshot(self.build), {})
        host_test.write_text("int main(void) { return 0; }\n")
        self.write("build/firmware/QcomMacosStart.efi", "published")
        self.write("build/firmware/DarwinBoot.efi", "keep")
        previous = snapshot(self.build)
        self.write("firmware/fastboot/qcom_macos_fastboot.c", "#error fail last application\n")
        self.assertIn("fail last application", self.build_script(UEFI, success=False).stderr)
        self.assertEqual(snapshot(self.build), previous)

    def test_failed_final_replacement_rolls_back_other_images(self):
        self.uefi_sources()
        self.write("build/firmware/QcomMacosStart.efi/other", "keep")
        self.write("build/firmware/RadxaQ8BProbe.efi", "published")
        previous = snapshot(self.build)
        failure = self.build_script(UEFI, success=False)
        self.assertIn("Expected a regular output file", failure.stderr)
        self.assertEqual(snapshot(self.build), previous)

    def test_darwinboot_rebuild_checks_driver_before_replacing_only_its_file(self):
        other = self.write("build/firmware/QcomMacosStart.efi", "keep")
        self.write("build/firmware/DarwinBoot.efi", "published")
        previous = snapshot(self.build)
        self.assertIn("--rebuild", self.build_script(DARWIN, success=False).stderr)
        self.assertEqual(snapshot(self.build), previous)
        self.write(self.driver, "truncated")
        self.build_script(DARWIN, success=False)
        self.assertEqual(snapshot(self.build), previous)
        header = bytearray(96)
        header[:2] = b"MZ"
        struct.pack_into("<I4sH", header, 60, 64, b"PE\0\0", 0xAA64)
        struct.pack_into("<H", header, 88, 0x20B)
        self.driver.write_bytes(header + b"OTHER")
        self.assertIn("Invalid PE32+ AArch64 DarwinBoot", self.build_script(DARWIN, success=False).stderr)
        self.assertEqual(snapshot(self.build), previous)
        self.driver.unlink()
        driver = header + b"DARWINBOOT"
        (self.unixnu / "driver").write_bytes(driver)
        self.write(self.unixnu / "scripts/build-darwinboot.sh", f"cp driver {DRIVER}\n")
        report = self.build_script(DARWIN, "--rebuild")
        self.assertIn(hashlib.sha256(driver).hexdigest(), report.stdout)
        self.assertEqual(snapshot(self.firmware), {other.name: b"keep", self.driver.name: driver})
        self.assertEqual(list(self.build.iterdir()), [self.firmware])


if __name__ == "__main__":
    unittest.main()
