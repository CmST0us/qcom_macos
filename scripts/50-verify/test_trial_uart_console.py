"""Replay the M4 console protocol in memory, including the actual PNG encoder."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import pty
import runpy
import struct
import subprocess
import tempfile
import termios
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
monitor = runpy.run_path(str(ROOT / "scripts/40-deploy/trial-uart-console.py"))["monitor"]
import setup_assistant_guide  # noqa: E402
TAG = "q8b-01234567"
TRIAL = {"ram_trial": "setup", "profile": "data-resume",
         "boot_args": "q8b-uart=1 q8b-hid=1 q8b-ram=1 data-persist=0"}


def row(body):
    return f"Q8B {TAG} {body}\r\n".encode()


def live(sequence):
    return row(f"LIVE {sequence} [q8b-ui] ws=106 frame=42")


def frame(sequence, width=320, payload=None):
    height = width * 9 // 16
    if payload is None:
        payload = zlib.compress(bytes(width * height * 2))
    header = row(f"FRAME {sequence} 42 {width} {height} {len(payload)} {zlib.crc32(payload):08x}")
    return header + payload + b"\r\n"


class BoardShutdown(unittest.TestCase):
    def test_radio_receipt_precedes_usb_removal(self):
        boot = (ROOT / "board/package/BootLog.c").read_text()
        reboot = boot.split("static void clean_reboot(", 1)[1].split("\n}", 1)[0]
        for call in ("qcom_macos_radio_shutdown();", "qcom_macos_console_radio_stop();", "radxa_q8b_usb_shutdown();",
                     "radxa_q8b_gpu_shutdown();", "reboot_kernel(0"):
            _, found, reboot = reboot.partition(call)
            self.assertTrue(found, call)

    def test_uart_handoff(self):
        source = ROOT / "board/scripts/test_qcom_macos_console.cpp"
        with tempfile.TemporaryDirectory(prefix="qcom-macos-console-") as work:
            exe = Path(work).resolve() / "console"
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                            "-Werror", source, "-lz", "-o", exe], check=True, timeout=30)
            for case in ("success", "lan", "failed", "absent", "late", "frame", "offline", "partial", "stalled",
                         "retired", "resident"):
                with self.subTest(case=case):
                    subprocess.run([exe, case], cwd=work, check=True, timeout=5)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra",
                            "-Werror", "-DQCOM_MACOS_BOOT_BENCH=1", source, "-lz", "-o", exe], check=True, timeout=30)
            subprocess.run([exe, "bench"], cwd=work, check=True, timeout=5)


class UartDebugConsole(unittest.TestCase):
    def test_native_detail_is_bounded_and_uses_the_standard_frame(self):
        uart = monitor.__globals__
        packet = uart["command"]("detail 1280 720", TAG, 18)
        self.assertEqual(packet[16:24], struct.pack("<BBHHxx", 3, 1, 1280, 720))
        for invalid in ("1281 0", "0 721", "-1 720", "1280 -1", "0"):
            with self.assertRaises(ValueError):
                uart["command"]("detail " + invalid, TAG, 19)
        self.assertEqual(self.replay(live(0), "detail 640 720\n", frame(1, 640), row("ACK 1 OK")), [(1, 3, 1)])
        self.assertEqual(self.files["frame-42.png"], self.files["preview-1-42-640x360.png"])

    def replay(self, *events, short_write=False, guide=None, on_shutdown=None):
        # Bytes are board chunks, strings are stdin chunks, numbers advance the clock.
        stdin = SimpleNamespace()
        board = object()
        clock = 0
        packets, files = [], {}
        output = io.StringIO()
        events = iter(events)

        def select_ready(*args):
            nonlocal clock
            event = next(events, b"")
            if isinstance(event, bytes):
                port.read = lambda fd, count: event
                return [board], [], []
            if isinstance(event, str):
                stdin.buffer = io.BytesIO(event.encode())
                return [stdin], [], []
            clock += event
            return [], [], []

        def transmit(fd, packet):
            self.assertIs(fd, board)
            self.assertEqual(zlib.crc32(packet[:-4]), struct.unpack_from("<I", packet, 24)[0])
            packets.append(struct.unpack_from("<IBB", packet, 12))
            return 8 if short_write and len(packets) == 1 else len(packet)

        def save(path, data):
            files[path.name] = data

        port = SimpleNamespace(path=os.path, write=transmit)
        with (
            patch.dict(monitor.__globals__, os=port, sys=SimpleNamespace(stdin=stdin),
                       select=SimpleNamespace(select=select_ready), time=SimpleNamespace(monotonic=lambda: clock)),
            patch.object(Path, "open", return_value=io.BytesIO()),
            patch.object(Path, "write_bytes", save),
            patch.object(Path, "read_bytes", lambda path: files[path.name]),
            redirect_stdout(output),
        ):
            monitor(board, TAG, ROOT / "fixture", guide=guide, on_shutdown=on_shutdown)
        self.files = files
        self.output = output.getvalue()
        return packets

    def test_terminal_echo_restored_on_exception(self):
        master, slave = pty.openpty()
        self.addCleanup(os.close, master)
        with os.fdopen(slave) as stream:
            original = termios.tcgetattr(stream)
            with self.assertRaises(KeyboardInterrupt), monitor.__globals__["quiet_input"](stream):
                self.assertFalse(termios.tcgetattr(stream)[3] & termios.ECHO)
                raise KeyboardInterrupt
            self.assertEqual(termios.tcgetattr(stream), original)

    def test_shutdown_only_reports_fixed_categories(self):
        categories = []
        for value in (b"systemd-shutdown[1]: Waiting for process: 12 (usbmoded), 44 (unrelated)",
                      b"[ 10.0] reboot: Power down", b"unrelated (adbd)"):
            monitor.__globals__["shutdown_events"](value, categories.append)
        self.assertEqual(categories, ["linux_wait", "wait_usbmoded", "kernel_poweroff"])

    def test_shutdown_requires_full_kernel_line_and_bench_tag(self):
        categories = []
        self.replay(row("BENCH READY").replace(TAG.encode(), b"q8b-ffffffff"),
                    row("BENCH READY"), b"user said reboot: Power down\r\n",
                    row("BENCH USB STOPPED"), b"[ 456.733244] reboot: Pow", b"er down\r\n",
                    b"UEFI Ver 1.0\n", b"reboot: Power down", on_shutdown=categories.append)
        self.assertEqual(categories, ["bench_ready", "usb_stopped", "kernel_poweroff", "firmware_restart"])

    def test_guide_last_enter_error_cannot_complete_on_an_early_setup_heartbeat(self):
        chooser = row("LIVE 0 [q8b-ui] ws=106 login=107 chooser=300 setup=0 frame=34")
        setup = row("LIVE 2 [q8b-ui] ws=106 login=107 chooser=0 setup=402 frame=65")
        guide = setup_assistant_guide.SetupGuide("setup", "chooser", TRIAL, lambda page: None)
        with patch.object(setup_assistant_guide, "identify", return_value="english"):
            self.replay(chooser, frame(1), row("ACK 1 OK"), setup, row("ACK 2 ERR"), setup, guide=guide)
        self.assertFalse(guide.complete)
        self.assertIsNone(guide.stage)

    def test_guide_waits_for_the_matching_ack_and_never_saves_pixels(self):
        chooser = row("LIVE 0 [q8b-ui] ws=106 login=107 chooser=300 setup=0 frame=34")
        events = []
        guide = setup_assistant_guide.SetupGuide("setup", "chooser", TRIAL, events.append)
        with patch.object(setup_assistant_guide, "identify", return_value="english"):
            packets = self.replay(chooser, frame(1), row("ACK 9 OK"), row("ACK 1 OK"),
                                  row("ACK 2 OK"), row("LIVE 2 [q8b-ui] ws=106 login=107 setup=402 frame=65"),
                                  guide=guide)
        self.assertEqual(packets, [(1, 3, 6), (2, 1, 0)])
        self.assertEqual(events, ["page_english"])
        self.assertTrue(guide.complete)
        self.assertFalse(self.files)

    def test_guide_stops_on_lost_ack_bad_frame_restart_and_manual_intervention(self):
        chooser = row("LIVE 0 [q8b-ui] ws=106 login=107 chooser=300 setup=0 frame=34")
        for event in (7, b"Exit EBS\r\n", "key tab\n", row("ACK 1 OK"), frame(1, 640) + row("ACK 1 OK")):
            guide = setup_assistant_guide.SetupGuide("setup", "form", TRIAL, self.fail)
            with self.subTest(event=str(event)[:20]), patch.object(setup_assistant_guide, "identify", return_value="english"):
                packets = self.replay(chooser, event, frame(1), row("ACK 1 OK"), chooser, guide=guide)
                self.assertEqual(packets, [(1, 3, 6)])
                self.assertIsNone(guide.stage)
                self.assertFalse(guide.complete)
                self.assertFalse(self.files)

    def test_live_failures_are_reported_once_without_stealing_the_ack(self):
        def progress(sequence, done, frame):
            return row(f"LIVE {sequence} [q8b-ui] ws=106 createerr=6 acctdone={done} acctstatus=0 frame={frame}")

        packets = self.replay(live(0), "key tab\n", progress(1, 0, 45), row("ACK 1 OK"),
                              progress(1, 0, 46), progress(1, 1, 47), progress(1, 1, 48))
        self.assertEqual(packets, [(1, 1, 0)])
        self.assertEqual(self.output.count("APFS 创建卷解锁记录失败，errno=6"), 1)
        self.assertEqual(self.output.count("账户观察器退出码 0"), 1)
        self.assertIn("ACK 1 OK", self.output)

    def test_read_failure_without_create_failure_is_reported_once(self):
        state = "LIVE 0 [q8b-ui] ws=106 createerr=0 acctdone=0 acctstatus=0 geterr=6 frame=45"
        self.replay(live(0), row(state), row(state))
        self.assertEqual(self.output.count("APFS 读取卷密钥包失败，errno=6"), 1)
        self.assertNotIn("APFS 创建卷解锁记录失败", self.output)

    def test_old_live_fragmented_frame_and_consecutive_sizes(self):
        first = frame(8)
        packets = self.replay(live(7), "sma", "ll\nframe\n", live(7) + row("ACK 7 OK"),
                              first[:12], first[12:-8], first[-8:] + live(8), row("ACK 8 OK"),
                              "small\n", row("ACK 8 OK") + frame(9, 640) + row("ACK 9 OK"),
                              frame(10) + row("ACK 10 OK"))
        self.assertEqual(packets, [(8, 3, 6), (9, 3, 3), (10, 3, 6)])
        self.assertEqual(self.output.count("已校验 fixture/frame-42.png"), 3)
        self.assertEqual(self.output.count("ACK 8 OK"), 1)
        self.assertNotIn("ACK 7 OK", self.output)
        for sequence, width in ((8, 320), (9, 640), (10, 320)):
            height = width * 9 // 16
            png = self.files[f"preview-{sequence}-42-{width}x{height}.png"]
            self.assertEqual(struct.unpack_from(">II", png, 16), (width, height))
        self.assertEqual(self.files["frame-42.png"], self.files["preview-10-42-320x180.png"])

    def test_missing_header_late_binary_and_missing_ack(self):
        stale = frame(1, payload=b"\n" + row("ACK 2 ERR"))
        packets = self.replay(live(0), "small\nsmall\n", 4, live(0), 3, live(0),
                              stale + row("ACK 1 OK") + frame(2), 7, live(2), "key enter\n", row("ACK 3 OK"))
        self.assertEqual(packets, [(1, 3, 6), (2, 3, 6), (3, 1, 0)])
        self.assertIn("请求 1 超时", self.output)
        self.assertIn("请求 2 超时", self.output)
        self.assertNotIn("ACK 2 ERR", self.output)
        self.assertIn("preview-2-42-320x180.png", self.files)

    def test_truncated_payload_and_error_ack(self):
        packets = self.replay(live(0), "small\n", frame(1)[:-12], 12, "key enter\n",
                              live(1), "frame\n", row("ACK 2 ERR"), "key enter\n", row("ACK 3 OK"))
        self.assertEqual(packets, [(1, 3, 6), (2, 3, 3), (3, 1, 0)])
        self.assertIn("画面接收超时", self.output)
        self.assertIn("ACK 2 ERR", self.output)
        self.assertIn("ACK 3 OK", self.output)
        self.assertFalse(self.files)

    def test_invalid_preview_cannot_be_confirmed_by_ack(self):
        corrupt = bytearray(frame(2))
        corrupt[-3] ^= 1
        self.replay(live(0), "small\nsmall\n", frame(1, 640) + row("ACK 1 OK"),
                    bytes(corrupt) + row("ACK 2 OK"))
        self.assertEqual(self.output.count("缺少有效画面"), 2)
        self.assertIn("CRC32", self.output)
        self.assertFalse(self.files)

    def test_short_write_and_restart(self):
        packets = self.replay(live(0), "key enter\n", "small\n", live(0), "small\nframe\n",
                              b"Exit EBS\r\n", live(0), row("ACK 2 OK"), "small\n",
                              frame(3) + row("ACK 3 OK"), short_write=True)
        self.assertEqual(packets, [(1, 1, 0), (2, 3, 6), (3, 3, 6)])
        self.assertIn("串口短写", self.output)
        self.assertNotIn("ACK 2 OK", self.output)
        self.assertIn("ACK 3 OK", self.output)

    def test_text_stream_and_busy_input(self):
        read = monitor.__globals__["read_commands"]
        self.assertEqual(read(io.StringIO("small\n"), bytearray()), ["small"])
        packets = self.replay(live(4), "small\n", "key enter\n", live(5),
                              "click 10 20\n", frame(5) + row("ACK 5 OK"), "quit\n")
        self.assertEqual(packets, [(5, 3, 6)])
        self.assertEqual(self.output.count("等待当前试验的 LIVE 或上一个命令完成"), 2)


if __name__ == "__main__":
    unittest.main()
