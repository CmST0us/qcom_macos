"""Check the native APFS ESP, commissioning copy and historical RAM payloads."""
from contextlib import ExitStack
import gzip
import hashlib
import importlib
from itertools import product
import json
import os
import struct
import subprocess
import sys
import unittest
from unittest.mock import patch
from uuid import UUID

from test_resident_package_policy import ROOT, UNIXNU, adreno_stage_fixture, legacy_data_payload
from test_resident_release_verify import efi_fixture
from mk_edl_bundle import validate_adreno_esp
import mk_esp_image as esp
import resident_package_policy as policy
from legacy_ufs import FULL
from ufs_layout import DATA_IMAGE

with patch.object(sys, "path", [str(ROOT / "scripts/30-storage"), *sys.path]):
    bench = importlib.import_module("build-commissioning-esp")


class AdrenoEspTests(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.stage, _, _ = self.stack.enter_context(adreno_stage_fixture(usb_host=True, dpu_mode=3, video=True))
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
        subprocess.run(command, check=True, env=dict(os.environ, QCOM_MACOS_PYTHON=sys.executable,
                                                    PYTHONDONTWRITEBYTECODE="1", QCOM_MACOS_DATA_RAMDISK="ignored.dbr"))
        self.assertFalse(stale.exists())
        payload, manifest, _ = esp.read_stage(self.stage, "adreno-metal", "auto", persistent=True, native=True)
        self.assertEqual(set(manifest["adt_memory_map"]), {"TrustCache", "RootPolicies", "GpuAddon"})
        esp.adreno_stage_metadata(payload, manifest, usb_host=True, dpu_mode=3, video=True)

    def build_native_image(self, *, nvme=False, auto=False, rescue=True, capability=b"[Q8BStart] storage=auto",
                           explicit=True):
        config = ROOT / "configs" / (esp.RESIDENT if auto else esp.LEGACY_RESIDENT)
        start = ("[Q8BStart]".encode("utf-16le") + b"BootHealth: accepted [Q8BStart] NVMe nsid="
                 + UUID(FULL.partitions()[-1]["guid"]).bytes_le)
        if auto:
            start += capability
        firmware = {"QcomMacosStart.efi": efi_fixture(start), "DarwinBoot.efi": efi_fixture(b"DARWINBOOT"),
                    "QcomMacosFastboot.efi": efi_fixture("[Q8BFastboot]".encode("utf-16le")),
                    "usb.efi": b"recovery", "usb.dtb": b"board",
                    "usb.cpio.gz": gzip.compress(b"070701cannot clear standalone boot counter")}
        for name, data in firmware.items():
            (self.root / name).write_bytes(data)
        args = ["mk_esp_image.py", "--config", str(config), "--firmware-dir", str(self.root),
                "--stage-dir", str(self.stage), "--usb-host", "--dpu", "3",
                "--video", "--out", str(self.image)]
        if rescue:
            args.extend(("--usb-dir", str(self.root)))
        if auto and explicit:
            args.append("--auto-storage")
        if nvme:
            args.append("--nvme")
        # Limit the FAT32 fixture to 40 MiB while exercising the normal CLI and readback.
        small = dict(esp.image_config(config, 3), QCOM_MACOS_ESP_SIZE_MIB="40")
        self.stack.enter_context(patch.object(esp, "image_config", return_value=small))
        with patch.object(sys, "argv", args):
            self.assertEqual(esp.main(), 0)
        pins = {name: (name, hashlib.sha256(firmware[name]).hexdigest()) for name in ("usb.efi", "usb.dtb")}
        self.stack.enter_context(patch.dict(bench.RELEASE["USB_BLOBS"], pins))
        return json.loads(self.image.with_suffix(".json").read_bytes())

    def commissioning_kernel(self, kernel):
        out = self.root / "commissioning"
        work = out / "work"
        (work / "kernel").mkdir(parents=True, exist_ok=True)
        (work / "kernel/kernel.macho").write_bytes(kernel)
        (work / "kernel/kernel.json").write_text(json.dumps({"candidate_sha256": hashlib.sha256(kernel).hexdigest()}))
        policies = work / "tree/build/sheng-source-storage/root-policies.bin"
        policies.parent.mkdir(parents=True, exist_ok=True)
        policies.write_bytes(self.payload["kernel.macho.vroot"])
        self.stack.enter_context(patch.multiple(bench, ROOT=self.root, OUT=out, OUTPUT=out / "bench-esp.img", WORK=work))
        return policies

    def test_native_fat_and_commissioning_copy(self):
        meta = self.build_native_image()
        self.assertEqual(meta["layout_version"], 3)
        self.assertIs(meta["has_data_ramdisk"], False)
        self.assertEqual(meta["fat_bps"], 512)
        kernel_sha = self.manifest["files"]["kernel.macho"]["sha256"]
        self.assertEqual(meta["storage"], {**FULL.store(), "kernel_sha256": kernel_sha})
        self.assertEqual(meta["storage"]["data_mode"], "native-apfs")
        self.assertEqual(meta["storage"]["data_pages"], 26_807_808)
        self.assertEqual(validate_adreno_esp(self.image, meta, usb_host=True, dpu_mode=3, video=True), self.payload)

        kernel = self.payload["kernel.macho"] + b"q8b-commission\0q8b-boot\0QBH1 attempt= RESTART ERR"
        policies = self.commissioning_kernel(kernel)
        info = dict(meta, sha256={"esp.img": meta["sha256"]})
        (self.image.parent / "build-info.json").write_text(json.dumps(info))
        with patch.dict(bench.RELEASE, verify_release=lambda release: (info, True)):
            bench.build(self.image.parent)
            self.assertEqual(esp.sha256_file(self.image), meta["sha256"])
            expected = self.payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-commission=1 log-sys=1 exec-log=1\n"
            self.assertEqual(esp.read_adreno_esp(bench.OUTPUT, usb_fastboot=True),
                             {**self.payload, "kernel.macho": kernel, "BOOT_ARGS.TXT": expected})
            policies.write_bytes(b"other")
            with self.assertRaisesRegex(ValueError, "根卷策略"):
                bench.build(self.image.parent)

    def stage_with_nvme(self):
        from extract_raw_windows import inputs

        _, windows, policies = inputs()
        index = struct.pack("<8s9Q", b"VROOTB01", 1, 3, 1712, 80, 544, 624, 544, 1168, 544)
        self.payload["kernel.macho.vroot"] = index + b"".join(policies[w.name]["manifest.header.bin"] for w in windows)
        self.payload["kernel.macho"] += (b"Q8B NVMe layout v3 q8b-nvme\0q8b-nsid\0[q8b-nvme-pcie] ASM1182 q8b-boot\0"
                                         + policies["OS"]["trusted-key.bin"])
        for name in ("kernel.macho", "kernel.macho.vroot"):
            data = self.payload[name]
            (self.stage / name).write_bytes(data)
            self.manifest["files"][name] = {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest()}
        (self.stage / "manifest.json").write_text(json.dumps(self.manifest))

    def test_auto_fat_and_commissioning_copies_keep_one_selector_and_the_shared_stage(self):
        config = ROOT / "configs/radxa-q8b-macos_defconfig"
        self.assertEqual(esp.image_config(config, 3), dict(
            QCOM_MACOS_TARGET_NAME="radxa-q8b-macos", QCOM_MACOS_NETWORK="1", QCOM_MACOS_BLUETOOTH="1",
            QCOM_MACOS_TYPEC="1", QCOM_MACOS_DISPLAY_AUDIO="1",
            QCOM_MACOS_FLASH_LAYOUT="standalone", QCOM_MACOS_BOOT_MODE="auto",
            QCOM_MACOS_BOOT_PROFILE="adreno-metal", QCOM_MACOS_ESP_SIZE_MIB="512", QCOM_MACOS_WANT_DATA_RAMDISK="0"))
        self.stage_with_nvme()
        meta = self.build_native_image(auto=True)
        self.assertEqual(meta["storage"], dict(transport="auto", data_mode="native-apfs",
                                               kernel_sha256=hashlib.sha256(self.payload["kernel.macho"]).hexdigest()))
        self.assertIs(meta["usb_fastboot"], True)
        args = self.payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-disk=auto"
        self.assertEqual(meta["native_graphics"]["boot_args"], args.decode("ascii"))
        self.assertEqual(esp.read_adreno_esp(self.image, usb_fastboot=True),
                         {**self.payload, "BOOT_ARGS.TXT": args + b"\n"})
        self.assertEqual((self.stage / "BOOT_ARGS.TXT").read_bytes(), self.payload["BOOT_ARGS.TXT"])
        self.assertEqual(json.loads((self.stage / "manifest.json").read_bytes()), self.manifest)
        license_bytes = esp.run_mtools(["mcopy", "-i", str(self.image), "::/EFI/Q8B/NVME-LICENSE.TXT", "-"], binary=True)
        self.assertEqual(license_bytes, (ROOT / "board/package/LICENSE.NvmeHost").read_bytes())

        kernel = self.payload["kernel.macho"] + b"q8b-commission\0QBH1 attempt= RESTART ERR"
        self.commissioning_kernel(kernel)
        bench.build(self.image.parent, nvme=True)
        bench.build(self.image.parent)
        self.commissioning_kernel(kernel.replace(b"q8b-nsid", b"missing"))
        with self.assertRaisesRegex(ValueError, "NVMe 或 PCIe"):
            bench.build(self.image.parent)
        for image, nvme in ((bench.OUTPUT, False), (bench.OUT / "nvme-esp.img", True)):
            copied = esp.read_adreno_esp(image, usb_fastboot=True)
            self.assertEqual(copied["kernel.macho"], kernel)
            self.assertIn(b" q8b-disk=auto q8b-commission=1 log-sys=1", copied["BOOT_ARGS.TXT"])
            self.assertEqual(b"exec-log=1" in copied["BOOT_ARGS.TXT"].split(), not nvme)
        self.assertEqual(esp.sha256_file(self.image), meta["sha256"])
        self.assertEqual(json.loads(self.image.with_suffix(".json").read_bytes()), meta)

    def test_neutral_board_defaults_to_a_universal_esp(self):
        self.stage_with_nvme()
        metadata = self.build_native_image(auto=True, explicit=False)
        self.assertEqual(metadata["storage"]["transport"], "auto")
        self.assertIn("q8b-disk=auto", metadata["native_graphics"]["boot_args"].split())
        with self.assertRaisesRegex(SystemExit, "selects storage"):
            self.build_native_image(auto=True, explicit=False, nvme=True)

    def test_auto_requires_usb_rescue_ascii_capability_and_exact_license(self):
        self.stage_with_nvme()
        with self.assertRaisesRegex(SystemExit, "USB Fastboot"):
            self.build_native_image(auto=True, rescue=False)
        with self.assertRaisesRegex(SystemExit, "storage=auto"):
            self.build_native_image(auto=True, capability="[Q8BStart] storage=auto".encode("utf-16le"))
        with patch.object(sys, "stderr"), self.assertRaises(SystemExit) as conflict:
            self.build_native_image(auto=True, nvme=True)
        self.assertEqual(conflict.exception.code, 2)
        run = esp.run_mtools

        def corrupt_readback(command, *args, **kwargs):
            if command[-2:] == [path, "-"]:
                return b"truncated"
            return run(command, *args, **kwargs)

        for path, reason in (("::/EFI/Q8B/NVME-LICENSE.TXT", "LICENSE"), ("::/EFI/BOOT/BOOTAA64.EFI", "Q8BStart")):
            with self.subTest(path=path), patch.object(esp, "run_mtools", side_effect=corrupt_readback):
                with self.assertRaisesRegex(SystemExit, reason):
                    self.build_native_image(auto=True)
                self.assertFalse(self.image.exists())
                self.assertFalse(self.image.with_suffix(".json").exists())

    def test_auto_metadata_requires_both_storage_drivers(self):
        self.stage_with_nvme()
        payload = {**self.payload, "BOOT_ARGS.TXT": self.payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-disk=auto\n"}
        options = dict(usb_host=True, dpu_mode=3, video=True)
        original = self.manifest["original_trustcache"]
        for mode in ({}, dict(nvme=True), dict(nvme=True, auto=True), dict(legacy=True, auto=True)):
            with self.subTest(mode=mode), self.assertRaises(SystemExit):
                esp.adreno_metadata(payload, original, None, **options, **mode)
        for marker in (b"Q8B UFS layout v3", b"Q8B native APFS Data", *policy.NVME_MARKERS):
            stale = payload["kernel.macho"].replace(marker, b"missing")
            with self.subTest(marker=marker), self.assertRaisesRegex(SystemExit, "kernel|NVMe"):
                esp.adreno_metadata({**payload, "kernel.macho": stale}, original, None, auto=True, **options)

    def test_auto_boot_args_validate_exact_selector_and_post_replacement_budget(self):
        base = self.manifest["boot_args"]
        options = dict(gpu_mode=4, usb_host=True, dpu_mode=3, video=True)
        policy.validate_boot_args(base, **options)
        policy.validate_boot_args(base + " q8b-nvme=1", nvme=True, **options)
        probe = base.replace("-enable_kprintf_spam", "native-ufs-probe=0") + " q8b-disk=auto"
        policy.validate_boot_args(probe, auto=True, **options)
        with self.assertRaisesRegex(SystemExit, "probe"):
            policy.validate_boot_args(probe.replace("native-ufs-probe=0", "native-ufs-probe=2"), auto=True, **options)
        for selector in ("", "q8b-disk", "q8b-disk=ufs", "q8b-disk=auto=1", "q8b-nvme=1",
                         "q8b-disk=auto q8b-disk=auto", "q8b-disk=auto q8b-nvme=0", "q8b-nvme=1 q8b-disk=auto",
                         "q8b-disk=auto q8b-nsid=1", "q8b-disk=auto q8b-rtc=0", "q8b-disk=auto q8b-boot=1"):
            with self.subTest(selector=selector), self.assertRaises(SystemExit):
                policy.validate_boot_args(base + " " + selector, auto=True, **options)
        limit = (base + " q8b-disk=auto x=").ljust(951, "a")
        handoff = limit.replace("q8b-disk=auto", "q8b-nvme=1").encode("ascii")
        self.assertEqual(len(handoff + policy.NVME_SUFFIX + b"\0"), 1024)
        policy.validate_boot_args(limit, auto=True, **options)
        with self.assertRaisesRegex(SystemExit, "NSID"):
            policy.validate_boot_args(limit + "a", auto=True, **options)

    def test_resident_bluetooth_uses_usb_with_or_without_pcie_networking(self):
        omit = {"offline-legacy-pm=1", "offline-legacy-validate=1", "acm_fastsim=1",
                "kernel_stack_pages=2", "-enable_kprintf_spam"}
        base = self.manifest["boot_args"].replace("vmm-hide=WindowServer", "vmm-hide=WindowServer,bluetoothd")
        base = [word for word in base.split() if word not in omit]
        options = dict(usb_host=True, gpu_mode=4, dpu_mode=3, video=True, auto=True)
        for network in ((), policy.NETWORK_ARGS):
            words = [*base, *network, *policy.BLUETOOTH_ARGS, "q8b-disk=auto"]
            args = " ".join(words)
            policy.validate_boot_args(args, **options)
            for radio in (False, True):
                copy = bench.commissioning_args(args, nvme=False, radio=radio)
                for word in policy.BLUETOOTH_ARGS:
                    self.assertEqual(copy.split().count(word.encode()), 1)
            for missing in ("q8b-usb=1", "no-lc=1", "vmm-hide=WindowServer,bluetoothd"):
                with self.subTest(missing=missing), self.assertRaises(SystemExit):
                    policy.validate_boot_args(args.replace(missing, ""), **options)

    def test_auto_diagnostic_and_audio_budgets_follow_the_nvme_handoff(self):
        base = self.manifest["boot_args"] + " q8b-disk=auto"
        login = dict(nvme=True, radio=True, login_log=True)
        for options in (dict(nvme=False), dict(nvme=True), dict(nvme=True, radio=True), login, dict(login, audio=True)):
            with self.subTest(options=options):
                args = bench.commissioning_args(base, **options).removesuffix(b"\n")
                selectors = [w for w in args.split() if w.partition(b"=")[0] in (b"q8b-disk", b"q8b-nvme", b"q8b-nsid")]
                self.assertEqual(selectors, [b"q8b-disk=auto"])
                self.assertEqual(b"q8b-audio=1" in args.split(), options.get("audio", False))
                nvme = args.replace(b"q8b-disk=auto", b"q8b-nvme=1")
                self.assertLessEqual(len(nvme + policy.NVME_SUFFIX + b"\0"), 1024)
                if options["nvme"]:
                    explicit = bench.commissioning_args(base.replace("q8b-disk=auto", "q8b-nvme=1"), **options)
                    self.assertEqual(nvme + b"\n", explicit)
        traced = bench.commissioning_args(base, **login).rstrip()
        self.assertEqual(len(traced.replace(b"q8b-disk=auto", b"q8b-nvme=1") + policy.NVME_SUFFIX + b"\0"), 1024)
        with self.assertRaisesRegex(ValueError, "NSID"):
            bench.commissioning_args(base.replace(" q8b-disk=auto", "  q8b-disk=auto"), **login)

    def test_nvme_commissioning_preserves_verified_release_and_ufs_output(self):
        self.stage_with_nvme()
        meta = self.build_native_image(nvme=True)
        kernel = self.payload["kernel.macho"] + b"q8b-commission\0QBH1 attempt= RESTART ERR"
        self.commissioning_kernel(kernel)
        bench.OUTPUT.write_bytes(b"existing UFS image")
        output = bench.OUT / "nvme-esp.img"
        receipt = self.image.with_suffix(".json")
        before = receipt.read_bytes()
        bench.build(self.image.parent, nvme=True)
        self.assertEqual(esp.sha256_file(self.image), meta["sha256"])
        self.assertEqual(receipt.read_bytes(), before)
        self.assertEqual(bench.OUTPUT.read_bytes(), b"existing UFS image")
        expected = self.payload["BOOT_ARGS.TXT"].rstrip() + b" q8b-nvme=1 q8b-commission=1 log-sys=1\n"
        expected = expected.replace(b" offline-legacy-validate=1 ", b" ")
        self.assertEqual(esp.read_adreno_esp(output, usb_fastboot=True),
                         {**self.payload, "kernel.macho": kernel, "BOOT_ARGS.TXT": expected})
        for name in ("NVME-LICENSE.TXT", "Q8BStart.efi", "usb.cpio.gz"):
            source, copy = (esp.run_mtools(["mcopy", "-i", str(path), f"::/EFI/Q8B/{name}", "-"], binary=True)
                            for path in (self.image, output))
            self.assertEqual(source, copy, name)
        previous = esp.sha256_file(output)
        graphics = meta["native_graphics"].copy()
        graphics["boot_args"] = graphics["boot_args"].replace("q8v=1", "q8v=0")
        receipt.write_text(json.dumps(dict(meta, native_graphics=graphics)))
        with self.assertRaisesRegex(SystemExit, "metadata"):
            bench.build(self.image.parent, nvme=True)
        receipt.write_text(json.dumps(dict(meta, sha256="0" * 64)))
        with self.assertRaisesRegex(ValueError, "发布镜像"):
            bench.build(self.image.parent, nvme=True)
        receipt.write_bytes(before)
        self.commissioning_kernel(kernel.replace(b"q8b-nsid", b"missing"))
        with self.assertRaisesRegex(ValueError, "NVMe 或 PCIe"):
            bench.build(self.image.parent, nvme=True)
        self.assertEqual(esp.sha256_file(output), previous)

    def test_radio_keeps_display_probe_and_ethernet(self):
        base = "q8b-nvme=1 offline-legacy-register=1 vmm-hide=WindowServer vsync=60"
        traced = bench.commissioning_args(base, nvme=True, radio=True, login_log=True)
        self.assertEqual(traced.split().count(b"login-log=1"), 1)
        with self.assertRaises(ValueError):
            bench.commissioning_args(base, nvme=True, login_log=True)
        with self.assertRaises(ValueError):
            bench.commissioning_args(base + " login-log=1", nvme=True, radio=True)
        for suffix in ("", " q8b-lan=1"):
            args = bench.commissioning_args(base + suffix, nvme=True, radio=True)
            self.assertNotIn(b"login-log=", args)
            for option in (b"offline-legacy-register=1", b"q8b-lan=1", b"q8b-radio=1"):
                self.assertEqual(args.split().count(option), 1)
        for conflict in (" q8b-lan=0", " q8b-lan=1 q8b-lan=1", " offline-legacy-register=0"):
            with self.assertRaisesRegex(ValueError, "冲突或重复"):
                bench.commissioning_args(base + conflict, nvme=True, radio=True)

    def test_audio_requires_nvme_radio_login_and_fits_the_firmware_suffix(self):
        base = self.payload["BOOT_ARGS.TXT"].decode().rstrip() + " q8b-nvme=1"
        for nvme, radio, login in product((False, True), repeat=3):
            if nvme and radio and login:
                continue
            with self.subTest(nvme=nvme, radio=radio, login=login), self.assertRaisesRegex(ValueError, "--audio"):
                bench.build(self.image.parent, nvme=nvme, radio=radio, login_log=login, audio=True)
        profile = dict(nvme=True, radio=True, login_log=True)
        login = bench.commissioning_args(base, **profile)
        audio = bench.commissioning_args(base, audio=True, **profile)
        self.assertEqual(audio, login.rstrip().replace(b" kernel_stack_pages=2 ", b" ") + b" q8b-audio=1\n")
        for token in b"offline-legacy-register=1 q8b-lan=1 q8b-radio=1 q8v=1 timebase-hz=24000000 login-log=1".split():
            self.assertEqual(audio.split().count(token), 1)
        for selector in ("q8b-audio", "q8b-audio=0", "q8b-audio=1"):
            with self.assertRaisesRegex(ValueError, "q8b-audio"):
                bench.commissioning_args(base + " " + selector, **profile)
        padding = " " + "x" * (1022 - len(bench.NVME_SUFFIX) - len(audio.rstrip()))
        limit = bench.commissioning_args(base + padding, audio=True, **profile)
        self.assertEqual(len(limit.rstrip() + bench.NVME_SUFFIX + b"\0"), 1024)
        with self.assertRaisesRegex(ValueError, "NSID"):
            bench.commissioning_args(base + padding + "x", audio=True, **profile)

    def test_audio_rejects_a_stale_kernel_before_replacing_the_image(self):
        args = self.payload["BOOT_ARGS.TXT"].decode().rstrip() + " q8b-nvme=1"
        receipt = dict(sha256="unused", native_graphics=dict(boot_args=args))
        kernel = (self.payload["kernel.macho"] + b"q8b-commission\0q8b-boot\0QBH1 attempt= RESTART ERR "
                  + b" ".join(bench.NVME_MARKERS))
        for suffix, missing in ((b" Q8B-HDMI-AUDIO-10\0 kernel_stack_pages=2\0", "Q8B-HDMI-AUDIO-1"),
                                (b" Q8B-HDMI-AUDIO-1\0", "kernel_stack_pages=2")):
            with self.subTest(missing=missing), patch.object(bench, "boot_image_receipt", return_value=receipt):
                self.commissioning_kernel(kernel + suffix)
                image = bench.OUT / "nvme-audio-esp.img"
                image.write_bytes(b"previous")
                with self.assertRaisesRegex(ValueError, missing):
                    bench.build(self.image.parent, nvme=True, radio=True, login_log=True, audio=True)
                self.assertEqual(image.read_bytes(), b"previous")

    def test_nvme_commissioning_reserves_clock_namespace_attempt_and_nul(self):
        base = "q8b-nvme=1 offline-legacy-validate=1 ".ljust(943, "a")
        args = bench.commissioning_args(base, nvme=True)
        self.assertTrue(args.endswith(b" q8b-commission=1 log-sys=1\n"))
        self.assertNotIn(b"offline-legacy-validate=", args)
        self.assertEqual(len(bench.NVME_SUFFIX), 75)
        extra = "x" * (1023 - len(bench.NVME_SUFFIX) - len(args.rstrip()))
        limit = bench.commissioning_args(base + extra, nvme=True)
        self.assertEqual(len(limit.rstrip()), 948)
        self.assertEqual(len(limit.rstrip() + bench.NVME_SUFFIX + b"\0"), 1024)
        with self.assertRaisesRegex(ValueError, "NSID"):
            bench.commissioning_args(base + extra + "x", nvme=True)
        with self.assertRaisesRegex(ValueError, "log-sys"):
            bench.commissioning_args("q8b-nvme=1 log-sys=0", nvme=True)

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
