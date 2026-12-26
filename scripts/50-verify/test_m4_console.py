"""Replay the M4 console protocol in memory, including the actual PNG encoder."""
from contextlib import redirect_stdout
import io
import os
from pathlib import Path
import runpy
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
monitor = runpy.run_path(str(ROOT / "scripts/40-deploy/m4-console.py"))["monitor"]
TAG = "m3b-01234567"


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


class M4Console(unittest.TestCase):
    def replay(self, *events, short_write=False):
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
            monitor(board, TAG, ROOT / "fixture")
        self.files = files
        self.output = output.getvalue()
        return packets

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
