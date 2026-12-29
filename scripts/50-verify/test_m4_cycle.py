"""The real orchestration logic with isolated host files and no target I/O."""
from contextlib import contextmanager, redirect_stdout
import io
import json
import os
from pathlib import Path
import runpy
import shlex
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
with patch.object(sys, "path", sys.path.copy()):
    CYCLE = runpy.run_path(str(ROOT / "scripts/40-deploy/m4-cycle.py"))
    REPLAY = runpy.run_path(str(ROOT / "scripts/50-verify/m4-replay.py"))

TAG = "m3b-1234abcd"
RAM_ARGS = "autoreset=300 q8b-ram=1 data-persist=0 q8b-uart=1 q8b-hid=1"


class CycleTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.trial = self.root / "trial"
        self.captures = self.root / "captures"
        self.calls = []
        self.trial_changes = {}
        self.output = self.enterContext(redirect_stdout(io.StringIO()))
        self.rendezvous = threading.Barrier(2, timeout=4)
        self.cycle = CYCLE["cycle"]
        self.params = CYCLE["parameters"]
        self.stats = dict(account_exit_code=0, od5103_s=None, pam9_s=None, apfs_create_err6_count=0,
                          od_unlock_write_error_s=None, setup_stable_s=157)
        self.enterContext(patch.dict(
            self.cycle.__globals__, ROOT=self.root, TRIAL=self.trial, CAPTURES=self.captures,
            make=self.make, DEVICE={"ADB": ["fixture"], "BENCH_SERIAL": "fixture",
                                    "execute": self.device, "store_digest": self.read_data,
                                    "BenchShutdown": CYCLE["DEVICE"]["BenchShutdown"]},
            CONSOLE={"session": self.console, "monitor": self.monitor},
            REPORT={"print_row": lambda item: None}, summarize=lambda tag: self.stats,
            summarize_window=lambda trial, window: self.stats))
        self.error = None
        self.guide_mode = "off"

    def make(self, target, *args):
        self.calls.append(target)
        if target == "_m4-pack":
            work = self.root / args[0].split("=", 1)[1]
            self.assertIn("M4_SESSION=setup", args)
            self.assertIn("M3B_SECONDS=300", args)
            options = dict(arg.split("=", 1) for arg in args)
            gpu, dpu = int(options["M5_GPU"]), int(options["M5_DPU"])
            trial = dict(tag=TAG, profile="m3b-resume", delta_format="QFD3",
                         ram_trial="setup", boot_args=RAM_ARGS, uart_ethernet=True,
                         shot_stats=True, live_progress=True)
            if gpu:
                self.assertIn("M4_TRACE=auth", args)
                self.assertIn("M4_MEMORY_MIB=12256", args)
                self.assertIn("M4_UART=1", args)
                trial.update(display=True, memory_mib=12256, login_log=True)
                if gpu in (3, 4):
                    trial["gpu_drain_report"] = True
                if gpu == 4:
                    trial["metal_shader_test"] = True
                    trial["metal_device_check"] = True
                trial["boot_args"] += f" q8b-login-trace=1 q8b-gpu={gpu} q8b-metal={2 if gpu == 4 else 1}"
                if self.error != "missing_gpu":
                    trial["gpu_mode"] = gpu
            if dpu:
                trial["boot_args"] += f" q8b-dpu={dpu} vmm-hide=WindowServer vsync=60 dpu-scanout=0"
                trial["boot_args"] += " gop-hw-vblank=1" if dpu == 3 else " gop-hw-vblank=0"
                if self.error != "missing_dpu":
                    trial["dpu_mode"] = dpu
            if options.get("M5_MOTION") == "1" and self.error != "missing_motion":
                trial["motion_test"] = True
                trial["motion_report"] = True
                trial["motion_seconds"] = 26
            if options.get("M7_VIDEO") == "1":
                trial["boot_args"] += " q8v=1"
                trial.update(video_test=True, video_height=1080, video_resume=True)
                if options["M7_4K60"] == "1":
                    trial.update(video_height=2160, video_frames=600, video_fps=60)
                    if options["M7_HDR10"] == "1" and self.error != "missing_hdr10":
                        trial["video_hdr10"] = True
            if "M4_USB=1" in args and self.error != "missing_usb":
                trial["boot_args"] += " q8b-usb=1"
            trial.update(self.trial_changes)
            (work / "trial.json").write_text(json.dumps(trial))
            (work / "BOOT_XNU.FLAG").write_bytes(b"fixture")
        elif target == "-j4":
            self.assertEqual(args, ("qemu-m4", "m4-slirp"))
            self.rendezvous.wait()
        elif target in ("m4-display-verify", "m4-verify", "m7-verify"):
            self.assertEqual(args, ("M3B_TAG=" + TAG,))
        else:
            self.fail(target)
        if target == self.error:
            raise subprocess.CalledProcessError(2, target)

    def read_data(self):
        self.calls.append("digest")
        self.assertIn("check", self.calls)
        if self.error == "digest":
            raise SystemExit("read error")
        return "a" * 64

    def device(self, action, progress=None, prefetched=None, shutdown=None):
        self.calls.append(action)
        if action == "check":
            self.rendezvous.wait()
        elif action == "run":
            self.assertIsInstance(shutdown, CYCLE["DEVICE"]["BenchShutdown"])
            self.assertEqual(prefetched, ("binding", "a" * 64))
            self.assertIn("connected", self.calls)
            (self.captures / TAG).mkdir(parents=True)
            progress("log", {"tag": TAG}, b"test")
            progress("saved")
        if action == self.error:
            raise SystemExit("rejected")
        return "binding"

    @contextmanager
    def console(self, trial, port, network):
        self.assertEqual(trial["tag"], TAG)
        self.assertTrue(network)
        self.calls.append("connected")
        try:
            yield ()
        finally:
            self.calls.append("closed")

    def monitor(self, *, finished, on_live, guide, on_shutdown):
        if self.guide_mode == "off":
            self.assertIsNone(guide)
        else:
            self.assertEqual(guide.mode, self.guide_mode)
            guide.complete = self.error != "guide"
        on_live(b"[q8b-ui] ws=1 setup=123 frame=300 createerr=6")
        on_live(b"[q8b-ui] ws=1 setup=123 frame=303 createerr=6 acctdone=1")

    def run_setup(self, preflight=False):
        self.cycle("setup", self.params("setup", 300, ""), 4, preflight, self.guide_mode)

    def test_requested_form_must_be_reached_even_when_setup_passes(self):
        self.guide_mode = "form"
        self.error = "guide"
        with self.assertRaisesRegex(ValueError, "自动引导"):
            self.run_setup()
        report = json.loads((self.captures / TAG / "timing.json").read_text())
        self.assertFalse(report["passed"])
        self.assertIn("saved", report["elapsed_s"])

    def test_chooser_target_accepts_a_completed_guide(self):
        self.guide_mode = "chooser"
        self.run_setup()
        report = json.loads((self.captures / TAG / "timing.json").read_text())
        self.assertTrue(report["passed"])

    def test_prepare_joins_both_preflights_without_arming(self):
        self.run_setup(True)
        self.assertCountEqual(self.calls, ["_m4-pack", "-j4", "check"])
        self.assertTrue((self.trial / "trial.json").is_file())

    def test_usb_display_keeps_the_manual_uart_console(self):
        self.cycle("display", self.params("display", 300, "", usb="1"), 4, False)
        self.assertIn("connected", self.calls)
        self.assertEqual(self.calls[-1], "m4-display-verify")

    def test_usb_missing_from_pack_stops_before_preflight(self):
        self.error = "missing_usb"
        with patch.dict(os.environ, {"M4_USB": "1", "M3B_SECONDS": "300"}, clear=True), \
                patch.object(sys, "argv", ["m4-cycle.py", "--preflight"]), patch("os.umask"), \
                self.assertRaisesRegex(SystemExit, "M4_USB"):
            CYCLE["main"]()
        self.assertEqual(self.calls, ["_m4-pack"])
        self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())

    def test_usb_is_opt_in_for_unsnapshotted_display_and_desktop(self):
        self.assertEqual(self.params("display", 180, "")["M4_USB"], 0)
        (self.root / "lab.dbr").touch()
        for goal, seed in (("display", ""), ("desktop", "lab.dbr")):
            config = self.params(goal, 180, seed, usb="1")
            self.assertEqual((config["M4_USB"], config["M4_SESSION"], config["M4_UART"]), (1, "setup", 1))
            for mode in ("save", "restore"):
                self.assertEqual(self.params(goal, 180, seed, snapshot=mode)["M4_SNAPSHOT"], mode)
                with self.assertRaisesRegex(ValueError, "M4_USB"):
                    self.params(goal, 180, seed, snapshot=mode, usb="1")
        for goal in ("setup", "account", "full", "signin"):
            with self.subTest(goal=goal), self.assertRaisesRegex(ValueError, "M4_USB"):
                self.params(goal, 300, "", usb="1")
        with self.assertRaisesRegex(ValueError, "M4_USB"):
            self.params("display", 180, "", usb="2")

    def test_gpu_is_opt_in_for_display_and_desktop_without_snapshots(self):
        self.assertEqual(self.params("display", 180, "")["M5_GPU"], 0)
        for gpu in ("", "-1", "5", "01", "1 2", "true"):
            with self.subTest(gpu=gpu), self.assertRaisesRegex(ValueError, "M5_GPU"):
                self.params("display", 180, "", gpu=gpu)
        for goal in ("setup", "account", "full", "signin"):
            with self.subTest(goal=goal), self.assertRaisesRegex(ValueError, "M5_GPU"):
                self.params(goal, 300, "", gpu="1")
        for snapshot in ("save", "restore"):
            with self.assertRaisesRegex(ValueError, "M5_GPU"):
                self.params("display", 180, "", gpu="2", snapshot=snapshot)

    def test_gpu_display_uses_the_requested_mode_and_display_verifier(self):
        with patch.dict(os.environ, {"M5_GPU": "3", "M3B_SECONDS": "300"}, clear=True), \
                patch.object(sys, "argv", ["m4-cycle.py"]), patch("os.umask"):
            CYCLE["main"]()
        self.assertEqual(json.loads((self.trial / "trial.json").read_bytes())["gpu_mode"], 3)
        self.assertEqual(self.calls[-1], "m4-display-verify")

    def test_dpu_selection_reaches_the_ram_trial_from_the_environment(self):
        (self.root / "lab.dbr").touch()
        for goal, seed in (("display", ""), ("desktop", "lab.dbr")):
            for mode in (None, "1", "2", "3"):
                env = dict(M4_GOAL=goal, M4_RAM_SEED=seed, M3B_SECONDS="300", M5_GPU="4")
                if mode is not None:
                    env["M5_DPU"] = mode
                self.calls.clear()
                with self.subTest(goal=goal, mode=mode), patch.dict(os.environ, env, clear=True), \
                        patch.object(sys, "argv", ["m4-cycle.py", "--preflight"]), patch("os.umask"):
                    CYCLE["main"]()
                    self.assertCountEqual(self.calls, ["_m4-pack", "-j4", "check"])
                    trial = json.loads((self.trial / "trial.json").read_bytes())
                    if mode is None:
                        self.assertNotIn("dpu_mode", trial)
                        self.assertNotIn("q8b-dpu", trial["boot_args"])
                    else:
                        self.assertEqual(trial["dpu_mode"], int(mode))
                        self.assertIn(f"q8b-dpu={mode}", trial["boot_args"].split())

    def test_dpu_requires_native_gpu_and_unsnapshotted_display_or_desktop(self):
        self.assertEqual(self.params("display", 180, "", gpu="4")["M5_DPU"], 0)
        for dpu in ("", "-1", "4", "02", "03", "1 2", "true"):
            with self.subTest(dpu=dpu), self.assertRaisesRegex(ValueError, "M5_DPU"):
                self.params("display", 180, "", gpu="4", dpu=dpu)
        for dpu in ("1", "2", "3"):
            for gpu in ("0", "1", "2", "3"):
                with self.subTest(dpu=dpu, gpu=gpu), self.assertRaisesRegex(ValueError, "M5_DPU"):
                    self.params("display", 180, "", gpu=gpu, dpu=dpu)
            for goal in ("setup", "account", "full", "signin"):
                with self.subTest(dpu=dpu, goal=goal), self.assertRaisesRegex(ValueError, "M5_GPU"):
                    self.params(goal, 300, "", gpu="4", dpu=dpu)
            for snapshot in ("save", "restore"):
                with self.subTest(dpu=dpu, snapshot=snapshot), self.assertRaisesRegex(ValueError, "M5_GPU"):
                    self.params("display", 180, "", gpu="4", dpu=dpu, snapshot=snapshot)

    def test_dpu_mismatch_stops_before_preflight_and_publication(self):
        native = RAM_ARGS + " q8b-login-trace=1 q8b-gpu=4 q8b-metal=2"
        direct = native + " q8b-dpu=2 vmm-hide=WindowServer vsync=60 dpu-scanout=0 gop-hw-vblank=0"
        vblank = native + " q8b-dpu=3 vmm-hide=WindowServer vsync=60 dpu-scanout=0 gop-hw-vblank=1"
        for mode, change in (
                ("0", dict(dpu_mode=0)), ("2", dict(boot_args=direct + " fb-gpu=1")),
                ("0", dict(dpu_mode=2)), ("0", dict(boot_args=direct)),
                ("0", dict(boot_args=native + " gop-hw-vblank=1")),
                ("1", dict(dpu_mode=True)), ("2", dict(dpu_mode=2.0)), ("2", dict(dpu_mode=1)),
                ("2", {}), ("2", dict(boot_args=native)),
                ("2", dict(boot_args=direct.replace("q8b-dpu=2", "q8b-dpu=1"))),
                ("2", dict(boot_args=direct.replace(" vmm-hide=WindowServer", ""))),
                ("2", dict(boot_args=direct.replace("dpu-scanout=0", "dpu-scanout=1"))),
                ("2", dict(boot_args=direct.replace("gop-hw-vblank=0", "gop-hw-vblank=1"))),
                ("3", dict(dpu_mode=2)), ("3", dict(boot_args=direct)),
                ("3", dict(boot_args=vblank + " offline-legacy-transfer=1")),
                ("3", dict(boot_args=vblank.replace("vsync=60", "vsync=30"))),
                ("3", dict(boot_args=vblank.replace("gop-hw-vblank=1", "gop-hw-vblank=0"))),
                ("3", dict(boot_args=vblank.replace("dpu-scanout=0", "dpu-scanout=1")))):
            self.calls.clear()
            self.trial_changes = change
            self.error = None if change else "missing_dpu"
            with self.subTest(mode=mode, change=change), self.assertRaisesRegex(ValueError, "M5_DPU"):
                self.cycle("display", self.params("display", 300, "", gpu="4", dpu=mode), 4, True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())
            self.assertFalse((self.trial / "trial.json").exists())

    def test_motion_selection_reaches_only_the_configured_ram_desktop(self):
        (self.root / "lab.dbr").touch()
        for mode in ("2", "3"):
            env = dict(M4_GOAL="desktop", M4_RAM_SEED="lab.dbr", M5_GPU="4", M5_DPU=mode, M5_MOTION="1")
            self.calls.clear()
            with self.subTest(mode=mode), patch.dict(os.environ, env, clear=True), \
                    patch.object(sys, "argv", ["m4-cycle.py", "--preflight"]), patch("os.umask"):
                CYCLE["main"]()
                self.assertCountEqual(self.calls, ["_m4-pack", "-j4", "check"])
                trial = json.loads((self.trial / "trial.json").read_bytes())
                self.assertIs(trial["motion_test"], True)
                self.assertEqual(trial["dpu_mode"], int(mode))

    def test_motion_rejects_incompatible_selectors(self):
        (self.root / "lab.dbr").touch()
        desktop = dict(goal="desktop", seconds=300, seed="lab.dbr", gpu="4", dpu="3")
        self.assertEqual(self.params(**desktop)["M5_MOTION"], 0)
        for change in (dict(goal="display"), dict(seed=""), dict(gpu="3"), dict(dpu="0"), dict(dpu="1"),
                       dict(snapshot="save"), dict(snapshot="restore")):
            with self.subTest(change=change), self.assertRaises(ValueError):
                self.params(**dict(desktop, **change), motion="1")
        for value in ("", "01", "2", "true", "1 "):
            with self.subTest(value=value), self.assertRaisesRegex(ValueError, "M5_MOTION"):
                self.params(**desktop, motion=value)

    def test_motion_manifest_mismatch_stops_before_preflight_and_publication(self):
        (self.root / "lab.dbr").touch()
        for requested, reported in (("0", True), ("1", None), ("1", False), ("1", 1), ("1", "1"), ("1", True)):
            self.calls.clear()
            self.error = "missing_motion"
            self.trial_changes = {} if reported is None else dict(motion_test=reported)
            config = self.params("desktop", 300, "lab.dbr", gpu="4", dpu="3", motion=requested)
            with self.subTest(requested=requested, reported=reported), self.assertRaisesRegex(ValueError, "M5_MOTION"):
                self.cycle("desktop", config, 4, True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())
            self.assertFalse((self.trial / "trial.json").exists())

    def run_video_4k60(self, **options):
        env = dict(M5_GPU="4", M7_VIDEO="1", M7_4K60="1", M3B_SECONDS="300", **options)
        with (patch.dict(os.environ, env, clear=True), patch.object(sys, "argv", ["m4-cycle.py"]),
              patch("os.umask")):
            CYCLE["main"]()
        trial = json.loads((self.trial / "trial.json").read_bytes())
        self.assertEqual(trial["video_height"], 2160)
        self.assertEqual(self.calls[-2:], ["m4-display-verify", "m7-verify"])
        return trial

    def test_video_4k60_reaches_pack_and_verifies_the_same_trial(self):
        self.assertNotIn("video_hdr10", self.run_video_4k60())

    def test_video_hdr10_reaches_pack_and_verifies_the_same_trial(self):
        self.assertIs(self.run_video_4k60(M7_HDR10="1")["video_hdr10"], True)

    def test_failed_display_still_replays_video_and_fails_cycle(self):
        self.error = "m4-display-verify"
        config = self.params("display", 300, "", gpu="4", video="1", video_4k60="1")
        with self.assertRaises(subprocess.CalledProcessError):
            self.cycle("display", config, 4, False)
        self.assertEqual(self.calls[-2:], ["m4-display-verify", "m7-verify"])

    def test_video_mode_mismatch_stops_before_publication(self):
        default = self.params("display", 300, "", gpu="4", video="1")
        self.assertEqual(default["M7_4K60"], 0)
        for change in (dict(video_frames=599), dict(video_fps=60.0), dict(video_resume=1),
                       dict(video_height=1080), dict(video_fps=None)):
            self.trial_changes = change
            self.calls.clear()
            with self.subTest(change=change), self.assertRaisesRegex(ValueError, "M7_4K60"):
                self.cycle("display", dict(default, M7_4K60=1), 4, True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "trial.json").exists())
        self.trial_changes = dict(video_height=2160, video_frames=600, video_fps=60)
        with self.assertRaisesRegex(ValueError, "M7_4K60"):
            self.cycle("display", default, 4, True)

    def test_video_hdr10_mismatch_stops_before_publication(self):
        config = self.params("display", 300, "", gpu="4", video="1", video_4k60="1")
        self.assertEqual(config["M7_HDR10"], 0)
        self.error = "missing_hdr10"
        for requested, change in ((1, {}), (0, dict(video_hdr10=True)), (1, dict(video_hdr10=1)),
                                  (1, dict(video_hdr10="1")), (0, dict(video_hdr10=False))):
            self.calls.clear()
            self.trial_changes = change
            with self.subTest(requested=requested, change=change), self.assertRaisesRegex(ValueError, "M7_HDR10"):
                self.cycle("display", dict(config, M7_HDR10=requested), 4, True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "trial.json").exists())
            self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())

    def test_gpu_desktop_with_usb_uses_the_desktop_verifier(self):
        (self.root / "lab.dbr").touch()
        self.stats["account_exit_code"] = 17
        config = self.params("desktop", 300, "lab.dbr", gpu="4", usb="1")
        self.cycle("desktop", config, 4, False)
        self.assertEqual(self.calls[-1], "m4-verify")
        self.assertIn("connected", self.calls)

    def test_gpu_mismatch_stops_before_preflight_and_publication(self):
        login = RAM_ARGS + " q8b-login-trace=1 q8b-metal=1"
        for gpu, change in (
                ("0", dict(gpu_mode=0)), ("0", dict(gpu_mode=None)), ("0", dict(boot_args=RAM_ARGS + " q8b-gpu=0")),
                ("0", dict(boot_args=RAM_ARGS + " q8b-metal=2")), ("1", dict(gpu_mode=True)),
                ("1", dict(gpu_mode=1.0)), ("1", dict(gpu_mode="1")), ("1", dict(gpu_mode=2)),
                ("1", dict(boot_args=login)), ("1", dict(boot_args=login + " q8b-gpu=2")),
                ("1", dict(boot_args=login + " q8b-gpu=1 q8b-gpu=1")), ("4", dict(boot_args=login + " q8b-gpu=4")),
                ("2", dict(memory_mib=6144)), ("3", dict(login_log=False)), ("3", {}),
                ("4", dict(metal_shader_test=False)), ("4", dict(metal_device_check=False)),
                ("4", dict(gpu_drain_report=False)),
                ("3", dict(metal_shader_test=True)), ("4", dict(metal_shader_test=1))):
            self.calls.clear()
            self.trial_changes = change
            self.error = None if change else "missing_gpu"
            with self.subTest(gpu=gpu, change=change), self.assertRaisesRegex(ValueError, "M5_GPU"):
                self.cycle("display", self.params("display", 300, "", gpu=gpu), 4, True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())
            self.assertFalse((self.trial / "trial.json").exists())

    def pack_recipe(self, backend, config, target="_m4-pack"):
        return subprocess.run(
            ["make", "--no-print-directory", "-n", target, "M3B_TRIAL_DIR=trial",
             f"Q8B_BACKEND={backend}", *(f"{key}={value}" for key, value in config.items())],
            cwd=ROOT, env={"PATH": os.defpath}, capture_output=True, text=True)

    def pack_commands(self, backend, config):
        result = self.pack_recipe(backend, config)
        self.assertEqual(result.returncode, 0, result.stderr)
        commands = []
        for line in result.stdout.splitlines():
            command = shlex.split(line)
            if backend == "docker":
                self.assertEqual(command[:2], ["docker", "run"])
                self.assertEqual(command[-3:-1], ["bash", "-lc"])
                command = shlex.split(command[-1])
            commands.append(command)
        return commands

    def test_make_passes_usb_inside_the_host_and_docker_bundle_commands(self):
        (self.root / "lab.dbr").touch()
        for backend in ("host", "docker"):
            for goal, seed, usb in (("display", "", "0"), ("display", "", "1"), ("desktop", "lab.dbr", "1")):
                with self.subTest(backend=backend, goal=goal, usb=usb):
                    _, command = self.pack_commands(backend, self.params(goal, 180, seed, usb=usb))
                    self.assertEqual(command[1], "./scripts/lib/m3b_bundle.py")
                    self.assertEqual(command.count("--usb"), int(usb))
                    self.assertIn("--display", command)
                    self.assertIn("--uart", command)
                    self.assertEqual(command[command.index("--session") + 1], "setup")
                    self.assertEqual("--ram-seed" in command, bool(seed))

    def test_make_passes_only_selected_dpu_modes_to_the_bundle(self):
        for backend in ("host", "docker"):
            for mode in ("0", "1", "2", "3"):
                with self.subTest(backend=backend, mode=mode):
                    config = self.params("display", 180, "", gpu="4", dpu=mode)
                    stage, bundle = self.pack_commands(backend, config)
                    self.assertNotIn("--dpu", stage)
                    self.assertEqual(bundle.count("--dpu"), int(mode != "0"))
                    if mode != "0":
                        self.assertEqual(bundle[bundle.index("--dpu") + 1], mode)

    def test_video_make_selects_only_the_requested_ram_variant(self):
        for backend in ("host", "docker"):
            for radio, bt, name in (("0", "probe", "video"), ("1", "probe", "video-radio"),
                                    ("1", "h4", "video-radio-h4")):
                for mode, hdr10, suffix in (("0", "0", ""), ("1", "0", "-4k60"), ("1", "1", "-4k60-hdr10")):
                    with self.subTest(backend=backend, name=name, suffix=suffix):
                        config = self.params("display", 150, "", gpu="4", usb="1", video="1", video_4k60=mode,
                                             video_hdr10=hdr10, radio=radio, lan=radio, bt=bt)
                        stage, bundle = self.pack_commands(backend, config)
                        self.assertEqual(stage[stage.index("--mount-runtime") + 1],
                                         "build/m5/native-runtime/" + name + suffix)
                        self.assertEqual("--lan" in bundle, radio == "1")
                        self.assertIn("--trial-auth", stage)
        config = dict(M7_VIDEO=1, M7_4K60=1, M5_GPU=4)
        for flags in (config, dict(config, M7_HDR10=1)):
            for target in ("m4-pack", "m4-cycle", "m4-preflight", "qemu-m4", "m4-slirp", "m4-display-verify",
                           "m4-verify", "m6-verify", "m7-verify"):
                result = self.pack_recipe("docker", flags, target)
                self.assertEqual(result.returncode, 0, result.stderr)
            for target in ("stage", "esp-image", "release", "qemu-smoke", "m3b-pack", "m4-gop-pack"):
                result = self.pack_recipe("docker", dict(flags, Q8B_CONFIG="q8b_macos27_edl_m5_defconfig"), target)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M7_4K60", result.stderr)
        for video, mode in (("0", "1"), ("1", "2"), ("1", "01"), ("1", "1 "), ("1", "")):
            with self.subTest(video=video, mode=mode), self.assertRaisesRegex(ValueError, "M7_4K60"):
                self.params("display", 150, "", gpu="4", video=video, video_4k60=mode)
            result = self.pack_recipe("docker", dict(config, M7_VIDEO=video, M7_4K60=mode))
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("M7_4K60", result.stderr)

    def test_video_hdr10_requires_a_4k60_ram_trial(self):
        for video, mode, hdr10 in (("0", "1", "1"), ("1", "0", "1"), ("0", "0", "1"), ("1", "1", "2"),
                                   ("1", "1", "01"), ("1", "1", "1 "), ("1", "1", "")):
            with self.subTest(video=video, mode=mode, hdr10=hdr10):
                with self.assertRaisesRegex(ValueError, "M7_HDR10"):
                    self.params("display", 150, "", gpu="4", video=video, video_4k60=mode, video_hdr10=hdr10)
                config = dict(M5_GPU=4, M7_VIDEO=video, M7_4K60=mode, M7_HDR10=hdr10)
                result = self.pack_recipe("docker", config)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M7_HDR10", result.stderr)
                self.assertNotIn("docker run", result.stdout)

    def test_motion_make_selects_matching_native_runtime_and_seed(self):
        (self.root / "lab.dbr").touch()
        for backend in ("host", "docker"):
            for mode, motion, runtime in (("2", "1", "motion"), ("3", "1", "motion"), ("3", "0", "auth")):
                with self.subTest(backend=backend, mode=mode, motion=motion):
                    config = self.params("desktop", 300, "lab.dbr", gpu="4", dpu=mode, motion=motion)
                    stage, bundle = self.pack_commands(backend, config)
                    self.assertEqual(stage[stage.index("--mount-runtime") + 1], "build/m5/native-runtime/" + runtime)
                    self.assertIn("--trial-auth", stage)
                    self.assertEqual(bundle[bundle.index("--ram-seed") + 1], "lab.dbr")
                    self.assertEqual(bundle[bundle.index("--dpu") + 1], mode)
                    self.assertNotIn("--first-install", bundle)

    def test_direct_make_rejects_invalid_motion_before_staging(self):
        (self.root / "lab.dbr").touch()
        config = self.params("desktop", 300, "lab.dbr", gpu="4", dpu="3", motion="1")
        for change in (dict(M5_MOTION=2), dict(M5_MOTION="01"), dict(M5_MOTION="0 1"), dict(M5_MOTION="1 "),
                       dict(M4_GOAL="display"), dict(M5_GPU=3),
                       dict(M5_DPU=0), dict(M5_DPU=1), dict(M4_RAM_SEED=""), dict(M4_SNAPSHOT="save")):
            with self.subTest(change=change):
                result = self.pack_recipe("docker", dict(config, **change))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M5_", result.stderr)
                self.assertNotIn("docker run", result.stdout)

    def test_direct_make_rejects_invalid_dpu_before_staging(self):
        config = self.params("display", 180, "", gpu="4", dpu="3")
        for change in (dict(M5_GPU=0), dict(M5_GPU=3), dict(M5_DPU=4), dict(M5_DPU="03"),
                       dict(M5_DPU="3 "), dict(M5_DPU="2 3"), dict(M5_DPU="")):
            with self.subTest(change=change):
                result = self.pack_recipe("docker", dict(config, **change))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M5_DPU", result.stderr)
                self.assertNotIn("docker run", result.stdout)

    def test_dedicated_native_build_keeps_both_kernel_targets(self):
        recipe = subprocess.run(
            ["make", "--no-print-directory", "-n", "m3b-kernel", "kernel", "m5-runtime",
             "Q8B_CONFIG=q8b_macos27_edl_m5_defconfig", "Q8B_BACKEND=host"],
            cwd=ROOT, env={"PATH": os.defpath}, capture_output=True, text=True, check=True)
        self.assertEqual(recipe.stdout.count("build-m3b.sh"), 2)
        self.assertIn('Q8B_BUILD_ADRENO="0"', recipe.stdout)
        self.assertIn('Q8B_BUILD_ADRENO="1"', recipe.stdout)
        self.assertIn('build-m5-nativemetal.py', recipe.stdout)
        self.assertIn('--gpu "4"', recipe.stdout)
        turnip = self.pack_recipe("host", {"M5_GPU": 3}, "m5-runtime")
        self.assertEqual(turnip.returncode, 0, turnip.stderr)
        self.assertIn("build-m5-turnip.sh", turnip.stdout)
        self.assertIn('--gpu "3"', turnip.stdout)

    def test_make_selects_the_kernel_and_runtime_without_moving_the_qemu_stage(self):
        (self.root / "lab.dbr").touch()
        runtimes = ("build/m4/runtime/auth", "build/m4/runtime/auth", "build/m4/runtime/auth",
                    "build/m5/turnip-runtime/auth", "build/m5/native-runtime/auth")
        for backend in ("host", "docker"):
            for gpu, runtime in enumerate(runtimes):
                with self.subTest(backend=backend, gpu=gpu):
                    goal, seed = ("desktop", "lab.dbr") if gpu == 4 else ("display", "")
                    config = self.params(goal, 180, seed, usb="1", gpu=str(gpu))
                    if not gpu:
                        del config["M5_GPU"]
                    stage, bundle = self.pack_commands(backend, config)
                    self.assertEqual(stage[stage.index("--profile") + 1], "m3b-resume")
                    self.assertEqual(stage[stage.index("--boot-mode") + 1], "oneshot")
                    self.assertEqual(stage[stage.index("--out-dir") + 1], "build/m3b/m3b-resume")
                    self.assertEqual(stage[stage.index("--mount-runtime") + 1], runtime)
                    self.assertIn("--trial-auth", stage)
                    self.assertEqual(stage.count("--adreno-kernel"), int(bool(gpu)))
                    self.assertIn("build/m3b/m3b-resume", bundle)
                    self.assertIn("--usb", bundle)
                    self.assertEqual(bundle[bundle.index("--trace") + 1], "auth")
                    self.assertEqual(bundle.count("--gpu"), int(bool(gpu)))
                    if gpu:
                        self.assertEqual(bundle[bundle.index("--gpu") + 1], str(gpu))

    def test_direct_make_rejects_invalid_gpu_before_staging(self):
        config = self.params("display", 180, "", gpu="1")
        for target in ("_m3b-pack", "_m4-gop-pack"):
            with self.subTest(target=target):
                result = self.pack_recipe("host", config, target)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M5_GPU", result.stderr)
                self.assertNotIn("stage-payload.sh", result.stdout)
        for change in (dict(M5_GPU=""), dict(M5_GPU="1 2"), dict(M5_GPU=5), dict(M5_GPU="01"), dict(M5_GPU="3 "),
                       dict(M4_SESSION="signin"), dict(M4_TRACE="login"), dict(M4_UART=0),
                       dict(M4_MEMORY_MIB=6144), dict(M4_GOAL="account"), dict(M4_GOAL="desktop"),
                       dict(M4_SNAPSHOT="restore")):
            with self.subTest(change=change):
                result = self.pack_recipe("docker", dict(config, **change))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M5_GPU", result.stderr)
                self.assertNotIn("docker run", result.stdout)

    def test_direct_make_rejects_incompatible_usb_before_docker_staging(self):
        config = self.params("display", 180, "", usb="1")
        for change in (dict(M4_USB=2), dict(M4_SESSION="persistent"), dict(M4_UART=0),
                       dict(M4_GOAL="account"), dict(M4_SNAPSHOT="save")):
            with self.subTest(change=change):
                result = self.pack_recipe("docker", dict(config, **change))
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("M4_USB", result.stderr)
                self.assertNotIn("docker run", result.stdout)

    def test_unexpected_ram_layout_or_digest_stops_before_device_access(self):
        for setting, value in (("M4_EXPECT_LAYOUT", "group"), ("M4_EXPECT_SEED_SHA256", "e" * 64)):
            self.calls.clear()
            with patch.dict("os.environ", {setting: value}), self.assertRaisesRegex(ValueError, setting):
                self.run_setup(True)
            self.assertEqual(self.calls, ["_m4-pack"])
            self.assertFalse((self.trial / "BOOT_XNU.FLAG").exists())

    def test_automatic_power_is_bound_to_the_lab_pair(self):
        serial = CYCLE["DEVICE"]["BENCH_SERIAL"]
        with patch.dict(self.cycle.__globals__, DEVICE=CYCLE["DEVICE"]):
            CYCLE["check_bench"](serial, "3")
            for pair in (("other", "3"), (serial, "4"), (serial, "")):
                with self.subTest(pair=pair), self.assertRaises(ValueError):
                    CYCLE["check_bench"](*pair)

    def test_closed_progress_pipe_cannot_interrupt_a_power_cycle(self):
        class Pipe:
            def write(self, text):
                raise BrokenPipeError()

            def flush(self):
                raise BrokenPipeError()

        for close in ("write", "flush"):
            stream = CYCLE["BenchOutput"](Pipe())
            if close == "flush":
                stream.flush()
            print("progress", file=stream, flush=True)
            self.assertIsNone(stream.stream)

    def test_shutdown_events_only_count_in_the_first_poweroff_window(self):
        timing = CYCLE["Timing"]()
        timing.shutdown("linux_sync")
        timing.record("poweroff")
        timing.shutdown("linux_shutdown")
        timing.record("power_on")
        timing.shutdown("stop_timeout")
        self.assertEqual(list(timing.times), ["poweroff", "linux_shutdown", "power_on"])

    def test_timing_publish_does_not_replace_a_previous_capture(self):
        self.run_setup()
        directory = self.captures / TAG
        previous = (directory / "timing.json").read_bytes()
        with self.assertRaises(FileExistsError):
            CYCLE["Timing"]().save(TAG, "display", False)
        self.assertEqual(list(directory.iterdir()), [directory / "timing.json"])
        self.assertEqual((directory / "timing.json").read_bytes(), previous)

    def test_replay_separates_optional_host_timings_from_guest_seconds(self):
        read = REPLAY["host_timing"]
        self.enterContext(patch.dict(read.__globals__, CAPTURES=self.captures))
        self.assertIsNone(read(TAG))
        path = self.captures / TAG / "timing.json"
        path.parent.mkdir(parents=True)
        times = dict(packed=7, preflight=20, published=24, poweroff=24.1, usb_gone=27.5,
                     uart=40, adb=215.3, log=217, saved=228.9, finished=230)
        report = dict(tag=TAG, goal="display", passed=True, elapsed_s=times)
        path.write_text(json.dumps(report))
        result = read(TAG)
        self.assertEqual((result["total_s"], result["capture_s"], result["shutdown_s"]), (230, 13.6, 3.4))
        for change in (dict(tag="m3b-ff00ff00"), dict(passed=1), dict(elapsed_s=dict(times, adb=250)),
                       dict(elapsed_s={"finished": 70}), dict(elapsed_s=dict(times, uart=float("nan")))):
            path.write_text(json.dumps(dict(report, **change)))
            with self.assertRaises(ValueError):
                read(TAG)

    def test_failure_at_either_preflight_never_arms(self):
        for self.error in ("check", "-j4", "digest"):
            with self.subTest(self.error), self.assertRaises((SystemExit, subprocess.CalledProcessError)):
                self.run_setup()
            self.assertNotIn("run", self.calls)
            self.rendezvous.reset()

    def test_preflight_digest_is_scoped_to_one_board_state_and_payload(self):
        device = CYCLE["DEVICE"]
        info = dict(tag=TAG, sha256="1" * 64, boot_id="one", esp_before="2" * 64)
        binding = device["store_binding"](info, b"header")
        prefetched = (binding, "a" * 64)
        self.assertEqual(device["before_digest"](info, b"header", prefetched), "a" * 64)
        for key in info:
            with self.subTest(key=key), self.assertRaises(SystemExit):
                device["before_digest"](dict(info, **{key: "different"}), b"header", prefetched)
        with self.assertRaises(SystemExit):
            device["before_digest"](info, b"different", prefetched)
        with self.assertRaises(SystemExit):
            device["before_digest"](info, b"header", (binding, "invalid"))

    def test_cycle_closes_console_and_verifies_its_own_tag(self):
        self.run_setup()
        self.assertIn("closed", self.calls)
        self.assertEqual(self.calls[-1], "m4-display-verify")
        report = json.loads((self.captures / TAG / "timing.json").read_text())
        self.assertTrue(report["passed"])
        self.assertLessEqual(report["elapsed_s"]["log"], report["elapsed_s"]["saved"])
        self.assertEqual(self.output.getvalue().count("] createerr"), 1)

    def test_goal_failure_retains_stage_timings(self):
        self.stats["setup_stable_s"] = None
        with self.assertRaises(ValueError):
            self.run_setup()
        report = json.loads((self.captures / TAG / "timing.json").read_text())
        self.assertFalse(report["passed"])

    def test_ordinary_directory_success_cannot_hide_failure(self):
        for key in ("apfs_create_err6_count", "other_apfs_create_errno", "apfs_get_err6_count",
                    "other_apfs_get_errno", "other_login_failure_kind",
                    "od_unlock_write_error_s", "od_unlock_read_error_s", "od5103_s", "pam9_s"):
            with self.subTest(key), self.assertRaises(ValueError):
                CYCLE["check_goal"]("account", dict(self.stats, **{key: 1}))

    def test_profile_bounds_and_seed_isolation(self):
        seed = "dl/q8b-m3b/early.dbr"
        with patch.object(Path, "is_file", return_value=True):
            short = self.params("display", 120, seed)
        self.assertEqual(short["M4_SESSION"], "setup")
        self.assertEqual(short["M4_RAM_FIRST_INSTALL"], 1)
        self.assertEqual(short["M4_TRACE"], "auth")
        self.assertEqual(self.params("signin", 300, "")["M4_SESSION"], "signin")
        for goal, seconds, seed in (("display", 99, ""), ("setup", 841, ""), ("account", 1441, ""),
                                    ("signin", 300, "other"), ("desktop", 300, ""),
                                    ("desktop", 300, "../other")):
            with self.subTest(goal), self.assertRaises(ValueError):
                self.params(goal, seconds, seed)

    def test_replay_deduplicates_and_rejects_ambiguous_tags(self):
        self.assertEqual(REPLAY["select_tags"]([TAG, TAG]), [TAG])
        with self.assertRaises(ValueError):
            REPLAY["select_tags"]([TAG, "../bad"])
