"""Exercise the actual M4 shutdown decision, with no hardware or wall-clock waits."""
from contextlib import redirect_stdout
import io
from pathlib import Path
import runpy
import shlex
import subprocess
import unittest
from unittest.mock import Mock, patch

ROOT = Path(__file__).resolve().parents[2]
DEVICE = runpy.run_path(str(ROOT / "scripts/40-deploy/dualboot-trial-device.py"))
TAG = "q8b-01234567"
LOCATION = 42
INFO = dict(boot_id="before", tag=TAG, boot_args="autoreset=150")
BOARD = {LOCATION: {"USB Serial Number": DEVICE["ADB"][-1]}}


class BenchShutdownTests(unittest.TestCase):
    def setUp(self):
        self.enterContext(redirect_stdout(io.StringIO()))
        self.clock = 0
        self.usb = Mock(side_effect=[{}, {}, {}, BOARD])
        self.power = Mock()
        self.shutdown = DEVICE["BenchShutdown"](None)
        self.enterContext(patch.object(self.shutdown.restarted, "wait", side_effect=self.delay))
        self.device = DEVICE["cold_boot"]
        self.inventory = b"List of devices attached\n\n"
        self.events = ["usb_stopped", "kernel_poweroff"]
        self.calls = []
        self.enterContext(patch.dict(
            self.device.__globals__, usb_devices=self.usb, power=self.power, shell=self.shell,
            time=Mock(monotonic=lambda: self.clock, sleep=self.delay),
            subprocess=Mock(run=self.adb)))

    def delay(self, duration):
        self.clock += duration

    def shell(self, cmd, **kwargs):
        self.calls.append(cmd)
        if cmd.startswith("cat /sys/class/tty/"):
            return "ttyMSM0"
        if cmd.startswith("printf "):
            self.shutdown.observe("bench_ready")
        if cmd.startswith("cat /proc/"):
            return "before"
        if cmd.startswith("efibootmgr"):
            return "BootNext: 000A"
        if cmd.startswith("sync && "):
            args = shlex.split(cmd)
            self.assertIn("--unit=q8b-" + TAG, args)
            self.assertIn("--collect", args)
            self.assertIn("--on-active=1s", args)
            self.assertIn("systemctl stop usbmoded.service", args[-1])
            self.assertTrue(args[-1].endswith("exec systemctl --no-block poweroff"))
            for event in self.events:
                self.shutdown.observe(event)
        return ""

    def adb(self, command, **kwargs):
        if command == ["adb", "devices"]:
            self.assertTrue(kwargs["check"])
            return subprocess.CompletedProcess(command, 0, stdout=self.inventory)
        self.assertEqual(command, DEVICE["ADB"] + ["get-state"])
        return subprocess.CompletedProcess(command, 0, stdout=b"device\n")

    def boot(self):
        self.shutdown.check_link(TAG)
        self.device(INFO, "url", "session", 3, LOCATION, shutdown=self.shutdown)

    def test_normal_exit_and_early_usb_disconnect(self):
        self.boot()
        self.power.cycle.assert_called_once_with("url", "session", 3, 5)
        self.assertEqual(self.clock, 5)
        self.assertEqual(self.usb.call_count, 4)

    def test_no_terminal_signal_or_wrong_order_retains_supply(self):
        self.shutdown.observe("kernel_poweroff")
        self.events = ["kernel_poweroff", "usb_stopped", "linux_poweroff"]
        with patch.object(self.shutdown.powered_down, "wait", return_value=False), self.assertRaises(SystemExit):
            self.boot()
        self.assertFalse(self.shutdown.powered_down.is_set())
        self.power.cycle.assert_not_called()

    def test_firmware_restarted_retains_supply_and_waits_for_recovery(self):
        self.events.append("firmware_restart")
        self.usb.side_effect = [{}, BOARD]
        self.boot()
        self.assertEqual(self.usb.call_count, 2)
        self.power.cycle.assert_not_called()

    def test_firmware_restarts_in_the_stable_interval(self):
        self.shutdown.restarted.wait.side_effect = lambda timeout: True
        self.usb.side_effect = [{}, {}, BOARD]
        self.boot()
        self.assertEqual(self.usb.call_count, 3)
        self.power.cycle.assert_not_called()

    def test_usb_returns_during_stable_interval(self):
        self.usb.side_effect = [{}, {}, BOARD]
        with self.assertRaises(SystemExit):
            self.boot()
        self.power.cycle.assert_not_called()

    def test_failed_adb_inventory_retains_supply(self):
        self.inventory = b""
        with self.assertRaises(SystemExit):
            self.boot()
        self.power.cycle.assert_not_called()

    def test_adb_still_lists_the_board(self):
        self.inventory = b"List of devices attached\n" + DEVICE["ADB"][-1].encode() + b"\toffline\n"
        with self.assertRaises(SystemExit):
            self.boot()
        self.power.cycle.assert_not_called()

    def test_missing_link_and_mismatched_tag_reject_submission(self):
        with patch.object(self.shutdown.ready, "wait", return_value=False), self.assertRaises(SystemExit):
            self.shutdown.check_link(TAG)
        self.shutdown.check_link(TAG)
        with self.assertRaises(SystemExit):
            self.shutdown.request("q8b-ffffffff")
        self.assertFalse(any(cmd.startswith("sync && ") for cmd in self.calls))
