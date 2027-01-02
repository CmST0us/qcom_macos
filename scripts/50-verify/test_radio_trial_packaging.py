"""Exercise M6 radio selection, packaging and replay with an offline M4 RAM trial."""
from contextlib import nullcontext, redirect_stderr, redirect_stdout
import hashlib
from io import StringIO
from itertools import product
import json
import os
from pathlib import Path
import plistlib
import runpy
import shlex
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
SCRIPT_DIRS = [str(ROOT / "scripts/lib"), str(Path(__file__).resolve().parent)]
with patch.object(sys, "path", [*SCRIPT_DIRS, *sys.path]):
    import test_ram_trial_binding as ram
    import test_mt7925_radio_verify as replay
    from test_bench_trial_cycle import CYCLE
    from test_apfs_seed_layout import UUID_DATA, fixture, packed
    from test_resident_package_policy import (VBLANK_HELPER, VIDEO_MARKERS, addon_fixture, diagnostic_fixture, hardware_fixture,
                                    adreno_adt, assert_stage_preserved, signed_fixture, trust_fixture)
    import oneshot_bundle
    import resident_package_policy as runtime
    import mt7925_radio_verify
    import stage_payload
    from activation_diagnostics import handoff_arguments

JOB = "Library/LaunchDaemons/org.unixnu.QcomMacos.radio.plist"
PROGRAM = "Library/PrivilegedHelperTools/QcomMacosRadio"
MODES = tuple(product(("probe", "usb", "load", "auto", "h4"), (False, True)))
KERNEL = (str(UUID_DATA).upper().encode() + b" writable RAM Data online process worker stacks="
          b" q8b-login-trace kernel_stack_pages=2\0 [q8b-gop] NativeLegacyDisplay [q8b-uart] aks-keybag"
          b" [Q8B] loginlog status= [q8b-seed] identity= [q8b-usb] [q8b-gpu] drained=%u/%u errors=%u"
          b" [q8b-dpu] mode=2 rc=%d restore=%x/%x shot=%u [q8b-vb] [Q8B] extended RAM trace period="
          b" shotstat=%u/%u/%u/%u/%u/%u/%u createerr=%u acctdone=%u acctstatus=%u"
          b" net=%u ntx=%u nrx=%u nerr=%u [q8b-radio] stage= [q8b-mtmcu] MT7925-PCIe q8b_radio_note q8b_bt_handoff"
          b" WIFI_MT7925_PATCH_MCU_1_1_hdr.bin WIFI_RAM_CODE_MT7925_1_1.bin QcomMacosWifiInterface"
          b" cu.BLTH\0q8b-bth4\0[q8b-blth] register= q8b_bt_h4_ready no-lc\0 [q8b-bt] match=external [q8b-lan] bridge=")
KERNEL_4K60 = KERNEL + VIDEO_MARKERS + b" [q8b-vpu] rate=%u"
KERNEL_HDR10 = KERNEL_4K60 + b" enc p010 stride=%u"
HELPER_4K60 = b"--4k60\0"
HELPER_HDR10 = HELPER_4K60 + b"--hdr10\0"


def entitled_fixture(label, entitlements, *, dylib=None, payload=b""):
    load = b""
    ncmds = 1
    if dylib:
        path = dylib + b"\0"
        path += bytes(-len(path) % 8)
        load = struct.pack("<6I", 12, 24 + len(path), 24, 0, 0, 0) + path
        ncmds = 2
    header = struct.pack("<8I", 0xFEEDFACF, 0x100000C, 0x81000002, 2, ncmds, len(load) + 16, 0, 0)
    limit = len(header) + len(load) + 16 + len(payload)
    xml = plistlib.dumps(entitlements)
    der = b"\x70\x05\x02\x01\x01\xb0\x00"
    xml = struct.pack(">II", 0xFADE7171, len(xml) + 8) + xml
    der = struct.pack(">II", 0xFADE7172, len(der) + 8) + der
    special = hashlib.sha256(der).digest() + bytes(32) + hashlib.sha256(xml).digest() + bytes(4 * 32)
    identifier = label.encode() + b"\0"
    hashes = 44 + len(identifier) + len(special)
    primary = 12 + 3 * 8
    xml_offset = primary + hashes + 32
    der_offset = xml_offset + len(xml)
    size = der_offset + len(der)
    code = header + load + struct.pack("<4I", 0x1D, 16, limit, size) + payload
    directory = struct.pack(">9I4BI", 0xFADE0C02, hashes + 32, 0x20001, 2, hashes, 44,
                            7, 1, limit, 32, 2, 0, 14, 0)
    directory += identifier + special + hashlib.sha256(code).digest()
    index = struct.pack(">9I", 0xFADE0CC0, size, 3, 0, primary, 5, xml_offset, 7, der_offset)
    record = struct.pack("<20sI", hashlib.sha256(directory).digest()[:20], 2)
    return code + index + directory + xml + der, record


class RadioTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.enterClassContext(patch.object(sys, "path", [*SCRIPT_DIRS, *sys.path]))
        cls.profile = subprocess.check_output(
            ["bash", "-c", "source ./scripts/lib/common.sh\nboot_args_for_profile data-resume"],
            cwd=ROOT, text=True).strip()
        cls.auth, cls.auth_cache = hardware_fixture(
            4, mount_payload=VBLANK_HELPER + b"WindowServer,bluetoothd\0--preload\0--relay\0")
        cls.files, cls.cache = cls.radio_fixture(b"[q8b-lan] port=")
        cls.h4_files, cls.h4_cache = cls.radio_h4_fixture(cls.files, cls.cache)

    @classmethod
    def radio_fixture(cls, marker, *, resident=False):
        helper, cache = diagnostic_fixture("org.unixnu.QcomMacos.radio", PROGRAM, login=False,
                                           payload=b"--preload\0/dev/q8b-bth4\0system=auto\0--relay\0" + marker)
        # Append just the signed radio helper to the sorted fifth trust module.
        files, base = cls.auth, cls.auth_cache
        if resident:
            files, base = hardware_fixture(4, resident=True,
                                           mount_payload=VBLANK_HELPER + b"WindowServer,bluetoothd\0--relay\0")
        fifth, = struct.unpack_from("<I", base, 20)
        records = [record for record, in struct.iter_unpack("24s", base[fifth + 24:])]
        records.append(cache[-24:])
        trust = base[:fifth + 20] + struct.pack("<I", len(records)) + b"".join(sorted(records))
        return {**files, **helper}, trust

    @classmethod
    def radio_h4_fixture(cls, base_files, base_cache, *extra_records):
        type0, type0_rec = signed_fixture("org.unixnu.bluetooth.Type0", filetype=6)
        bluetool, tool_rec = entitled_fixture(
            "org.unixnu.QcomMacos.BlueTool", {"com.apple.private.security.no-container": True},
            payload=b"kern.q8b_bt_h4_ready\0")
        daemon, daemon_rec = entitled_fixture(
            "com.apple.bluetoothd", {"com.apple.private.bluetooth": True},
            dylib=runtime.RADIO_H4_DYLIB)
        fifth, = struct.unpack_from("<I", base_cache, 20)
        records = [record for record, in struct.iter_unpack("24s", base_cache[fifth + 24:])]
        records.extend((type0_rec, tool_rec, daemon_rec, *extra_records))
        trust = base_cache[:fifth + 20] + struct.pack("<I", len(records)) + b"".join(sorted(records))
        extra = {
            "lib/QcaBTType0.dylib": (0o755, type0),
            "sbin/BlueTool": (0o755, bluetool),
            "sbin/bluetoothd": (0o755, daemon),
        }
        return {**base_files, **extra}, trust

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.stage = self.root / "stage"
        self.out = self.root / "out"
        self.seed = self.root / "lab.dbr"
        self.seed.write_bytes(packed(fixture(10)))
        (self.root / "store").write_bytes(packed(fixture()))
        (self.root / "policy").write_bytes(b"policy")
        self.enterContext(redirect_stdout(StringIO()))
        self.enterContext(patch.dict(CYCLE["main"].__globals__, ROOT=self.root, TRIAL=self.root / "trial",
                                     CAPTURES=self.root / "captures"))

    def stage_runtime(self, variant="radio", *, kernel=KERNEL, extra="", video_job=None, video_marker=b""):
        native = self.root / "build/adreno/native-runtime"
        directory = native / variant
        directory.mkdir(parents=True, exist_ok=True)
        variant = variant.removesuffix("-hdr10").removesuffix("-4k60")
        files, cache = {"radio": (self.files, self.cache),
                        "radio-h4": (self.h4_files, self.h4_cache),
                        "auth": (self.auth, self.auth_cache)}[variant.removeprefix("video-") if variant != "video" else "auth"]
        if variant.startswith("video"):
            video, module = diagnostic_fixture(runtime.VIDEO_JOB, runtime.VIDEO_PROGRAM, login=False,
                payload=b"kern.q8b_video_note\0--resume\0_VTCompressionSessionCreate\0_VTDecompressionSessionCreate\0"
                        b"RequireHardwareAcceleratedVideoEncoder\0RequireHardwareAcceleratedVideoDecoder\0" + video_marker)
            if video_job is not None:
                video[f"Library/LaunchDaemons/{runtime.VIDEO_JOB}.plist"] = (0o644, video_job)
            files = {**files, **video}
            fifth, = struct.unpack_from("<I", cache, 20)
            records = [record for record, in struct.iter_unpack("24s", cache[fifth + 24:])]
            records.append(module[-24:])
            cache = cache[:fifth + 20] + struct.pack("<I", len(records)) + b"".join(sorted(records))
        addon_fixture(directory / "kernel.macho.gpuaddon", files, renderer=False)
        (directory / "kernel.macho.trustcache").write_bytes(cache)
        (directory / "original.trustcache").write_bytes(trust_fixture([1, 1, 1]))
        (self.root / "kernel").write_bytes(kernel)
        argv = ["stage_payload.py", "--profile", "data-resume", "--boot-mode", "oneshot", "--trial-auth",
                "--memory-mib", "12256", "--boot-args", self.profile + extra, "--kernel", str(self.root / "kernel"),
                "--vroot", str(self.root / "policy"), "--data-ramdisk", str(self.root / "store"),
                "--mount-runtime", str(directory), "--unixnu-out", str(native.parent / "unixnu"),
                "--out-dir", str(self.stage)]
        board = {"payload": {"adt": {"owned_memory_excluded_ranges": 64, "packed_data_ramdisk": True}}}
        adt = adreno_adt(**dict(stage_payload.devicetree.empty_nvram_proxy()))
        adt = adt[:4] + struct.pack("<I", 2) + adt[8:] + stage_payload.devicetree.node("arm-io")
        with (patch.object(stage_payload, "REPO_ROOT", self.root),
              patch.object(stage_payload.config, "Context", return_value=Mock(board=board)),
              patch.object(stage_payload.devicetree, "compile_hardware", return_value=b"dtb"),
              patch.object(stage_payload.devicetree, "generate", return_value=adt),
              patch.object(sys, "argv", argv)):
            self.assertEqual(stage_payload.main(), 0)
        return json.loads((self.stage / "manifest.json").read_bytes())

    def pack(self, **changes):
        baseline = Mock()
        baseline.stat.return_value.st_size = 142950400
        baseline.read_bytes.return_value = bytes(4096)
        options = dict(display=True, session="setup", uart=True, trace="auth", gpu=4, usb=True, delta_base=baseline)
        with patch.object(oneshot_bundle, "compress", return_value=b"fixture"):
            oneshot_bundle.pack(self.stage, self.out, 1440, **dict(options, **changes))
        return json.loads((self.out / "trial.json").read_bytes())

    def test_video_requires_both_hardware_directions_and_fits_the_largest_radio_trial(self):
        with self.assertRaisesRegex(SystemExit, "video-kernel"):
            self.stage_runtime("video", kernel=KERNEL + VIDEO_MARKERS[:-1])
        for variant, bt, wlan, lan in (("video", "probe", False, False),
                                       ("video-radio", "probe", True, True),
                                       ("video-radio-h4", "h4", True, True)):
            self.stage_runtime(variant, kernel=KERNEL + VIDEO_MARKERS)
            trial = self.pack(dpu=3, ram_seed=self.seed, bt=bt, wlan=wlan, lan=lan)
            self.assertTrue(runtime.video_trial(trial))
            self.assertEqual(trial["video_height"], 1080)
            self.assertIs(trial["video_resume"], True)
            self.assertNotIn("video_frames", trial)
            self.assertNotIn("video_fps", trial)
            self.assertNotIn("video_hdr10", trial)
            legacy = dict(trial)
            del legacy["video_resume"], legacy["video_height"]
            self.assertTrue(runtime.video_trial(legacy))
            self.assertFalse(runtime.video_hdr10_profile(legacy))
            self.assertIs(runtime.radio_trial(trial), wlan)
            self.assertLessEqual(len(trial["boot_args"]), 990)
            with self.assertRaises(ValueError):
                runtime.video_trial(dict(trial, video_test=False))

    def video_jobs(self):
        package = runpy.run_path(str(ROOT / "scripts/30-storage/build-graphics-runtime.py"))["package"]
        native = self.root / "NativeAdrenoMetal.bundle"
        native.mkdir()
        dest = self.root / "build/adreno/native-runtime"
        jobs = {}
        hashes = {}

        def record(work, out, records, graphics, *, extra_dirs=()):
            plist = work / "jobs" / f"{runtime.VIDEO_JOB}.plist"
            if out == dest:
                self.assertFalse(plist.exists())
                return
            jobs[out.name] = plist.read_bytes()
            hashes[out.name] = tuple(records)

        radio = Mock(return_value="radio")
        h4 = Mock(return_value=([], ["h4"]))
        with patch.dict(package.__globals__, NATIVE=native, GPU_OUTPUT={4: dest}, run=Mock(), sign=Mock(),
                        cdhash=lambda path: path.name, write_runtime=record, radio_service=radio, radio_h4_userland=h4):
            package(self.root / "work", False, 4, video=True, radio=True)
        radio.assert_called_once()
        h4.assert_called_once()
        self.assertEqual(len(jobs), 9)
        return jobs, hashes

    def test_video_runtime_publishes_all_ram_variants(self):
        jobs, hashes = self.video_jobs()
        for name, bt, wired in (("video", "probe", False), ("video-radio", "probe", True),
                                ("video-radio-h4", "h4", True)):
            boot_args = []
            for suffix, modes in (("", ["--1080p"]), ("-4k60", ["--4k60"]),
                                  ("-4k60-hdr10", ["--4k60", "--hdr10"])):
                variant = name + suffix
                with self.subTest(variant=variant):
                    hdr10 = "--hdr10" in modes
                    self.assertEqual(hashes[name], hashes[variant])
                    job = jobs[variant]
                    self.assertEqual(plistlib.loads(job)["ProgramArguments"],
                                     ["/" + runtime.VIDEO_PROGRAM, *modes, "--resume"])
                    meta = self.stage_runtime(variant, kernel=KERNEL_HDR10, video_job=job, video_marker=HELPER_HDR10)
                    trial = self.pack(dpu=3, ram_seed=self.seed, bt=bt, wlan=wired, lan=wired)
                    self.assertTrue(runtime.video_trial(trial, expect_4k60=bool(suffix), expect_hdr10=hdr10))
                    for record in (meta, trial):
                        self.assertIs(runtime.video_hdr10_profile(record), hdr10)
                        self.assertIs(runtime.video_4k60_profile(record), bool(suffix))
                        if hdr10:
                            self.assertIs(record["video_hdr10"], True)
                        else:
                            self.assertNotIn("video_hdr10", record)
                    self.assertIs(runtime.radio_trial(trial), wired)
                    self.assertEqual(trial["boot_args"].split().count("q8v=1"), 1)
                    boot_args.append(trial["boot_args"].replace(trial["tag"], ""))
                    if suffix:
                        self.assertEqual((trial["video_height"], trial["video_frames"], trial["video_fps"]),
                                         (2160, 600, 60))
                        self.assertIs(trial["video_resume"], True)
            self.assertEqual(len(set(boot_args)), 1)

    def test_video_4k60_accepts_original_kernel_and_helper_and_checks_staged_job(self):
        jobs, _ = self.video_jobs()
        with self.assertRaisesRegex(SystemExit, "rate="):
            self.stage_runtime("video-4k60", kernel=KERNEL + VIDEO_MARKERS, video_job=jobs["video-4k60"],
                               video_marker=HELPER_4K60)
        with self.assertRaisesRegex(SystemExit, "signed video helper"):
            self.stage_runtime("video-4k60", kernel=KERNEL_4K60, video_job=jobs["video-4k60"])
        with self.assertRaisesRegex(SystemExit, "launchd"):
            self.stage_runtime("video-4k60", kernel=KERNEL_4K60, video_job=jobs["video"], video_marker=HELPER_4K60)
        meta = self.stage_runtime("video-4k60", kernel=KERNEL_4K60, video_job=jobs["video-4k60"],
                                  video_marker=HELPER_4K60)
        self.assertNotIn("video_hdr10", self.pack())
        (self.stage / "manifest.json").write_text(json.dumps(dict(meta, video_frames=599)))
        with self.assertRaisesRegex(SystemExit, "VIDEO_4K60"):
            self.pack()
        for key in ("video_height", "video_frames", "video_fps", "video_resume"):
            del meta[key]
        (self.stage / "manifest.json").write_text(json.dumps(meta))
        with self.assertRaisesRegex(SystemExit, "launchd"):
            self.pack()

    def test_video_hdr10_requires_exact_4k60_profile(self):
        for meta in ({}, {"video_test": True}, runtime.VIDEO_1080P, runtime.VIDEO_4K60):
            self.assertFalse(runtime.video_hdr10_profile(meta))
        for meta in ({"video_hdr10": True}, dict(runtime.VIDEO_1080P, video_hdr10=True),
                     dict(runtime.VIDEO_HDR10, video_test=False), dict(runtime.VIDEO_HDR10, video_frames=599),
                     dict(runtime.VIDEO_HDR10, video_fps=60.0), dict(runtime.VIDEO_HDR10, video_resume=1)):
            with self.subTest(meta=meta), self.assertRaises(ValueError):
                runtime.video_hdr10_profile(meta)
        for value in (False, None, 0, 1, "1"):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "VIDEO_HDR10"):
                runtime.video_hdr10_profile(dict(runtime.VIDEO_4K60, video_hdr10=value))

    def test_video_hdr10_rechecks_kernel_helper_and_manifest_before_publication(self):
        jobs, _ = self.video_jobs()
        name = "video-4k60-hdr10"
        options = dict(kernel=KERNEL_HDR10, video_job=jobs[name], video_marker=HELPER_HDR10)
        for change, error in ((dict(kernel=KERNEL_4K60 + b" enc p010x"), "enc p010"),
                              (dict(video_marker=HELPER_4K60), "--hdr10"),
                              (dict(video_marker=b"--hdr10\0"), "--4k60"),
                              (dict(video_job=jobs["video-4k60"]), "launchd")):
            with self.subTest(error=error), self.assertRaisesRegex(SystemExit, error):
                self.stage_runtime(name, **dict(options, **change))
            self.assertFalse((self.stage / "manifest.json").exists())
        with self.assertRaisesRegex(SystemExit, "launchd"):
            self.stage_runtime("video-4k60", **options)
        meta = self.stage_runtime(name, **options)
        self.assertIs(self.pack()["video_hdr10"], True)
        manifest = self.stage / "manifest.json"
        for change in (dict(video_hdr10=1), dict(video_hdr10=False), dict(video_fps=30)):
            manifest.write_text(json.dumps(dict(meta, **change)))
            with self.subTest(change=change), self.assertRaisesRegex(SystemExit, "VIDEO_4K60|VIDEO_HDR10"):
                self.pack()
            self.assertFalse((self.out / "trial.json").exists())
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())
        stripped = meta.copy()
        del stripped["video_hdr10"]
        manifest.write_text(json.dumps(stripped))
        with self.assertRaisesRegex(SystemExit, "launchd"):
            self.pack()
        (self.stage / "kernel.macho").write_bytes(KERNEL_4K60)
        meta["files"]["kernel.macho"].update(sha256=hashlib.sha256(KERNEL_4K60).hexdigest(), bytes=len(KERNEL_4K60))
        manifest.write_text(json.dumps(meta))
        with self.assertRaisesRegex(SystemExit, "enc p010"):
            self.pack()

    def test_radio_and_auth_use_distinct_network_paths_and_fit_the_efi_budget(self):
        seeds = ((None, False), (self.seed, True), (self.seed, False))
        for variant in ("radio", "radio-h4", "auth"):
            manifest = self.stage_runtime(variant)
            enabled = variant in ("radio", "radio-h4")
            h4_variant = variant == "radio-h4"
            modes = (tuple(m for m in MODES if m[0] == "h4") if h4_variant
                     else tuple(m for m in MODES if m[0] != "h4") if enabled
                     else (("probe", False),))
            lan_modes = (False, True) if enabled else (False,)
            for (bt, wlan), lan, dpu, (seed, fresh) in product(modes, lan_modes, range(4), seeds):
                with self.subTest(variant=variant, bt=bt, wlan=wlan, lan=lan, dpu=dpu, seed=bool(seed), fresh=fresh):
                    trial = self.pack(dpu=dpu, ram_seed=seed, first_install=fresh, bt=bt, wlan=wlan, lan=lan)
                    for record in (manifest, trial):
                        self.assertIs(record.get("radio_test", False), enabled)
                        self.assertIs(record.get("radio_h4_userland", False), h4_variant)
                        self.assertNotIn("motion_test", record)
                    self.assertIs(runtime.radio_trial(trial), enabled)
                    self.assertIs(trial["uart_ethernet"], not enabled)
                    self.assertEqual(trial["addon_files"], 17 if h4_variant else 14 if enabled else 12)
                    self.assertEqual(trial["addon_sha256"], manifest["files"]["kernel.macho.gpuaddon"]["sha256"])
                    flags = dict(radio_test=True, radio_stop_report=True) if enabled else {}
                    if lan:
                        flags["radio_lan"] = True
                    clients = ["WindowServer"] if dpu else []
                    if bt != "probe":
                        flags.update(radio_hardware=True, radio_bt_transport="h4" if bt == "h4" else "usb")
                        clients.append("bluetoothd")
                    if bt in ("load", "auto"):
                        flags["radio_wmt_only"] = True
                        flags["radio_preload"] = True
                    if bt == "auto":
                        flags["radio_bt_auto"] = True
                    if bt == "h4":
                        flags["radio_h4_reopen"] = True
                        flags["radio_h4_relay"] = True
                        flags["radio_h4_userland"] = True
                    if wlan:
                        flags["radio_wlan"] = True
                        flags["radio_p2p"] = True
                    self.assertEqual({k: v for k, v in trial.items() if k.startswith("radio_")}, flags)
                    words = trial["boot_args"].split()
                    self.assertEqual([w for w in words if w.startswith("vmm-hide=")],
                                     ["vmm-hide=" + ",".join(clients)] if clients else [])
                    self.assertEqual(words.count("bt-transport-override=0"), int(bt in ("usb", "load")))
                    self.assertEqual(words.count("bt-transport-override=1"), int(bt == "h4"))
                    self.assertEqual(words.count("q8b-wmt=1"), int(bt in ("load", "auto")))
                    self.assertEqual(words.count("no-lc=1"), int(bt == "h4"))
                    self.assertEqual(words.count("q8b-wlan=1"), int(wlan))
                    self.assertEqual(words.count("awdl=1"), int(wlan))
                    self.assertEqual(words.count("q8b-radio=1"), int(enabled))
                    self.assertEqual(words.count("q8b-lan=1"), int(lan))
                    self.assertEqual(words.count("vc-text=0"), int(not lan))
                    self.assertNotIn("vc-text=1", words)
                    self.assertEqual(words.count("lab=1"), int(bool(seed) and not fresh))
                    for word in ("ethernet=1", "q8b-uart=1", "q8b-usb=1", "q8b-hid=1", "q8b-gpu=4",
                                 "q8b-ram=1", "data-persist=0", "q8b-login-trace=1", "autoreset=1440"):
                        self.assertEqual(words.count(word), 1)
                    self.assertLessEqual(len(trial["boot_args"].encode("ascii")), 990)
                    args = handoff_arguments(trial, ["Q8B RTC: utc=1800000000 counter=4294967295 zone=0"])
                    self.assertLess(len(args.encode("ascii")), 1024)

    def test_desktop_usb_wlan_at_the_efi_limit(self):
        options = dict(dpu=3, ram_seed=self.seed, bt="load", wlan=True, lan=True)
        self.stage_runtime()
        trial = self.pack(**options)
        size = len(trial["boot_args"].encode("ascii"))
        self.assertIn("lab=1", trial["boot_args"].split())
        self.assertIn("q8b-shot=1410", trial["boot_args"].split())
        self.assertLessEqual(size, 990)
        self.stage_runtime(extra=" " * (990 - size))
        self.assertEqual(len(self.pack(**options)["boot_args"].encode("ascii")), 990)
        self.stage_runtime(extra=" " * (991 - size))
        with self.assertRaisesRegex(SystemExit, "payload lengths"):
            self.pack(**options)
        self.assertFalse((self.out / "trial.json").exists())
        self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())

    def test_radio_requires_exact_root_job_program_and_trust(self):
        def validate(files, cache=self.cache, **changes):
            payload = addon_fixture(self.root / "addon", files, renderer=False)
            options = dict(gpu_mode=4, auth=True, radio=True)
            return runtime.validate_renderer(payload, cache, **dict(options, **changes))

        self.assertEqual(validate(self.files), 14)
        self.assertEqual(self.files.keys() - self.auth.keys(), {PROGRAM, JOB})
        for change in (dict(radio=False), dict(radio=1), dict(gpu_mode=3), dict(motion=True),
                       dict(auth=False, resident=True)):
            with self.subTest(change=change), self.assertRaises(SystemExit):
                validate(self.files, **change)
        for name in (JOB, PROGRAM, runtime.ACCOUNT_PROGRAM, runtime.LOGINLOG_PROGRAM):
            with self.subTest(missing=name), self.assertRaisesRegex(SystemExit, "addon entries"):
                validate({key: value for key, value in self.files.items() if key != name})
        with self.assertRaisesRegex(SystemExit, "addon entries"):
            validate({**self.files, "Library/firmware.bin": (0o644, b"extra")})
        job = plistlib.loads(self.files[JOB][1])
        for change in (dict(UserName="nobody"), dict(ProgramArguments=["/" + PROGRAM, "extra"]),
                       dict(ProgramArguments=[PROGRAM]), dict(KeepAlive=True), dict(LaunchOnlyOnce=False)):
            with self.subTest(change=change), self.assertRaisesRegex(SystemExit, "launchd job"):
                validate({**self.files, JOB: (0o644, plistlib.dumps(dict(job, **change)))})
        with self.assertRaisesRegex(SystemExit, "permissions"):
            validate({**self.files, PROGRAM: (0o644, self.files[PROGRAM][1])})
        with self.assertRaisesRegex(SystemExit, "trust module"):
            validate(self.files, self.auth_cache)
        binary, _ = signed_fixture(runtime.RADIO_JOB, payload=b"changed")
        with self.assertRaisesRegex(SystemExit, "trust module"):
            validate({**self.files, PROGRAM: (0o755, binary)})

    def test_only_usb_scanout_needs_the_combined_mount_helper(self):
        # Substitute the signed M5 mount helper and its matching fourth module.
        auth, cache = hardware_fixture(4, mount_payload=VBLANK_HELPER)
        fifth, = struct.unpack_from("<I", cache, 20)
        self.files = {**auth, JOB: self.files[JOB], PROGRAM: self.files[PROGRAM]}
        self.cache = cache[:fifth] + self.cache[fifth:]
        self.stage_runtime()
        self.pack(dpu=3)
        self.pack(dpu=0, bt="usb")
        with self.assertRaisesRegex(SystemExit, "WindowServer,bluetoothd"):
            self.pack(dpu=3, bt="usb")
        with self.assertRaisesRegex(SystemExit, "WMT preload"):
            self.pack(dpu=0, bt="load")

    def test_radio_nodes_match_service_selection(self):
        self.stage_runtime()
        adt = (self.stage / "kernel.macho.adt").read_bytes()
        original, _ = stage_payload.parse_adt_node(adt)
        for wlan, h4 in product((False, True), repeat=2):
            result = oneshot_bundle.radio_adt(adt, wlan=wlan, h4=h4)
            tree, end = stage_payload.parse_adt_node(result)
            self.assertEqual(end, len(result))
            self.assertEqual(tree[1][0], original[1][0])
            nodes = {p["name"]: p for p, _ in tree[1][1][1]}
            self.assertEqual(b"wlan\0" in nodes, wlan)
            self.assertEqual(b"bluetooth\0" in nodes, h4)
            if h4:
                self.assertEqual(nodes[b"bluetooth\0"]["transport-speed"], struct.pack("<I", 115200))
            if wlan or h4:
                with self.assertRaisesRegex(SystemExit, "conflicting"):
                    oneshot_bundle.radio_adt(result, wlan=wlan, h4=h4)
            else:
                self.assertEqual(result, adt)
        with self.assertRaisesRegex(SystemExit, "arm-io"):
            oneshot_bundle.radio_adt(adreno_adt(), wlan=False, h4=True)

    def test_external_usb_preference_is_scoped_to_an_empty_ram_bank(self):
        self.stage_runtime()
        source = (self.stage / "kernel.macho.adt").read_bytes()
        result = oneshot_bundle.radio_adt(source, wlan=False, h4=False, auto_usb=True)
        self.assertEqual(len(result), len(source))
        original, _ = stage_payload.parse_adt_node(source)
        updated, _ = stage_payload.parse_adt_node(result)
        props = updated[1][0][0]
        bank = props["nvram-proxy-data"]
        self.assertEqual(struct.unpack_from("<I", bank, 16)[0], zlib.adler32(bank[20:]))
        self.assertEqual(bank[48:2096].rstrip(b"\0").split(b"\0"), [
            b"bluetoothHostControllerSwitchBehavior=always",
            b"bluetoothInternalControllerInfo=\xff\x0e",
            b"bluetoothExternalDongleFailed=\xff\x01",
        ])
        old = original[1][0][0]["nvram-proxy-data"]
        self.assertEqual(bank[:16] + bank[20:48] + bank[2096:], old[:16] + old[20:48] + old[2096:])
        props["nvram-proxy-data"] = old
        self.assertEqual(original, updated)
        with self.assertRaisesRegex(SystemExit, "empty volatile"):
            oneshot_bundle.radio_adt(result, wlan=False, h4=False, auto_usb=True)
        with self.assertRaisesRegex(SystemExit, "conflicts"):
            oneshot_bundle.radio_adt(source, wlan=False, h4=True, auto_usb=True)

    def test_h4_requires_both_serial_endpoints(self):
        for marker in (b"cu.BLTH", b"q8b-bth4", b"[q8b-blth] register=", b"q8b_bt_h4_ready", b"no-lc\0"):
            with self.subTest(marker=marker):
                previous = self.stage_runtime("radio", kernel=KERNEL.replace(marker, b""))
                self.pack(bt="probe")
                with self.assertRaisesRegex(SystemExit, "cu.BLTH"):
                    self.stage_runtime("radio-h4", kernel=KERNEL.replace(marker, b""))
                assert_stage_preserved(self, self.stage, previous)
        self.stage_runtime("radio")
        with self.assertRaisesRegex(SystemExit, "radio-h4"):
            self.pack(bt="h4")
        self.stage_runtime("radio-h4")
        with self.assertRaisesRegex(SystemExit, "radio-h4"):
            self.pack(bt="probe")

    def test_resident_wired_service_requires_matching_signed_helper(self):
        options = dict(gpu_mode=4, resident=True, radio=True, bt="h4", lan=True, dpu_mode=3,
                       commissioning_lan=True)
        def payload(marker):
            files, trust = self.radio_h4_fixture(*self.radio_fixture(marker, resident=True))
            return addon_fixture(self.root / "addon", files, renderer=False), trust

        old, old_trust = payload(b"[q8b-lan] port=")
        current, trust = payload(b"[q8b-lan] port=%u service=")
        self.assertEqual(len(runtime.validate_sidecars(current, trust, **options)), 11)
        with self.assertRaisesRegex(SystemExit, "Ethernet service"):
            runtime.validate_sidecars(old, old_trust, **options)
        with self.assertRaisesRegex(SystemExit, "trust module"):
            runtime.validate_sidecars(current, old_trust, **options)
        with self.assertRaises(SystemExit):
            runtime.validate_sidecars(current, trust, gpu_mode=4, resident=True)

    @unittest.skipUnless(sys.platform == "darwin", "Requires CoreAudio SDK and codesign")
    def test_commissioning_audio_requires_signed_hal_and_manual_nvme_load(self):
        build = runpy.run_path(str(ROOT / "scripts/30-storage/build-graphics-runtime.py"))
        bundle, cdhash = build["audio_hal"](self.root)
        record = struct.pack("<20sI", bytes.fromhex(cdhash), 2)
        program = "Library/PrivilegedHelperTools/QcomMacosIO"
        load_hash = build["diagnostic_program"](self.root, runtime.NVME_LOAD_ID, program,
                                                "qcom_macos_nvme_load.c", standard="c11")
        load_record = struct.pack("<20sI", bytes.fromhex(load_hash), 2)
        tool = self.root / "helpers/QcomMacosIO"
        self.assertTrue(os.access(tool, os.X_OK))
        self.assertFalse((self.root / "jobs").exists())
        self.assertFalse((self.root / "agents").exists())
        radio, base = self.radio_fixture(b"[q8b-lan] port=%u service=", resident=True)
        login, log_trust = diagnostic_fixture(runtime.LOGINLOG_JOB, runtime.LOGINLOG_PROGRAM,
                                              login=False, payload=b"login-log=1\0")
        files, trust = self.radio_h4_fixture({**radio, **login}, base, log_trust[-24:], record, load_record)
        files[program] = (0o755, tool.read_bytes())
        prefix = "Library/Audio/Plug-Ins/HAL/RadxaQ8BAudio.driver/Contents/"
        self.assertEqual(bundle.name, "RadxaQ8BAudio.driver")
        for path in (bundle / "Contents").rglob("*"):
            if path.is_file():
                name = prefix + path.relative_to(bundle / "Contents").as_posix()
                files[name] = (0o755 if os.access(path, os.X_OK) else 0o644, path.read_bytes())
        info = plistlib.loads(files[prefix + "Info.plist"][1])
        self.assertEqual(info["CFBundleIdentifier"], "org.unixnu.RadxaQ8B.audio")
        factory = "7D6CF329-46EA-4C19-92F7-A644F1925D2F"
        self.assertEqual(info["CFPlugInFactories"], {factory: "RadxaQ8BAudioFactory"})
        self.assertEqual(info["CFPlugInTypes"], {"443ABAB8-E7B3-491A-B985-BEB9187030DB": [factory]})
        self.assertEqual(info["AudioServerPlugIn_IOKitUserClients"], ["RadxaQ8BAudioUserClient"])
        options = dict(gpu_mode=4, resident=True, radio=True, bt="h4", lan=True, dpu_mode=3,
                       commissioning_lan=True, commissioning_login=True, commissioning_audio=True)
        addon = addon_fixture(self.root / "addon", files, renderer=False)
        self.assertEqual(len(runtime.validate_sidecars(addon, trust, **options)), 17)
        for flag in ("commissioning_audio", "commissioning_login", "commissioning_lan"):
            with self.subTest(flag=flag), self.assertRaises(SystemExit):
                runtime.validate_sidecars(addon, trust, **{**options, flag: False})
        for item in (record, load_record):
            with self.subTest(record=item), self.assertRaisesRegex(SystemExit, "trust module"):
                runtime.validate_sidecars(addon, trust.replace(item, item[:20] + bytes(4)), **options)
        _, binary = files[program]
        missing = files.copy()
        del missing[program]
        damaged = binary[:24] + bytes([binary[24] ^ 1]) + binary[25:]
        stale, _ = signed_fixture(runtime.NVME_LOAD_ID, payload=b"Q8B-NVME-LOAD-10\0")
        wrong_id, _ = signed_fixture(runtime.LOGINLOG_JOB, payload=b"Q8B-NVME-LOAD-1\0")
        entitled, _ = signed_fixture(runtime.NVME_LOAD_ID, payload=b"Q8B-NVME-LOAD-1\0", entitlement=5)
        for changed, error in (
            (missing, "payload"),
            ({**files, program: (0o700, binary)}, "permissions"),
            ({**files, program: (0o755, damaged)}, "page hash"),
            ({**files, program: (0o755, stale)}, "Q8B-NVME-LOAD-1"),
            ({**files, program: (0o755, wrong_id)}, "signing identifier"),
            ({**files, program: (0o755, entitled)}, "entitlements"),
            ({**files, "Library/LaunchDaemons/org.unixnu.QcomMacos.io.plist": (0o644, b"job")}, "payload"),
        ):
            with self.subTest(error=error), self.assertRaisesRegex(SystemExit, error):
                runtime.validate_sidecars(addon_fixture(self.root / "addon", changed, renderer=False), trust, **options)
        for name in ("Info.plist", "_CodeSignature/CodeResources", "MacOS/RadxaQ8BAudio"):
            mode, body = files[prefix + name]
            damaged = {**files, prefix + name: (mode, body + b"x")}
            with self.subTest(name=name), self.assertRaises(SystemExit):
                runtime.validate_sidecars(addon_fixture(self.root / "addon", damaged, renderer=False), trust, **options)

    @unittest.skipUnless(sys.platform == "darwin", "Requires CoreAudio SDK and codesign")
    def test_display_audio_is_a_signed_resident_service(self):
        build = runpy.run_path(str(ROOT / "scripts/30-storage/build-graphics-runtime.py"))
        bundle, digest = build["audio_hal"](self.root, resident=True)
        record = struct.pack("<20sI", bytes.fromhex(digest), 2)
        base, original = self.radio_fixture(b"", resident=True)
        files, trust = self.radio_h4_fixture(base, original, record)
        del files[JOB]
        for path in (bundle / "Contents").rglob("*"):
            if path.is_file():
                name = f"{runtime.AUDIO_BUNDLE}/{path.relative_to(bundle)}"
                files[name] = (0o755 if os.access(path, os.X_OK) else 0o644, path.read_bytes())
        addon = addon_fixture(self.root / "addon", files, renderer=False)
        options = dict(gpu_mode=4, resident=True, dpu_mode=3, bt="h4")
        self.assertEqual(runtime.validate_renderer(addon, trust, display_audio=True, **options), len(files))
        with self.assertRaisesRegex(SystemExit, "Unexpected display audio"):
            runtime.validate_renderer(addon, trust, **options)
        with self.assertRaisesRegex(SystemExit, "trust module"):
            runtime.validate_renderer(addon, trust.replace(record, record[:20] + bytes(4)), display_audio=True, **options)
        del files[runtime.AUDIO_PROGRAM.decode()]
        with self.assertRaisesRegex(SystemExit, "signed resident HAL"):
            runtime.validate_renderer(addon_fixture(self.root / "addon", files, renderer=False),
                                      trust, display_audio=True, **options)

    def test_resident_h4_runs_without_network_or_a_diagnostic_job(self):
        files, cache = self.radio_fixture(b"", resident=True)
        files, trust = self.radio_h4_fixture(files, cache)
        options = dict(gpu_mode=4, resident=True, dpu_mode=3, bt="h4")

        def validate(entries):
            addon = addon_fixture(self.root / "addon", entries, renderer=False)
            return runtime.validate_renderer(addon, trust, **options)

        with self.assertRaisesRegex(SystemExit, "addon entries"):
            validate(files)
        del files[JOB]
        for name, mode in runtime.DESKTOP_SCRIPTS.items():
            script = ROOT / "board/runtime/desktop" / Path(name.decode()).name
            files[name.decode()] = (mode, script.read_bytes())
        self.assertEqual(validate(files), runtime.resident_file_count(False, True))
        del files[PROGRAM]
        with self.assertRaisesRegex(SystemExit, "addon entries"):
            validate(files)

    def test_radio_h4_requires_signed_userland_and_union_mounts(self):
        def validate(files, cache=self.h4_cache, **changes):
            payload = addon_fixture(self.root / "addon", files, renderer=False)
            options = dict(gpu_mode=4, auth=True, radio=True, bt="h4")
            return runtime.validate_renderer(payload, cache, **dict(options, **changes))

        self.assertEqual(validate(self.h4_files), 17)
        self.assertEqual(self.h4_files.keys() - self.files.keys(),
                         {"lib/QcaBTType0.dylib", "sbin/BlueTool", "sbin/bluetoothd"})
        for name in ("lib/QcaBTType0.dylib", "sbin/BlueTool", "sbin/bluetoothd"):
            with self.subTest(missing=name), self.assertRaisesRegex(SystemExit, "addon entries"):
                validate({key: value for key, value in self.h4_files.items() if key != name})
            with self.subTest(mode=name), self.assertRaisesRegex(SystemExit, "permissions"):
                validate({**self.h4_files, name: (0o644, self.h4_files[name][1])})
        bad_tool, _ = entitled_fixture("org.unixnu.QcomMacos.BlueTool", {"com.apple.private.security.no-container": True},
                                       payload=b"missing")
        with self.assertRaisesRegex(SystemExit, "q8b_bt_h4_ready"):
            validate({**self.h4_files, "sbin/BlueTool": (0o755, bad_tool)})
        bad_daemon, _ = entitled_fixture("com.apple.bluetoothd", {"com.apple.private.bluetooth": True})
        with self.assertRaisesRegex(SystemExit, "library dependency"):
            validate({**self.h4_files, "sbin/bluetoothd": (0o755, bad_daemon)})
        self.stage_runtime("radio-h4")
        trial = self.pack(ram_seed=self.seed, bt="h4")
        trial["boot_args"] = trial["boot_args"].removesuffix(" autoreset=1440")
        slot = (ram.ram_slot(trial["ram_seed_identity"]) + "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n"
                "A files=17 wr=17 same=0 fail=0 err=0 mount=5/0\n")
        mounts = (b"owner Data: addon /private/var/ngpu/lib over /usr/lib: 0\n"
                  b"owner Data: addon /private/var/ngpu/sbin over /usr/sbin: 0\n")
        log = (b"owner Data: GPU addon 17 files, 17 written, 0 same, 0 failed (0); "
               b"GPUBundles stage 5, status 0, protected 41 (0)\n" + mounts + b"exec: pid 300 QcomMacosMetal\n")
        with patch.object(ram, "MESSAGES", ram.MESSAGES + log):
            errors, output = ram.verify_window(trial, slot, slot)
            self.assertEqual(errors, [])
            self.assertIn("17 项", output)
        with patch.object(ram, "MESSAGES", ram.MESSAGES + log.replace(mounts, b"")):
            with self.assertRaisesRegex(ValueError, "联合挂载"):
                ram.verify_window(trial, slot, slot)

    def test_wlan_requires_kernel_support_and_wireless_stage(self):
        self.stage_runtime(kernel=KERNEL.replace(b"QcomMacosWifiInterface", b""))
        for bt in ("probe", "usb"):
            self.pack(bt=bt)
            with self.subTest(bt=bt), self.assertRaisesRegex(SystemExit, "QcomMacosWifiInterface"):
                self.pack(bt=bt, wlan=True)
            self.assertFalse((self.out / "trial.json").exists())
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())
        self.stage_runtime("auth")
        for options in (dict(bt="usb"), dict(wlan=True), dict(lan=True)):
            with self.subTest(options=options), self.assertRaisesRegex(SystemExit, "RADIO_TRIAL"):
                self.pack(**options)

    def test_lan_requires_the_bridge_and_signed_port_helper_only_when_enabled(self):
        self.stage_runtime(kernel=KERNEL.replace(b"[q8b-lan] bridge=", b"[q8b-lan] port="))
        self.assertNotIn("radio_lan", self.pack())
        with self.assertRaisesRegex(SystemExit, r"\[q8b-lan\] bridge="):
            self.pack(lan=True)
        self.assertFalse((self.out / "trial.json").exists())
        self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())

        self.files, self.cache = self.radio_fixture(b"[q8b-lan] bridge=")
        self.h4_files, self.h4_cache = self.radio_h4_fixture(self.files, self.cache)
        self.stage_runtime()
        self.assertNotIn("q8b-lan=1", self.pack()["boot_args"].split())
        for bt in ("probe", "h4"):
            self.stage_runtime("radio-h4" if bt == "h4" else "radio")
            with self.subTest(bt=bt), self.assertRaisesRegex(SystemExit, r"\[q8b-lan\] port="):
                self.pack(bt=bt, lan=True)
            self.assertFalse((self.out / "trial.json").exists())
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())

    def test_bad_stage_or_pack_fails_before_publication(self):
        missing = KERNEL.replace(b"[q8b-radio]", b"")
        for change in (dict(kernel=missing), dict(extra=" q8b-radio=1"), dict(extra=" q8b-radio=0"),
                       dict(extra=" q8b-wlan=1"), dict(extra=" q8b-wlan=0"), dict(extra=" bt-transport-override=0"),
                       dict(extra=" q8b-lan=1"), dict(extra=" q8b-lan=0")):
            with self.subTest(change=change), self.assertRaises(SystemExit):
                self.stage_runtime(**change)
            self.assertFalse((self.stage / "manifest.json").exists())
        manifest = self.stage_runtime()
        self.pack()
        for change in (dict(gpu=3), dict(usb=False), dict(session="signin"), dict(session="persistent"),
                       dict(snapshot="save"), dict(snapshot="restore"), dict(trace="login"),
                       dict(uart=False), dict(display=False), dict(delta_base=None), dict(bt=""),
                       dict(bt="USB"), dict(wlan=1), dict(wlan="0"), dict(lan=1), dict(lan="0")):
            with self.subTest(change=change), self.assertRaises(SystemExit):
                self.pack(**change)
            self.assertFalse((self.out / "trial.json").exists())
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())
        for change in (dict(radio_test=False), dict(radio_test=1), dict(radio_test="1"),
                       dict(motion_test=True), dict(boot_mode="auto")):
            (self.stage / "manifest.json").write_text(json.dumps(dict(manifest, **change)))
            with self.subTest(change=change), self.assertRaises(SystemExit):
                self.pack(dpu=3, ram_seed=self.seed)
        (self.stage / "kernel.macho").write_bytes(missing)
        manifest["files"]["kernel.macho"]["sha256"] = hashlib.sha256(missing).hexdigest()
        (self.stage / "manifest.json").write_text(json.dumps(manifest))
        with self.assertRaisesRegex(SystemExit, r"\[q8b-radio\]"):
            self.pack()
        for extra in (" q8b-radio=1", " q8b-wlan=0", " q8b-wlan=1", " bt-transport-override=0",
                      " q8b-lan=0", " q8b-lan=1", " offline-legacy-validate=0", " data-fua=1"):
            manifest = self.stage_runtime()
            path = self.stage / "BOOT_ARGS.TXT"
            path.write_text(manifest["boot_args"] + extra)
            manifest["files"][path.name]["sha256"] = hashlib.sha256(path.read_bytes()).hexdigest()
            (self.stage / "manifest.json").write_text(json.dumps(manifest))
            with self.subTest(extra=extra), self.assertRaises((SystemExit, ValueError)):
                self.pack()
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())

    def test_make_and_cycle_select_only_native_one_shot_usb_trials(self):
        def recipe(config, target="_trial-pack", backend="host"):
            return subprocess.run(
                ["make", "--no-print-directory", "-n", target, "ONESHOT_TRIAL_DIR=trial", f"QCOM_MACOS_BACKEND={backend}",
                 *(f"{key}={value}" for key, value in config.items())],
                cwd=ROOT, env={"PATH": os.defpath}, capture_output=True, text=True)

        params = CYCLE["parameters"]
        defaults = params("display", 150, "")
        self.assertEqual((defaults["RADIO_TRIAL"], defaults["BT_MODE"], defaults["WLAN_PROBE"], defaults["LAN_PROBE"]),
                         (0, "probe", 0, 0))
        for gpu in ("0", "4"):
            legacy = recipe(params("display", 150, "", gpu=gpu))
            self.assertEqual(legacy.returncode, 0, legacy.stderr)
            self.assertNotIn("--bt", legacy.stdout)
            self.assertNotIn("--wlan", legacy.stdout)
            self.assertNotIn("--lan", legacy.stdout)
        direct = recipe(dict(RADIO_TRIAL=1, GPU_MODE=4, USB_HOST=1, TRIAL_GOAL="display"))
        self.assertEqual(direct.returncode, 0, direct.stderr)
        self.assertNotIn("--wlan", direct.stdout)
        for option in ('--session "setup"', '--memory-mib "12256"', '--trace "auth"', "--uart", "--usb",
                       '--bt "probe"', "--lan"):
            self.assertIn(option, direct.stdout)
        base = dict(goal="display", seconds=150, seed="", gpu="4", usb="1", radio="1")
        self.assertEqual(params(**base)["LAN_PROBE"], 0)
        goals = (("display", 150, "", "0"), ("desktop", 1440, "lab.dbr", "3"))
        for (bt, wlan), (goal, seconds, seed, dpu), backend, lan in product(MODES, goals, ("host", "docker"), (0, 1)):
            with self.subTest(goal=goal, backend=backend, bt=bt, wlan=wlan, lan=lan):
                config = params(goal, seconds, seed, gpu="4", usb="1", radio="1", dpu=dpu, bt=bt,
                                wlan=str(int(wlan)), lan=str(lan))
                result = recipe(config, backend=backend)
                self.assertEqual(result.returncode, 0, result.stderr)
                expected_runtime = "build/adreno/native-runtime/radio-h4" if bt == "h4" else "build/adreno/native-runtime/radio"
                for option in ("--trial-auth", "--adreno-kernel", "--usb", "--uart"):
                    self.assertIn(option, result.stdout)
                stage, bundle = map(shlex.split, result.stdout.splitlines())
                if backend == "docker":
                    stage, bundle = shlex.split(stage[-1]), shlex.split(bundle[-1])
                self.assertIn(expected_runtime, stage)
                self.assertFalse({"--bt", "--wlan", "--lan"}.intersection(stage))
                self.assertEqual(bundle[1], "./scripts/lib/oneshot_bundle.py")
                self.assertEqual(bundle.count("--bt"), 1)
                self.assertEqual(bundle.count("--wlan"), int(wlan))
                self.assertEqual(bundle.count("--lan"), lan)
                with patch.object(oneshot_bundle, "pack") as pack:
                    oneshot_bundle.main(bundle[2:])
                self.assertEqual(pack.call_args.args[2], seconds)
                self.assertEqual(pack.call_args.args[8], Path(seed) if seed else None)
                self.assertEqual(pack.call_args.kwargs["dpu"], int(dpu))
                self.assertEqual(pack.call_args.kwargs["bt"], bt)
                self.assertIs(pack.call_args.kwargs["wlan"], wlan)
                self.assertIs(pack.call_args.kwargs["lan"], bool(lan))
        for options in (["--bt", "USB"], ["--bt", ""], ["--wlan", "0"], ["--lan", "0"]):
            with (self.subTest(options=options), redirect_stderr(StringIO()), patch.object(oneshot_bundle, "pack"),
                  self.assertRaises(SystemExit) as error):
                oneshot_bundle.main(["stage", *options])
            self.assertEqual(error.exception.code, 2)
        for change in (dict(usb="0"), dict(gpu="3"), dict(goal="setup"), dict(goal="signin"),
                       dict(motion="1"), dict(snapshot="save"), dict(snapshot="restore"),
                       dict(radio=""), dict(radio="2"), dict(radio="01"), dict(radio="1 ")):
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "RADIO_TRIAL"):
                params(**dict(base, **change))
        config = params(**base)
        for change in (dict(bt=""), dict(bt="USB"), dict(bt="probe "), dict(bt="usb probe"),
                       dict(wlan=""), dict(wlan="2"), dict(wlan="01"), dict(wlan="1 "), dict(wlan="0 1"),
                       dict(lan=""), dict(lan="2"), dict(lan="01"), dict(lan="1 "), dict(lan="0 1"),
                       dict(radio="0", bt="usb"), dict(radio="0", wlan="1"), dict(radio="0", lan="1")):
            with self.subTest(change=change):
                with self.assertRaisesRegex(ValueError, "BT_MODE|WLAN_PROBE|LAN_PROBE|RADIO_TRIAL"):
                    params(**dict(base, **change))
                radio_vars = {"radio": "RADIO_TRIAL", "bt": "BT_MODE", "wlan": "WLAN_PROBE", "lan": "LAN_PROBE"}
                settings = {radio_vars[key]: value for key, value in change.items()}
                result = recipe(dict(config, **settings), backend="docker")
                self.assertNotEqual(result.returncode, 0)
                self.assertRegex(result.stderr, "BT_MODE|WLAN_PROBE|LAN_PROBE|RADIO_TRIAL")
                self.assertNotIn("docker run", result.stdout)
        for change in (dict(TRIAL_SESSION="persistent"), dict(TRIAL_SESSION="signin"), dict(TRIAL_UART=0), dict(USB_HOST=0),
                       dict(TRIAL_TRACE="login"), dict(TRIAL_MEMORY_MIB=6144),
                       dict(GPU_MODE=0), dict(GPU_MODE=3), dict(AQUA_MOTION=1), dict(RADIO_TRIAL="01"), dict(RADIO_TRIAL="1 "),
                       dict(TRIAL_GOAL="account"), dict(RAM_SNAPSHOT="restore")):
            with self.subTest(change=change):
                result = recipe(dict(config, **change), backend="docker")
                self.assertNotEqual(result.returncode, 0)
                self.assertNotIn("docker run", result.stdout)
        for target in ("stage", "esp-image", "release", "oneshot-stage", "oneshot-pack", "gop-trial-pack"):
            with self.subTest(target=target):
                self.assertIn("RADIO_TRIAL", recipe(config, target).stderr)

    def test_make_exports_lan_to_cycle_and_preflight(self):
        # Run the real recipes in an empty tree with an environment reader as their interpreter.
        probe = self.root / "cycle-env"
        probe.write_text('#!/bin/sh\nprintf "%s" "$LAN_PROBE"\n')
        probe.chmod(0o700)
        for target in ("bench-trial", "bench-preflight"):
            for radio, lan in ((0, None), (1, None), (1, 0), (1, 1)):
                options = [] if lan is None else [f"LAN_PROBE={lan}"]
                with self.subTest(target=target, radio=radio, lan=lan):
                    selected = subprocess.check_output(
                        ["make", "--no-print-directory", "-f", ROOT / "Makefile", target, f"QCOM_MACOS_PYTHON={probe}",
                         f"RADIO_TRIAL={radio}", "GPU_MODE=4", "USB_HOST=1", *options],
                        cwd=self.root, env={"PATH": os.defpath}, text=True)
                    self.assertEqual(selected, str(radio if lan is None else lan))

    def test_cycle_checks_both_ports_and_requires_only_the_selected_cable(self):
        verify = Mock(side_effect=[None, ValueError("no carrier")] * 3)
        with patch.dict(CYCLE["check_lan"].__globals__, verify_lan=verify):
            self.assertTrue(CYCLE["check_lan"]("trial", ""))
            self.assertTrue(CYCLE["check_lan"]("trial", "1"))
            self.assertFalse(CYCLE["check_lan"]("trial", "0"))
        self.assertEqual([entry.args[1] for entry in verify.call_args_list], [1, 0] * 3)

    def test_cycle_preserves_uart_diagnostics_without_slirp(self):
        self.stage_runtime(kernel=KERNEL.replace(b" net=%u ntx=%u nrx=%u nerr=%u", b""))
        trial = self.pack(lan=True)
        device = dict(ADB=["fixture"], BENCH_SERIAL="fixture", execute=Mock(), store_digest=Mock(),
                      BenchShutdown=Mock())
        console = dict(session=Mock(return_value=nullcontext(())),
                       monitor=lambda **callbacks: callbacks["on_live"](b"[q8b-ui] frame=1"))
        calls = []

        def make(target, *args):
            calls.append((target, *args))
            if target == "_trial-pack":
                self.assertIn("RADIO_TRIAL=" + os.environ["RADIO_TRIAL"], args)
                self.assertIn("BT_MODE=" + os.getenv("BT_MODE", "probe"), args)
                self.assertIn("WLAN_PROBE=" + os.getenv("WLAN_PROBE", "0"), args)
                self.assertIn("LAN_PROBE=" + os.getenv("LAN_PROBE", os.environ["RADIO_TRIAL"]), args)
                work = self.root / args[0].split("=", 1)[1]
                (work / "trial.json").write_text(json.dumps(trial))
                (work / "BOOT_XNU.FLAG").write_bytes((self.out / "BOOT_XNU.FLAG").read_bytes())

        env = dict(RADIO_TRIAL="1", GPU_MODE="4", USB_HOST="1", TRIAL_SECONDS="1440")
        with (patch.dict(CYCLE["main"].__globals__, make=make, DEVICE=device, CONSOLE=console,
                         ble_peer=Mock(side_effect=lambda *args: nullcontext()), wifi_request=Mock(return_value=None),
                         summarize=Mock(), REPORT={"print_row": Mock()}, verify_lan=Mock()),
              patch.dict(os.environ, env, clear=True), patch.object(sys, "argv", ["run-bench-trial.py"]), patch("os.umask")):
            CYCLE["main"]()
            tag = "CAPTURE_TAG=" + trial["tag"]
            self.assertEqual(calls[1:], [("-j4", "qemu-delta"), ("display-verify", tag),
                                         ("radio-verify", tag, "RADIO_GOAL=scan", "BLE_PEER=0")])
            console["session"].assert_called_once_with(trial, None, False)
            with patch.dict(os.environ, LAN_PORT="2"), self.assertRaisesRegex(SystemExit, "LAN_PORT"):
                CYCLE["main"]()
            with (patch.dict(os.environ, LAN_PORT="1"), patch.dict(CYCLE["main"].__globals__,
                  verify_lan=Mock(side_effect=ValueError("no lease"))),
                  self.assertRaisesRegex(SystemExit, "指定端口 1")):
                CYCLE["main"]()
            goals = (("0", "", "scan"), ("1", "", "peer"), ("0", "stdin", "online"), ("1", "prompt", "full"))
            for bt, wlan in MODES:
                self.stage_runtime("radio-h4" if bt == "h4" else "radio",
                                   kernel=KERNEL.replace(b" net=%u ntx=%u nrx=%u nerr=%u", b""))
                trial = self.pack(dpu=3, bt=bt, wlan=wlan, lan=True)
                tag = "CAPTURE_TAG=" + trial["tag"]
                if bt in ("load", "auto", "h4"):
                    selected = (("0", "", "system"), ("0", "stdin", "system-online"))
                    with patch.dict(os.environ, BT_MODE=bt, BLE_PEER="1"), self.assertRaisesRegex(SystemExit, "BLE_PEER"):
                        CYCLE["main"]()
                else:
                    selected = goals
                for peer, wifi, goal in selected:
                    calls.clear()
                    with (self.subTest(bt=bt, wlan=wlan, goal=goal),
                          patch.dict(os.environ, DPU_MODE="3", BT_MODE=bt, WLAN_PROBE=str(int(wlan)),
                                     BLE_PEER=peer, WIFI_JOIN=wifi)):
                        CYCLE["main"]()
                        self.assertEqual(calls[1:], [("-j4", "qemu-delta"), ("display-verify", tag),
                                                     ("radio-verify", tag, "RADIO_GOAL=" + goal, "BLE_PEER=" + peer)])
            self.stage_runtime(kernel=KERNEL.replace(b" net=%u ntx=%u nrx=%u nerr=%u", b""))
            trial = self.pack(lan=True)
            device["execute"].reset_mock()
            with patch.dict(os.environ, LAN_PROBE="0"), self.assertRaisesRegex(SystemExit, "LAN_PROBE"):
                CYCLE["main"]()
            trial = self.pack()
            with self.assertRaisesRegex(SystemExit, "LAN_PROBE"):
                CYCLE["main"]()
            device["execute"].assert_not_called()
            os.environ["LAN_PROBE"] = "0"
            with patch.dict(os.environ, LAN_PORT="0"), self.assertRaisesRegex(SystemExit, "LAN_PORT"):
                CYCLE["main"]()
            CYCLE["main"]()
            device["execute"].reset_mock()
            for key, value in (("RADIO_TRIAL", "0"), ("BT_MODE", "usb"), ("WLAN_PROBE", "1")):
                with self.subTest(key=key), patch.dict(os.environ, {key: value}), self.assertRaisesRegex(SystemExit, key):
                    CYCLE["main"]()
                device["execute"].assert_not_called()
            with patch.dict(trial), self.assertRaisesRegex(SystemExit, "停机回执"):
                del trial["radio_stop_report"]
                CYCLE["main"]()
            device["execute"].assert_not_called()
            for change in (dict(uart_ethernet=True), dict(radio_test=1), dict(radio_test=False),
                           dict(radio_test=False, uart_ethernet=True,
                                boot_args=trial["boot_args"].replace(" q8b-radio=1", "")),
                           dict(boot_args=trial["boot_args"].replace("ethernet=1", "ethernet=0")),
                           dict(boot_args=trial["boot_args"].replace("q8b-hid=1", "q8b-hid=0")),
                           dict(boot_args=trial["boot_args"].replace("q8b-radio=1", "q8b-radio=0")),
                           dict(live_progress=False), dict(shot_stats=False)):
                with self.subTest(change=change), patch.dict(trial, change), self.assertRaises(SystemExit):
                    CYCLE["main"]()
                self.assertFalse((self.root / "trial/trial.json").exists())
                device["execute"].assert_not_called()

    def test_wmt_and_h4_require_matching_transport(self):
        for mode in ("load", "auto", "h4"):
            self.stage_runtime("radio-h4" if mode == "h4" else "radio")
            trial = self.pack(dpu=3, bt=mode, wlan=True)
            self.assertTrue(runtime.radio_trial(trial))
            for item in (dict(radio_stop_report=False), dict(radio_hardware=False),
                         dict(radio_wmt_only=mode == "h4"),
                         dict(radio_h4_userland=mode != "h4"),
                         dict(boot_args=trial["boot_args"].replace(" no-lc=1", "") if mode == "h4"
                              else trial["boot_args"] + " no-lc=1"),
                         dict(radio_bt_transport="usb" if mode == "h4" else "h4"),
                         dict(boot_args=trial["boot_args"] + " q8b-wmt=1")):
                with self.subTest(mode=mode, item=item), self.assertRaises(ValueError):
                    runtime.radio_trial(dict(trial, **item))

    def test_auto_needs_the_original_usb_identity_and_an_unforced_transport(self):
        self.stage_runtime()
        trial = self.pack(dpu=3, bt="auto")
        args = trial["boot_args"]
        for bad in (dict(radio_bt_auto=False), dict(radio_bt_auto=1), dict(radio_preload=False),
                    dict(boot_args=args + " bt-transport-override=0"),
                    dict(boot_args=args.replace("q8b-wmt=1", ""))):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                runtime.radio_trial(dict(trial, **bad))
        del trial["radio_bt_auto"]
        with self.assertRaises(ValueError):
            runtime.radio_trial(trial)

    def test_replay_binds_wlan_transport_and_stop_to_the_trial(self):
        self.stage_runtime()
        trial = self.pack(dpu=3, bt="usb", wlan=True, lan=True)
        args = trial["boot_args"]
        for key in ("radio_lan", "radio_wlan", "radio_p2p", "radio_stop_report", "radio_hardware", "radio_bt_transport"):
            for value in (None, False, 1, "wrong"):
                altered = trial.copy()
                if value is None:
                    del altered[key]
                else:
                    altered[key] = value
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    runtime.radio_trial(altered)
        for before, after in (("q8b-wlan=1", ""), ("q8b-wlan=1", "q8b-wlan=0"),
                              ("q8b-wlan=1", "q8b-wlan=1 q8b-wlan=1"),
                              ("q8b-lan=1", ""), ("q8b-lan=1", "q8b-lan=0"),
                              ("q8b-lan=1", "q8b-lan=1 q8b-lan=1"),
                              ("awdl=1", ""), ("awdl=1", "awdl=0"), ("awdl=1", "awdl=1 awdl=1"),
                              ("bt-transport-override=0", ""), ("bt-transport-override=0", "bt-transport-override=1"),
                              ("WindowServer,bluetoothd", "WindowServer")):
            with self.subTest(before=before, after=after), self.assertRaises(ValueError):
                runtime.radio_trial(dict(trial, boot_args=args.replace(before, after)))
        del trial["radio_bt_transport"]
        trial["boot_args"] = args.replace(" bt-transport-override=0", "")
        with self.assertRaises(ValueError):
            runtime.radio_trial(trial)
        for variant in ("radio", "auth"):
            self.stage_runtime(variant)
            trial = self.pack()
            for extra in ("q8b-lan=0", "q8b-lan=1", "q8b-wlan=0", "q8b-wlan=1", "awdl=1",
                          "bt-transport-override=0", "vmm-hide=bluetoothd"):
                with self.subTest(variant=variant, extra=extra), self.assertRaises(ValueError):
                    runtime.radio_trial(dict(trial, boot_args=trial["boot_args"] + " " + extra))
        with self.assertRaises(ValueError):
            runtime.radio_trial(dict(trial, radio_stop_report=True))

    def test_stop_required_for_new_probe_and_both_historical_hardware_formats(self):
        tag = replay.TAG
        path = self.root / "captures" / tag
        path.mkdir(parents=True)
        self.enterContext(patch.object(mt7925_radio_verify.timeline, "CAPTURES", path.parent))
        hardware = dict(replay.TRIAL, radio_hardware=True, boot_args="vmm-hide=bluetoothd " + replay.ARGS)
        usb = dict(hardware, radio_bt_transport="usb", boot_args=hardware["boot_args"] + " bt-transport-override=0")
        replay.recovery(path)
        replay.window(path)
        mt7925_radio_verify.verify(tag, "peer")
        for trial in (hardware, usb, dict(replay.TRIAL, radio_stop_report=True), dict(usb, radio_stop_report=True)):
            with self.subTest(hardware=trial.get("radio_hardware"), bt=trial.get("radio_bt_transport"),
                              stop=trial.get("radio_stop_report")):
                replay.recovery(path, trial)
                replay.window(path, args=trial["boot_args"])
                with self.assertRaisesRegex(ValueError, "radio-stop.log"):
                    mt7925_radio_verify.verify(tag, "peer")
                stop = path / "radio-stop.log"
                stop.write_text(f"Q8B {tag} " + replay.radio_row(120).replace("stage=7", "stage=8"))
                mt7925_radio_verify.verify(tag, "peer")
                stop.unlink()

    def test_replay_requires_fourteen_installed_files_and_matching_radio_flags(self):
        self.stage_runtime()
        trial = self.pack(ram_seed=self.seed)
        trial["boot_args"] = trial["boot_args"].removesuffix(" autoreset=1440")
        slot = (ram.ram_slot(trial["ram_seed_identity"]) + "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n"
                "A files=14 wr=14 same=0 fail=0 err=0 mount=5/0\n")
        log = (b"owner Data: GPU addon 14 files, 14 written, 0 same, 0 failed (0); "
               b"GPUBundles stage 5, status 0, protected 41 (0)\nexec: pid 300 QcomMacosMetal\n")
        with patch.object(ram, "MESSAGES", ram.MESSAGES + log):
            errors, output = ram.verify_window(trial, slot, slot)
            self.assertEqual(errors, [])
            self.assertIn("[Adreno GPU=4]", output)
            for change in (dict(addon_files=12), dict(motion_test=True), dict(uart_ethernet=True),
                           dict(radio_test=False), dict(radio_test=1), dict(radio_test="1")):
                with self.subTest(change=change), self.assertRaises(ValueError):
                    ram.verify_window(dict(trial, **change), slot, slot)


if __name__ == "__main__":
    unittest.main()
