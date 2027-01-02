"""仅用本地 Python 替身验证 BLE 外设管道、回收和回执。"""
from pathlib import Path
import signal
from subprocess import DEVNULL, Popen
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import ble_host_peer  # noqa: E402


TAG = "q8b-01abcdef"
READY = b"QCOM_MACOS_BLE_PEER READY\n"
READ = b"QCOM_MACOS_BLE_PEER READ\n"
PASS = b"QCOM_MACOS_BLE_PEER PASS\n"
RECEIPT = (b"Q8B q8b-01abcdef QCOM_MACOS_BLE_PEER READY\n"
           b"Q8B q8b-01abcdef QCOM_MACOS_BLE_PEER READ\n"
           b"Q8B q8b-01abcdef QCOM_MACOS_BLE_PEER PASS\n"
           b"Q8B q8b-01abcdef EXIT 0\n")


class BlePeerTests(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.directory = self.root / "out/hardware-captures" / TAG
        self.log = self.directory / "ble-peer.log"
        self.script = f"os.write(1, {READY + READ + PASS!r})"
        launcher = patch.object(ble_host_peer.subprocess, "Popen", side_effect=self.spawn)
        self.launch = launcher.start()
        self.addCleanup(launcher.stop)

    def spawn(self, command, **options):
        self.assertEqual(Path(command[0]), self.root / "build/radio/QcomMacosBLEPeer")
        self.assertEqual(command[1], "--timeout")
        self.assertEqual(len(command), 3)
        self.assertGreaterEqual(int(command[2]), 300 + 150 + 120)
        self.assertLessEqual(int(command[2]), 3600)
        self.assertEqual(options["stdin"], DEVNULL)
        source = "import os, signal, sys, time\n" + self.script
        self.child = Popen([sys.executable, "-IBS", "-c", source, str(self.directory)], **options)
        self.addCleanup(self.check_reaped, self.child)
        return self.child

    def check_reaped(self, child):
        try:
            self.assertIsNotNone(child.returncode)
            self.assertTrue(child.stdout.closed)
        finally:
            if child.poll() is None:
                child.kill()
                child.wait()
            child.stdout.close()

    def peer(self, tag=TAG, seconds=300):
        return ble_host_peer.ble_peer(self.root, self.directory, tag, seconds)

    def test_fragmented_ready_then_recovery_creates_directory(self):
        self.script = f"""
os.write(1, {READY[:-1]!r})
time.sleep(0.02)
os.write(1, b'\\n')
while not os.path.isdir(sys.argv[1]):
    time.sleep(0.01)
os.write(1, {READ + PASS!r})
"""
        with self.peer():
            self.assertFalse(self.directory.exists())
            self.directory.mkdir(parents=True)
            self.assertFalse(self.log.exists())
        self.assertEqual(self.log.read_bytes(), RECEIPT)
        self.assertEqual(list(self.directory.iterdir()), [self.log])

    def test_coalesced_output_and_late_directory_creation(self):
        with self.peer():
            self.assertFalse(self.directory.exists())
        self.assertEqual(self.log.read_bytes(), RECEIPT)

    def test_invalid_tag_directory_or_duration_prevents_launch(self):
        for tag in (None, "q8b-01ABCDEf", "q8b-01abcdef\n", "q8b-1234567", "../" + TAG):
            directory = self.directory.parent / str(tag)
            with self.subTest(tag=tag), self.assertRaises(ValueError):
                with ble_host_peer.ble_peer(self.root, directory, tag, 300):
                    self.fail("标签无效")
        for options in ({"tag": "q8b-12345678"}, {"seconds": 0}, {"seconds": True},
                        {"seconds": 3.5}, {"seconds": 3600}):
            with self.subTest(options=options), self.assertRaises(ValueError):
                with self.peer(**options):
                    self.fail("目录或时长无效")
        self.launch.assert_not_called()

    def test_rejects_old_receipt_and_dangling_link_before_launch(self):
        self.directory.mkdir(parents=True)
        self.log.write_bytes(RECEIPT)
        with self.assertRaises(ValueError), self.peer():
            self.fail("已有回执")
        self.assertEqual(self.log.read_bytes(), RECEIPT)
        self.log.unlink()
        self.log.symlink_to("missing")
        with self.assertRaises(ValueError), self.peer():
            self.fail("已有软链")
        self.launch.assert_not_called()

    def test_directory_cannot_redirect_the_receipt_before_or_during_recovery(self):
        self.directory.parent.mkdir(parents=True)
        other = self.directory.with_name("q8b-12345678")
        other.mkdir()
        self.directory.symlink_to(other.name)
        with self.assertRaises(ValueError), self.peer():
            self.fail("采集目录指向另一轮")
        self.launch.assert_not_called()
        self.directory.unlink()
        with self.assertRaises(ValueError), self.peer():
            self.directory.symlink_to(other.name)
        self.assertEqual(list(other.iterdir()), [])

    def test_missing_executable(self):
        self.launch.side_effect = FileNotFoundError()
        with self.assertRaises(ValueError), self.peer():
            self.fail("外设启动失败")
        self.assertFalse(self.directory.exists())

    def test_ready_must_be_the_first_complete_line(self):
        for data in (b"", READY[:-1], b"noise\n" + READY, READY.replace(b"\n", b"\r\n"), READ):
            self.script = f"os.write(1, {data!r})"
            with self.subTest(data=data), self.assertRaises(ValueError), self.peer():
                self.fail("未收到首行 READY")
        self.assertFalse(self.directory.exists())

    def test_partial_line_cannot_extend_startup_deadline(self):
        self.script = f"os.write(1, {READY[:-1]!r})\ntime.sleep(5)"
        with patch.object(ble_host_peer, "_READY_TIMEOUT", 0.3), self.assertRaisesRegex(ValueError, "超时"):
            with self.peer():
                self.fail("缺少 LF")
        self.assertEqual(self.child.returncode, -signal.SIGTERM)
        self.assertFalse(self.directory.exists())

    def test_requires_exact_tail_and_zero_exit(self):
        for tail, code in ((b"", 0), (READ, 0), (PASS, 0), (PASS + READ, 0), (READ * 2 + PASS, 0),
                           (READ + PASS[:-1], 0), (READ + PASS + b"\n", 0), (READ + PASS + b"\xff", 0),
                           (READ + PASS, 77)):
            self.script = f"os.write(1, {READY + tail!r})\nsys.exit({code})"
            with self.subTest(tail=tail, code=code), self.assertRaises(ValueError), self.peer():
                pass
            self.assertFalse(self.log.exists())

    def test_hung_peer_after_pass_requires_kill(self):
        self.script = "signal.signal(signal.SIGTERM, signal.SIG_IGN)\n" + self.script + "\ntime.sleep(5)"
        with patch.object(ble_host_peer, "_EXIT_TIMEOUT", 0.1), patch.object(ble_host_peer, "_STOP_TIMEOUT", 0.1):
            with self.assertRaisesRegex(ValueError, "超时"), self.peer():
                pass
        self.assertEqual(self.child.returncode, -signal.SIGKILL)
        self.assertFalse(self.log.exists())

    def test_board_error_wins_even_after_complete_output(self):
        for original in (OSError("回收失败"), KeyboardInterrupt(), SystemExit(1)):
            with self.subTest(error=original), self.assertRaises(type(original)) as caught, self.peer():
                raise original
            self.assertIs(caught.exception, original)
            self.assertFalse(self.log.exists())

    def test_failed_termination_is_chained_to_original_error(self):
        self.script += "\ntime.sleep(5)"
        original = RuntimeError("回收失败")
        cleanup = OSError("终止失败")
        with self.assertRaises(RuntimeError) as caught, self.peer():
            self.child.terminate = Mock(side_effect=cleanup)
            raise original
        self.assertIs(caught.exception, original)
        self.assertIs(caught.exception.__cause__, cleanup)
        self.assertEqual(self.child.returncode, -signal.SIGKILL)
        self.assertFalse(self.log.exists())

    def test_concurrent_receipt_is_preserved(self):
        with self.assertRaises(ValueError), self.peer():
            self.directory.mkdir(parents=True)
            self.log.write_bytes(b"concurrent\n")
        self.assertEqual(self.log.read_bytes(), b"concurrent\n")
        self.assertEqual(list(self.directory.iterdir()), [self.log])

    def test_failed_sync_does_not_publish_partial_receipt(self):
        self.directory.mkdir(parents=True)
        with patch.object(ble_host_peer.os, "fsync", side_effect=OSError), self.assertRaises(ValueError), self.peer():
            pass
        self.assertEqual(list(self.directory.iterdir()), [])


if __name__ == "__main__":
    unittest.main()
