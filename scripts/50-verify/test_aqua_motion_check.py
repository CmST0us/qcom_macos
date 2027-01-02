"""Exercise the RAM-only Aqua motion trial without compiling or running guest code."""
from contextlib import redirect_stdout
import hashlib
from io import StringIO
import json
from pathlib import Path
import plistlib
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
SCRIPT_DIRS = [str(ROOT / "scripts/lib"), str(Path(__file__).resolve().parent)]
with patch.object(sys, "path", [*SCRIPT_DIRS, *sys.path]):
    import test_ram_trial_binding as ram
    from test_apfs_seed_layout import UUID_DATA, fixture, packed
    from test_resident_package_policy import (POLICY_IMPORT, PROBE_MARKERS, SCANOUT_HELPER, VBLANK_HELPER,
                                    addon_fixture, hardware_fixture, adreno_adt, signed_fixture, trust_fixture)
    import oneshot_bundle
    import resident_package_policy as runtime
    import stage_payload
    from activation_diagnostics import handoff_arguments

    BUILDER = runpy.run_path(str(ROOT / "scripts/30-storage/build-graphics-runtime.py"))
AGENT = "Library/LaunchAgents/org.unixnu.QcomMacos.motion.plist"
PROGRAM = "Library/PrivilegedHelperTools/QcomMacosMotion"
MARKERS = b"--ram-motion\0q8b-ram\0lab\0q8s\0/private/tmp/q8b-motion-v2\0"


def build_variants(root, mount_payload=VBLANK_HELPER):
    """Supply small Mach-O fixtures to the real variant, addon and trust writers."""
    work = root / "work"
    base = root / "base"
    graphics = work / "graphics"
    graphics.mkdir(parents=True)
    base.mkdir()
    files, trust = hardware_fixture(4, resident=True, mount_payload=mount_payload)
    mount = runtime.MOUNT_PROGRAM.decode()
    addon_fixture(base / "kernel.macho.gpuaddon", {mount: files.pop(mount)}, renderer=False)
    for name, (mode, data) in files.items():
        path = graphics / name.removeprefix("GPUBundles/")
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(mode)
    # Keep the mount record in module four. The builder appends Metal and diagnostic records.
    fourth, fifth = struct.unpack_from("<II", trust, 16)
    (base / "original.trustcache").write_bytes(trust_fixture([1, 1, 1]))
    (base / "kernel.macho.trustcache").write_bytes(trust_fixture([1, 1, 1, 1])[:-24] + trust[fourth + 24:fifth])
    metal_hash = trust[fifth + 24:fifth + 44].hex()
    hashes = {}

    def sign(probe, _option, label):
        payload = {runtime.MOTION_JOB: MARKERS, runtime.METAL_TEST_JOB: b"\0".join(PROBE_MARKERS)}
        symbol = POLICY_IMPORT if label == runtime.ACCOUNT_JOB else None
        binary, record = signed_fixture(label, payload=payload.get(label, b""), symbol=symbol)
        probe.write_bytes(binary)
        probe.chmod(0o755)
        hashes[probe] = record[:20].hex()

    def run(*args):
        if args[0] != "xcrun":
            subprocess.run(args, check=True, stdout=subprocess.DEVNULL)

    native = root / "build/adreno/native-runtime"
    write = BUILDER["write_variants"]
    with patch.dict(write.__globals__, BASE=base, GPU_OUTPUT={4: native}, run=run,
                    sign=sign, cdhash=hashes.__getitem__), redirect_stdout(StringIO()):
        write(work, graphics, [metal_hash], gpu=4)
    return native


class MotionTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.enterClassContext(patch.object(sys, "path", [*SCRIPT_DIRS, *sys.path]))
        root = Path(cls.enterClassContext(tempfile.TemporaryDirectory()))
        cls.native = build_variants(root)
        cls.profile = subprocess.check_output(
            ["bash", "-c", "source ./scripts/lib/common.sh\nboot_args_for_profile data-resume"],
            cwd=ROOT, text=True).strip()

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.stage = self.root / "stage"
        self.out = self.root / "trial"
        self.seed = self.root / "lab.dbr"
        self.seed.write_bytes(packed(fixture(10)))
        self.enterContext(redirect_stdout(StringIO()))

    def stage_runtime(self, variant, *, vblank=True, report=True, pixels=True):
        kernel = (str(UUID_DATA).upper().encode() + b" writable RAM Data online process worker stacks="
                  b" q8b-login-trace kernel_stack_pages=2\0 [q8b-gop] NativeLegacyDisplay [q8b-uart] aks-keybag"
                  b" [Q8B] loginlog status= [q8b-seed] identity= [q8b-usb] [q8b-gpu] drained=%u/%u errors=%u"
                  b" [q8b-dpu] mode=2 rc=%d restore=%x/%x shot=%u")
        if vblank:
            kernel += b" [q8b-vb]"
        if report:
            kernel += b" [Q8B] motion pid= /private/tmp/q8b-motion-v2\0"
        if pixels:
            kernel += b" [q8b-px]"
        (self.root / "kernel").write_bytes(kernel)
        (self.root / "store").write_bytes(packed(fixture()))
        (self.root / "policy").write_bytes(b"policy")
        argv = ["stage_payload.py", "--profile", "data-resume", "--boot-mode", "oneshot", "--trial-auth",
                "--memory-mib", "12256", "--boot-args", self.profile, "--kernel", str(self.root / "kernel"),
                "--vroot", str(self.root / "policy"), "--data-ramdisk", str(self.root / "store"),
                "--mount-runtime", str(self.native / variant), "--unixnu-out", str(self.native.parent / "unixnu"),
                "--out-dir", str(self.stage)]
        board = {"payload": {"adt": {"owned_memory_excluded_ranges": 64, "packed_data_ramdisk": True}}}
        with (patch.object(stage_payload, "REPO_ROOT", self.native.parents[2]),
              patch.object(stage_payload.config, "Context", return_value=Mock(board=board)),
              patch.object(stage_payload.devicetree, "compile_hardware", return_value=b"dtb"),
              patch.object(stage_payload.devicetree, "generate", return_value=adreno_adt()),
              patch.object(sys, "argv", argv)):
            self.assertEqual(stage_payload.main(), 0)
        return json.loads((self.stage / "manifest.json").read_bytes())

    def pack(self, **changes):
        baseline = Mock()
        baseline.stat.return_value.st_size = 142950400
        baseline.read_bytes.return_value = bytes(4096)
        options = dict(display=True, session="setup", uart=True, trace="auth", gpu=4, dpu=3,
                       ram_seed=self.seed, delta_base=baseline, usb=True)
        options.update(changes)
        with patch.object(oneshot_bundle, "compress", return_value=b"fixture"):
            oneshot_bundle.pack(self.stage, self.out, 300, **options)
        return json.loads((self.out / "trial.json").read_bytes())

    def test_motion_and_auth_stage_and_pack_separately(self):
        for variant, mode in (("motion", 2), ("motion", 3), ("auth", 3)):
            with self.subTest(variant=variant, mode=mode):
                manifest = self.stage_runtime(variant)
                trial = self.pack(dpu=mode)
                self.assertIs(trial.get("motion_report", False), variant == "motion")
                self.assertEqual(trial.get("motion_seconds"), 26 if variant == "motion" else None)
                for record in (manifest, trial):
                    if variant == "motion":
                        self.assertIs(record["motion_test"], True)
                    else:
                        self.assertNotIn("motion_test", record)
                self.assertEqual(trial["addon_files"], 14 if variant == "motion" else 12)
                self.assertEqual(trial["addon_sha256"], manifest["files"]["kernel.macho.gpuaddon"]["sha256"])
                self.assertEqual(trial["ram_seed_sha256"], hashlib.sha256(self.seed.read_bytes()).hexdigest())
                self.assertNotEqual(trial["ram_seed_identity"], trial["seed_identity"])
                self.assertEqual((trial["gpu_mode"], trial["dpu_mode"], trial["delta_format"]), (4, mode, "QFD3"))
                for flag in ("account_check", "account_policy", "login_trace", "login_log",
                             "metal_device_check", "metal_shader_test", "gpu_drain_report"):
                    self.assertIs(trial[flag], True)
                words = trial["boot_args"].split()
                for word in ("lab=1", "q8b-ram=1", "data-persist=0", "q8b-login-trace=1", "q8b-usb=1",
                             f"q8b-dpu={mode}", f"gop-hw-vblank={int(mode == 3)}"):
                    self.assertEqual(words.count(word), 1)
                self.assertLessEqual(len(trial["boot_args"].encode("ascii")), 990)
                args = handoff_arguments(trial, ["Q8B RTC: utc=1800000000 counter=4294967295 zone=0"])
                self.assertLess(len(args.encode("ascii")), 1024)

    def test_motion_rejects_partial_observation_support(self):
        self.stage_runtime("motion", report=False)
        for mode in (2, 3):
            with self.subTest(mode=mode), self.assertRaisesRegex(SystemExit, "motion report"):
                self.pack(dpu=mode)
        self.stage_runtime("motion", pixels=False)
        self.assertTrue(self.pack(dpu=2)["motion_report"])
        with self.assertRaisesRegex(SystemExit, "pixel stream"):
            self.pack(dpu=3)

    def test_motion_vblank_requires_matching_kernel_and_mount_helper(self):
        self.stage_runtime("motion", vblank=False)
        self.assertEqual(self.pack(dpu=2)["dpu_mode"], 2)
        with self.assertRaisesRegex(SystemExit, "DPU_MODE=3 kernel marker"):
            self.pack(dpu=3)
        self.native = build_variants(self.root, mount_payload=SCANOUT_HELPER)
        self.stage_runtime("motion")
        self.assertEqual(self.pack(dpu=2)["dpu_mode"], 2)
        with self.assertRaisesRegex(SystemExit, "gop-hw-vblank"):
            self.pack(dpu=3)

    def test_motion_requires_configured_transient_native_scanout(self):
        self.stage_runtime("motion")
        self.pack()
        for change in (dict(ram_seed=None), dict(first_install=True), dict(snapshot="save"), dict(snapshot="restore"),
                       dict(session="signin"), dict(session="persistent"), dict(gpu=3, dpu=0), dict(dpu=0), dict(dpu=1),
                       dict(trace="login"), dict(uart=False), dict(display=False)):
            with self.subTest(change=change), self.assertRaisesRegex(SystemExit, "Motion|GPU_MODE"):
                self.pack(**change)
            self.assertFalse((self.out / "trial.json").exists())
            self.assertFalse((self.out / "BOOT_XNU.FLAG").exists())

    def test_pack_rechecks_manifest_against_runtime(self):
        for variant, reported in (("motion", None), ("motion", 1), ("motion", "1"), ("auth", True)):
            manifest = self.stage_runtime(variant)
            if reported is None:
                del manifest["motion_test"]
            else:
                manifest["motion_test"] = reported
            (self.stage / "manifest.json").write_text(json.dumps(manifest))
            with self.subTest(variant=variant, reported=reported), self.assertRaisesRegex(SystemExit, "Motion|addon"):
                self.pack()
            self.assertFalse((self.out / "trial.json").exists())

    def test_motion_requires_the_aqua_agent_and_matching_helpers(self):
        entries = {}
        addon = self.native / "motion/kernel.macho.gpuaddon"
        names = runtime.addon_files(addon, diagnostics=entries, gpu_mode=4)
        self.assertEqual(names - runtime.ADRENO_AUTH_FILES[4], {PROGRAM.encode(), AGENT.encode()})
        auth = {}
        runtime.addon_files(self.native / "auth/kernel.macho.gpuaddon", diagnostics=auth, gpu_mode=4)
        self.assertEqual(auth, {path: entries[path] for path in runtime.ADRENO_AUTH_FILES[4]})
        files = {name.decode(): entry for name, entry in entries.items()}
        trust = (self.native / "motion/kernel.macho.trustcache").read_bytes()
        job = plistlib.loads(files[AGENT][1])
        self.assertEqual(job, dict(Label="org.unixnu.QcomMacos.motion", ProgramArguments=["/" + PROGRAM, "--ram-motion"],
                                   LimitLoadToSessionType="Aqua", ProcessType="Interactive",
                                   RunAtLoad=True, LaunchOnlyOnce=True))

        def validate(changed, cache=trust, **options):
            payload = addon_fixture(self.root / "addon", changed, renderer=False)
            return runtime.validate_renderer(payload, cache, motion=True, **options)

        native = dict(auth=True, gpu_mode=4, dpu_mode=3)
        self.assertEqual(validate(files, **native), 14)
        for missing in (AGENT, PROGRAM, runtime.ACCOUNT_PROGRAM, runtime.LOGINLOG_PROGRAM):
            partial = files.copy()
            del partial[missing]
            with self.subTest(missing=missing), self.assertRaisesRegex(SystemExit, "addon entries"):
                validate(partial, **native)
        for change in (dict(LimitLoadToSessionType="LoginWindow"), dict(LaunchOnlyOnce=False),
                       dict(ProgramArguments=["/" + PROGRAM])):
            altered = 0o644, plistlib.dumps(dict(job, **change))
            with self.subTest(change=change), self.assertRaisesRegex(SystemExit, "launchd job"):
                validate({**files, AGENT: altered}, **native)
        for options in (dict(gpu_mode=4, resident=True), dict(gpu_mode=3, auth=True)):
            with self.subTest(options=options), self.assertRaisesRegex(SystemExit, "Motion"):
                validate(files, **options)
        with self.assertRaisesRegex(SystemExit, "trust module"):
            validate(files, (self.native / "auth/kernel.macho.trustcache").read_bytes(), **native)
        for payload, reason in ((MARKERS.replace(b"q8s", b""), "motion program"),
                                (MARKERS.replace(b"motion-v2", b"motion-v1"), "motion program"),
                                (MARKERS + b"v2", "trust module")):
            binary, _ = signed_fixture(runtime.MOTION_JOB, payload=payload)
            with self.subTest(reason=reason), self.assertRaisesRegex(SystemExit, reason):
                validate({**files, PROGRAM: (0o755, binary)}, **native)

    def test_login_installation_count_tracks_the_selected_variant(self):
        for variant, count in (("auth", 12), ("motion", 14)):
            self.stage_runtime(variant)
            trial = self.pack()
            # verify_window appends the time of its final synthetic slot.
            trial["boot_args"] = trial["boot_args"].removesuffix(" autoreset=300")
            slot = (ram.ram_slot(trial["ram_seed_identity"]) + "[mem] max=12256MiB actual=12256MiB sane=12000MiB\n"
                    f"A files={count} wr={count} same=0 fail=0 err=0 mount=5/0\n")
            log = (f"owner Data: GPU addon {count} files, {count} written, 0 same, 0 failed (0); "
                   "GPUBundles stage 5, status 0, protected 41 (0)\nexec: pid 300 QcomMacosMetal\n")
            with patch.object(ram, "MESSAGES", ram.MESSAGES + log.encode()):
                errors, output = ram.verify_window(trial, slot, slot)
                self.assertEqual(errors, [])
                self.assertIn("[Adreno GPU=4]", output)
                for wrong in (variant != "motion", int(variant == "motion"), "1"):
                    with self.subTest(variant=variant, wrong=wrong), self.assertRaises(ValueError):
                        ram.verify_window(dict(trial, motion_test=wrong), slot, slot)


if __name__ == "__main__":
    unittest.main()
