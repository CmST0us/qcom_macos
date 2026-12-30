"""Check the native APFS ESP, commissioning copy and historical RAM payloads."""
from contextlib import ExitStack
import hashlib
import importlib
import json
import os
import subprocess
import sys
import unittest
from unittest.mock import patch
from uuid import UUID

from test_resident_package_policy import ROOT, UNIXNU, adreno_stage_fixture, legacy_data_payload
from mk_edl_bundle import validate_adreno_esp
import mk_esp_image as esp
from ufs_layout import DATA_IMAGE, FULL


class AdrenoEspTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.stage, _, _ = stack.enter_context(adreno_stage_fixture(usb_host=True, dpu_mode=3, video=True))
        self.root = self.stage.parent
        self.image = self.root / "release/esp.img"
        self.manifest = json.loads((self.stage / "manifest.json").read_bytes())
        self.payload = {name: (self.stage / name).read_bytes() for name in esp.ADRENO_PAYLOAD}

    def test_shell_restages_over_packed_data_with_real_adt(self):
        stale = self.stage / "scratch-data.img"
        stale.write_bytes(b"stale")
        with self.assertRaisesRegex(SystemExit, "scratch-data.img"):
            esp.read_stage(self.stage, "adreno-metal", "auto", persistent=True, native=True)
        out = self.root / "unixnu"
        (out / "feeds").symlink_to(os.path.relpath(UNIXNU / "out/feeds", out))
        command = ["bash", ROOT / "scripts/30-storage/stage-payload.sh", "--profile", "adreno-metal",
                   "--boot-mode", "auto", "--kernel", self.root / "kernel", "--vroot", self.root / "policy",
                   "--mount-runtime", self.root, "--unixnu-out", out, "--out-dir", self.stage,
                   "--usb-host", "--dpu", "3", "--video"]
        subprocess.run(command, check=True, env=dict(os.environ, Q8B_PYTHON=sys.executable,
                                                    PYTHONDONTWRITEBYTECODE="1", Q8B_DATA_RAMDISK="ignored.dbr"))
        self.assertFalse(stale.exists())
        payload, manifest, _ = esp.read_stage(self.stage, "adreno-metal", "auto", persistent=True, native=True)
        self.assertEqual(set(manifest["adt_memory_map"]), {"TrustCache", "RootPolicies", "GpuAddon"})
        esp.adreno_stage_metadata(payload, manifest, usb_host=True, dpu_mode=3, video=True)

    def test_native_fat_and_commissioning_copy(self):
        config = ROOT / "configs/q8b_macos27_edl_adreno_defconfig"
        # Limit the FAT32 fixture to 40 MiB while exercising the normal CLI and readback.
        small = dict(esp.image_config(config, 3), Q8B_ESP_SIZE_MIB="40")
        for name in ("Q8BStart.efi", "DarwinBoot.efi", "Q8BFastboot.efi", "usb.efi", "usb.dtb", "usb.cpio.gz"):
            (self.root / name).write_bytes(name.encode())
        args = ["mk_esp_image.py", "--config", str(config), "--firmware-dir", str(self.root),
                "--stage-dir", str(self.stage), "--usb-dir", str(self.root), "--usb-host", "--dpu", "3",
                "--video", "--out", str(self.image)]
        with patch.object(esp, "image_config", return_value=small), patch.object(sys, "argv", args):
            self.assertEqual(esp.main(), 0)
        meta = json.loads(self.image.with_suffix(".json").read_bytes())
        self.assertEqual(meta["layout_version"], 3)
        self.assertIs(meta["has_data_ramdisk"], False)
        self.assertEqual(meta["fat_bps"], 512)
        kernel_sha = self.manifest["files"]["kernel.macho"]["sha256"]
        self.assertEqual(meta["storage"], {**FULL.store(), "kernel_sha256": kernel_sha})
        self.assertEqual(meta["storage"]["data_mode"], "native-apfs")
        self.assertEqual(meta["storage"]["data_pages"], 26_807_808)
        self.assertEqual(validate_adreno_esp(self.image, meta, usb_host=True, dpu_mode=3, video=True), self.payload)

        with patch.object(sys, "path", [str(ROOT / "scripts/30-storage"), *sys.path]):
            bench = importlib.import_module("build-commissioning-esp")
        out = self.root / "commissioning"
        output = out / "bench-esp.img"
        work = out / "work"
        kernel = self.payload["kernel.macho"] + b"q8b-commission\0q8b-boot\0QBH1 attempt= RESTART ERR"
        (work / "kernel").mkdir(parents=True)
        (work / "kernel/kernel.macho").write_bytes(kernel)
        (work / "kernel/kernel.json").write_text(json.dumps({"candidate_sha256": hashlib.sha256(kernel).hexdigest()}))
        policies = work / "tree/build/sheng-source-storage/root-policies.bin"
        policies.parent.mkdir(parents=True)
        policies.write_bytes(self.payload["kernel.macho.vroot"])
        info = dict(meta, sha256={"esp.img": meta["sha256"]})
        with (patch.multiple(bench, ROOT=self.root, OUT=out, OUTPUT=output, WORK=work),
              patch.dict(bench.RELEASE, verify_release=lambda release: (info, True))):
            bench.build(self.image.parent)
            self.assertEqual(esp.sha256_file(self.image), meta["sha256"])
            expected = self.payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-commission=1 log-sys=1 exec-log=1\n"
            self.assertEqual(esp.read_adreno_esp(output, usb_fastboot=True),
                             {**self.payload, "kernel.macho": kernel, "BOOT_ARGS.TXT": expected})
            policies.write_bytes(b"other")
            with self.assertRaisesRegex(ValueError, "根卷策略"):
                bench.build(self.image.parent)

    def test_readback_detects_legacy_and_rejects_mixed_payloads(self):
        self.image.parent.mkdir()
        self.image.write_bytes(bytes(2 << 20))
        esp.run_mtools(["mformat", "-i", str(self.image), "::"])
        esp.run_mtools(["mmd", "-i", str(self.image), "::/EFI", "::/EFI/Q8B"])

        def copy(name, data):
            esp.run_mtools(["mcopy", "-o", "-i", str(self.image), "-", f"::/EFI/Q8B/{name}"], data)

        for name, data in self.payload.items():
            copy(name, data)
        volume = UUID(int=1)
        legacy = legacy_data_payload(self.payload, volume)
        seed = legacy.pop("scratch-data.img")
        copy("scratch-data.img", seed)
        with self.assertRaisesRegex(SystemExit, "scratch-data.img"):
            esp.read_adreno_esp(self.image)
        for name, content in legacy.items():
            copy(name, content)
        payload = esp.read_adreno_esp(self.image)
        self.assertEqual(payload["scratch-data.img"], seed)
        options = dict(usb_host=True, dpu_mode=3, video=True, legacy=True)
        original = self.manifest["original_trustcache"]
        graphics = esp.adreno_metadata(payload, original, str(volume), **options)
        storage = dict(log_reserve_mib=1024, data_volume_uuid=str(volume), data_pages=2_621_440,
                       data_sha256=hashlib.sha256(seed).hexdigest(),
                       kernel_sha256=hashlib.sha256(payload["kernel.macho"]).hexdigest())
        meta = dict(storage=storage, native_graphics=graphics, usb_fastboot=False, bytes=2 << 20, mib=2, sectors_4k=512)
        self.assertEqual(validate_adreno_esp(self.image, meta, usb_host=True, dpu_mode=3, video=True), payload)
        with self.assertRaisesRegex(SystemExit, "UUID"):
            esp.adreno_metadata(payload, original, str(UUID(int=2)), **options)
        for marker in (b".AppleSetupDone", b"ShadowHashData", b"autoLoginUser"):
            with self.subTest(marker=marker), self.assertRaisesRegex(SystemExit, "first-install"):
                esp.adreno_metadata({**payload, "scratch-data.img": seed + marker}, original, str(volume), **options)
        copy(DATA_IMAGE, b"installer")
        with self.assertRaisesRegex(SystemExit, DATA_IMAGE):
            esp.read_adreno_esp(self.image)


if __name__ == "__main__":
    unittest.main()
