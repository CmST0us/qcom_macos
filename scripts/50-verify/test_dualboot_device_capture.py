"""Exercise the shipped Data reader and capture orchestration with synthetic host data."""
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout
import hashlib
from io import BytesIO, StringIO
import json
import os
from pathlib import Path
import runpy
import shlex
import struct
import subprocess
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
with patch.object(sys, "path", sys.path.copy()):
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    from test_two_boot_signin_verify import trial

    with patch.dict(sys.modules, power=object()), patch.object(os, "environ", {}):
        DEVICE = runpy.run_path(str(ROOT / "scripts/40-deploy/dualboot-trial-device.py"))

BLOCK = DEVICE["BLOCK"]
STORE_DIGEST = DEVICE["store_digest"]
CAPTURE = DEVICE["capture"]


class StoreDigestTests(unittest.TestCase):
    def setUp(self):
        self.enterContext(redirect_stdout(StringIO()))
        self.stream = self.enterContext(BytesIO())
        self.stream.write(b"P" * BLOCK)
        self.output = StringIO()

    def digest(self, length):
        def shell(command, timeout):
            # Check the full production extent, then run the same -c program on a small one.
            python, flag, program, offset, count = shlex.split(command)
            self.assertEqual((python, flag), ("python3", "-c"))
            self.assertEqual(int(offset), (DEVICE["STORE"] - DEVICE["USER_FIRST"]) * BLOCK)
            self.assertEqual(int(count), (DEVICE["STORE_LIMIT"] - DEVICE["STORE"]) * BLOCK)
            device_open = Mock(return_value=self.stream)
            with patch.object(sys, "argv", [flag, str(BLOCK), str(length)]), redirect_stdout(self.output):
                exec(program, {"open": device_open})
            device_open.assert_called_once_with("/dev/sda3", "rb", buffering=0)
            return self.output.getvalue().strip()

        self.stream.seek(0)
        with patch.dict(STORE_DIGEST.__globals__, shell=shell, subprocess=None):
            return STORE_DIGEST()

    def test_prefetch_overlaps_hash_and_preserves_extent_order_across_partial_read(self):
        chunk = 4 << 20
        payload = b"A" * chunk + b"B" * BLOCK + b"C" * BLOCK
        self.stream.write(payload + b"outside")
        read = self.stream.read
        digest = hashlib.sha256()
        owner = threading.current_thread()
        readers = set()
        overlap = threading.Barrier(2, timeout=4)
        requests = []

        def read_part(size):
            readers.add(threading.current_thread())
            requests.append(size)
            if len(requests) > 1:
                overlap.wait()
                size = min(BLOCK, size)
            return read(size)

        def update(data):
            self.assertIs(threading.current_thread(), owner)
            if not data.startswith(b"C"):
                overlap.wait()
            digest.update(data)

        self.stream.read = read_part
        observed = SimpleNamespace(update=update, hexdigest=digest.hexdigest)
        with patch.object(hashlib, "sha256", return_value=observed):
            actual = self.digest(len(payload))
        self.assertEqual(actual, hashlib.sha256(payload).hexdigest())
        self.assertEqual(requests, [chunk, 2 * BLOCK, BLOCK])
        self.assertEqual(len(readers), 1)
        self.assertFalse(readers.pop().is_alive())
        self.assertTrue(self.stream.closed)

    def test_eof_one_byte_early_cannot_emit_a_digest(self):
        self.stream.write(b"A" * (BLOCK - 1))
        with self.assertRaisesRegex(SystemExit, "Short Data read"):
            self.digest(BLOCK)
        self.assertEqual(self.output.getvalue(), "")
        self.assertTrue(self.stream.closed)

    def test_prefetched_read_error_reaches_caller(self):
        error = OSError("Data read failed")
        self.stream.read = Mock(side_effect=[b"A" * BLOCK, error])
        with self.assertRaises(OSError) as raised:
            self.digest(2 * BLOCK)
        self.assertIs(raised.exception, error)
        self.assertEqual(self.output.getvalue(), "")
        self.assertTrue(self.stream.closed)

    def test_host_rejects_extra_output(self):
        with patch.dict(STORE_DIGEST.__globals__, shell=Mock(return_value="a" * 64 + "\nerror")):
            with self.assertRaisesRegex(SystemExit, "Invalid Data digest"):
                STORE_DIGEST()


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.enterContext(redirect_stdout(StringIO()))
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.events = []
        self.started = threading.Event()
        self.release = threading.Event()
        self.worker = None
        self.data_error = None
        self.data = hashlib.sha256(b"Data").hexdigest()
        self.armed = dict(tag="q8b-12345678", ram_trial="setup", boot_id="original",
                          boot_before="boot", crc32="12345678", seed_identity="a" * 64,
                          boot_args="q8b-ram=1 data-persist=0 vm_compressor=2", store_before=self.data)
        self.before = hashlib.sha256(b"before").hexdigest()
        self.after = hashlib.sha256(b"after").hexdigest()
        (self.root / (self.before + ".img")).write_bytes(b"before")
        self.image = b"after"
        self.enterContext(patch.dict(
            CAPTURE.__globals__, TOP=self.root, BACKUPS=self.root, shell=self.shell,
            os=SimpleNamespace(link=os.link, environ={}),
            subprocess=SimpleNamespace(run=self.transfer), read_blocks=Mock(side_effect=[b"early", b"window"]),
            capture_display=self.display))

    def shell(self, command, timeout=None):
        if command == "cat /proc/sys/kernel/random/boot_id":
            return "rebooted"
        if command == "sha256sum /dev/sda1":
            return self.after
        self.assertTrue(command.startswith("python3 -c "))
        self.assertIn("log", self.events)
        self.worker = threading.current_thread()
        self.started.set()
        if not self.release.wait(4):
            raise AssertionError("ESP did not finish while Data was in flight")
        if self.data_error:
            raise self.data_error
        return self.data

    def transfer(self, args, *, stdout=None, **options):
        # Only the external transfers are synthetic. Exercise ESP hashing,
        # snapshot publication, comparison and log extraction on real files.
        if stdout is not None:
            self.assertEqual(args[-2:], ["exec-out", "cat /dev/sda1"])
            if "store_before" in self.armed:
                self.assertTrue(self.started.wait(4), "ESP ran before Data started")
            self.events.append("backup")
            stdout.write(self.image)
            return
        self.assertEqual(args[:3], ["mcopy", "-s", "-i"])
        image = args[3].read_bytes()
        self.events.append(image.decode())
        tree = Path(args[-1]) / "EFI/Q8B"
        tree.mkdir(parents=True)
        (tree / "Q8BStart.efi").write_bytes(b"loader")
        if image == b"after":
            clock = "Q8B RTC: unavailable\n" if self.armed.get("login_trace") else ""
            (tree / "XNU_PREBOOT.LOG").write_text(
                f"QFB2 id=0x{self.armed['tag'][4:]}\nVerified QFB2 crc32=0x12345678\n"
                f"QFD3 restored kernel blocks=1\n{clock}BootArgs: {self.armed['boot_args']}\n")

    def progress(self, stage, *args):
        if self.manifest.exists():
            self.events.append("published")
        self.events.append(stage)
        if stage == "esp_read":
            self.release.set()

    def display(self, out, armed, window):
        self.assertFalse(self.worker.is_alive())
        self.events.append("display")

    def capture(self):
        self.armed.update(esp_before=self.before, loader_sha256=hashlib.sha256(b"loader").hexdigest())
        self.manifest = self.root / "out/hardware-captures" / self.armed["tag"] / "trial.json"
        header = bytearray((1 + DEVICE["BITMAP"]) * BLOCK)
        struct.pack_into("<8sIIQ32sI", header, 0, b"SHNGDATA", 1, 64, DEVICE["PAGES"],
                         bytes.fromhex(self.armed["seed_identity"]), 1)
        struct.pack_into("<I", header, 60, zlib.crc32(header[:60]))
        header[BLOCK] = 1
        CAPTURE(self.armed, self.armed["boot_before"], header, progress=self.progress)
        return json.loads(self.manifest.read_text())

    def test_ram_capture_overlaps_and_joins_both_reads(self):
        result = self.capture()
        self.assertEqual(self.events, ["log", "backup", "before", "after", "esp_read", "data_checked"])
        self.assertFalse(self.worker.is_alive())
        self.assertEqual(result["store_after"], self.data)
        self.assertEqual(result["esp_after"], self.after)
        self.assertEqual(result["changed"], ["efi/q8b/xnu_preboot.log"])

    def test_login_allows_data_changes_and_joins_before_display(self):
        self.armed = trial(0)
        for key in ("store_after", "boot_after", "boot_id_after", "changed"):
            del self.armed[key]
        result = self.capture()
        self.assertNotEqual(result["store_before"], result["store_after"])
        self.assertEqual(result["store_after"], self.data)
        self.assertEqual(self.events[-3:], ["esp_read", "data_checked", "display"])

    def test_ordinary_capture_skips_data(self):
        del self.armed["ram_trial"], self.armed["store_before"]
        self.armed["boot_args"] = "data-persist=2"
        result = self.capture()
        self.assertIsNone(self.worker)
        self.assertNotIn("store_after", result)
        self.assertEqual(self.events, ["log", "backup", "before", "after", "esp_read"])

    def test_ram_change_prevents_publication(self):
        self.armed["store_before"] = "0" * 64
        with self.assertRaisesRegex(SystemExit, "Persistent Data changed"):
            self.capture()
        self.assertNotIn("data_checked", self.events)
        self.assertFalse(self.manifest.exists())

    def test_simultaneous_failures_retain_both_causes(self):
        self.image = b"afte"
        self.release.set()
        self.data_error = OSError("synthetic Data read failure")
        with self.assertRaisesRegex(SystemExit, "ESP backup mismatch") as raised:
            self.capture()
        self.assertIs(raised.exception.__cause__, self.data_error)
        self.assertFalse(self.worker.is_alive())
        self.assertFalse(self.manifest.exists())

    def test_data_failure_propagates_after_esp_read(self):
        self.data_error = subprocess.CalledProcessError(1, "synthetic Data read")
        with self.assertRaises(subprocess.CalledProcessError) as raised:
            self.capture()
        self.assertIs(raised.exception, self.data_error)
        self.assertEqual(self.events, ["log", "backup", "before", "after", "esp_read"])
        self.assertFalse(self.worker.is_alive())
        self.assertNotIn("store_after", self.armed)
        self.assertFalse(self.manifest.exists())

    def test_short_esp_backup_joins_outstanding_data_before_raising(self):
        # Keep Data in flight until the failing ESP path enters executor shutdown.
        class ObservedPool(ThreadPoolExecutor):
            def shutdown(pool, wait=True, **options):
                self.events.append(("shutdown", wait))
                self.release.set()
                super().shutdown(wait=wait, **options)

        self.image = b"afte"
        with patch.dict(CAPTURE.__globals__, ThreadPoolExecutor=ObservedPool):
            with self.assertRaisesRegex(SystemExit, "ESP backup mismatch"):
                self.capture()
        self.assertFalse(self.worker.is_alive())
        self.assertEqual(self.events, ["log", "backup", ("shutdown", True)])
        self.assertFalse((self.root / (self.after + ".img")).exists())
        self.assertFalse(self.manifest.exists())


if __name__ == "__main__":
    unittest.main()
