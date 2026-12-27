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


class CycleTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.trial = self.root / "trial"
        self.captures = self.root / "captures"
        self.calls = []
        self.output = self.enterContext(redirect_stdout(io.StringIO()))
        self.rendezvous = threading.Barrier(2, timeout=4)
        self.cycle = CYCLE["cycle"]
        self.params = CYCLE["parameters"]
        self.stats = dict(account_exit_code=0, od5103_s=None, pam9_s=None, apfs_create_err6_count=0,
                          od_unlock_write_error_s=None, setup_stable_s=157)
        self.enterContext(patch.dict(
            self.cycle.__globals__, ROOT=self.root, TRIAL=self.trial, CAPTURES=self.captures,
            make=self.make, DEVICE={"execute": self.device, "store_digest": self.read_data,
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
            trial = dict(tag=TAG, profile="m3b-resume", delta_format="QFD3",
                         ram_trial="setup", boot_args="autoreset=300 q8b-ram=1 data-persist=0 q8b-uart=1 q8b-hid=1",
                         uart_ethernet=True,
                         shot_stats=True, live_progress=True)
            if "M4_USB=1" in args and self.error != "missing_usb":
                trial["boot_args"] += " q8b-usb=1"
            (work / "trial.json").write_text(json.dumps(trial))
            (work / "BOOT_XNU.FLAG").write_bytes(b"fixture")
        elif target == "-j4":
            self.assertEqual(args, ("qemu-m4", "m4-slirp"))
            self.rendezvous.wait()
        elif target == "m4-display-verify":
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

    def pack_recipe(self, backend, config):
        return subprocess.run(
            ["make", "--no-print-directory", "-n", "_m4-pack", "M3B_TRIAL_DIR=trial",
             f"Q8B_BACKEND={backend}", *(f"{key}={value}" for key, value in config.items())],
            cwd=ROOT, env={"PATH": os.defpath}, capture_output=True, text=True)

    def test_make_passes_usb_inside_the_host_and_docker_bundle_commands(self):
        (self.root / "lab.dbr").touch()
        for backend in ("host", "docker"):
            for goal, seed, usb in (("display", "", "0"), ("display", "", "1"), ("desktop", "lab.dbr", "1")):
                with self.subTest(backend=backend, goal=goal, usb=usb):
                    result = self.pack_recipe(backend, self.params(goal, 180, seed, usb=usb))
                    self.assertEqual(result.returncode, 0, result.stderr)
                    command = shlex.split(result.stdout.splitlines()[-1])
                    if backend == "docker":
                        self.assertEqual(command[:2], ["docker", "run"])
                        self.assertEqual(command[-3:-1], ["bash", "-lc"])
                        command = shlex.split(command[-1])
                    self.assertEqual(command[1], "./scripts/lib/m3b_bundle.py")
                    self.assertEqual(command.count("--usb"), int(usb))
                    self.assertIn("--display", command)
                    self.assertIn("--uart", command)
                    self.assertEqual(command[command.index("--session") + 1], "setup")
                    self.assertEqual("--ram-seed" in command, bool(seed))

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
