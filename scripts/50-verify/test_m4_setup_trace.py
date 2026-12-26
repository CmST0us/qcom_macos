"""Offline Setup Assistant stack checks. Keep captured windows and PNGs read-only."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import m4_graphics as graphics  # noqa: E402

TAG = "m3b-12345678"
MOUNT = b"mount-complete volume FizzSeedUpdate26C5035r.arm64eSystemCryptex, requested by: init"


def stack(first=22, slide=0x11354000, image=0x10474C000):
    """Place the first signature address at a one-based frame index."""
    frames = [0x1234] * 24
    frames[first - 1:first + 2] = [slide + 0x18A69BA0C, image + 0xC484, image + 0xB6E0]
    rows = [f"STKB p705 cache+{slide:x} image={image:x} pc=19189cc20 lr=1918af964 fperr=0 peer=-1/e2",
            "STKB trap=-47 x0=1 x1=2 x2=3 x3=4 x4=5"]
    for offset in (0, 8, 16):
        addresses = " ".join(f"{frame:x}" for frame in frames[offset:offset + 8])
        rows.append(f"STKB {offset + 1:02d} {addresses}")
    return "\n".join(rows)


def capture(*stacks, messages=MOUNT):
    header = dict(msg_first=1, msg_bytes=len(messages), slot_first=2,
                  slot_blocks=1, slot_count=len(stacks), slots_written=len(stacks))
    window = bytearray(2 * graphics.BLOCK)
    window[graphics.BLOCK:graphics.BLOCK + len(messages)] = messages
    for index, text in enumerate(stacks):
        slot = (f"#slot {index} t={index * 2}s tag={TAG}\n"
                f"[q8b-ui] ws=106 login=107 setup=705\n[stacks]\n{text}\n")
        window.extend(slot.encode().ljust(graphics.BLOCK, b"\0"))
    return window, header, TAG


class SetupTraceTests(unittest.TestCase):
    def test_registration_wait_requires_the_main_thread_and_named_peer(self):
        slide, image = 0x42E4000, 0x1048F4000
        addresses = [0x1234] * 24
        addresses[4] = slide + 0x184BBD594
        addresses[14:18] = [image + n for n in (0x8518C, 0x85240, 0x69BB0, 0x607FC)]
        rows = [f"STKB p705 cache+{slide:x} image={image:x} fperr=0 peer=189/e5"]
        for start in (0, 8, 16):
            rows.append(f"STKB {start+1:02d} " + " ".join(f"{a:x}" for a in addresses[start:start+8]))
        rows.append("STKB#3 x1 p189(mdmclient) 18482cc20 18483f964")
        record = "\n".join(rows)
        window = capture(record.replace("peer=189", "peer=178"), record, record.replace("e5", "e0"),
                         record.replace("10497918c", "0"), record.replace("mdmclient", "other"),
                         record.replace("188ea1594", "0"))
        self.assertEqual(graphics.diagnose_setup_trace(*window), graphics.SetupTrace(
            valid_samples=6, network_samples=2, network_first_s=2, network_last_s=4))

    def test_relocated_frames_and_row_boundaries(self):
        window = capture(stack(1, 0, 0x100000000), stack(8, 0x8000, 0x105678000),
                         stack(16, 0x3600000, 0x103200000), stack(22))
        self.assertEqual(graphics.diagnose_setup_trace(*window), graphics.SetupTrace(
            valid_samples=4, hits=4, first_s=0, last_s=6))

    def test_truncation_needs_both_final_frames(self):
        samples = capture(stack(23), stack(23).replace("19b9efa0c", "1234"),
                          stack(22).replace("1047576e0", "1234"), stack(24))
        self.assertEqual(graphics.diagnose_setup_trace(*samples),
                         graphics.SetupTrace(valid_samples=4, truncated=1))

    def test_truncated_only_preserves_display_check(self):
        gop = ("[q8b-gop] stage=10 reg=1 ws=106 open=1/1 copy=1 surface=1 cpu=0/1 "
               "retire=1 fail=0 shot=1/1/00000000")
        window, header, tag = capture(stack(23) + "\n" + gop)
        header.update(first_lba=31246080 - graphics.LOG_BLOCKS, window_blocks=graphics.LOG_BLOCKS,
                      export_below=graphics.EXPORT_BLOCKS, export_blocks=graphics.EXPORT_BLOCKS,
                      export_first=0, export_bytes=graphics.FRAME_BYTES, export_generation=1)
        trial = dict(tag=tag, display=True, profile="m3b-resume")
        output = StringIO()
        pixels = b"\x00\x00\x00\x00\xff\xff\xff\x00" * (graphics.WIDTH * graphics.HEIGHT // 2)
        with patch.object(Path, "read_bytes", return_value=b""), patch.object(graphics, "write_png") as png, \
                patch.object(graphics, "read_frame", return_value=pixels), redirect_stdout(output):
            graphics.graphics(Path("."), window, header, trial, desktop=False)
        png.assert_called_once()
        self.assertIn("完整命中=0 疑似截断=1 有效样本=1", output.getvalue())
        self.assertNotIn("NO_OWNERS_ALERT", output.getvalue())

    def test_incomplete_or_unrelated_records(self):
        good = stack()
        rows = good.splitlines()
        bad = [good.replace("p705", "p706"), good.replace("fperr=0", "fperr=3"),
               good.replace("STKB p705", "STKB#2 p705"), good.replace("STKB", "STKS"),
               good.replace("image=10474c000", "image=0"), good.replace("1234 ", "", 1),
               good.replace("1234", "xyz", 1), "\n".join(rows[:-1]), rows[-1], ""]
        for index in range(2, 5):
            bad.append("\n".join(rows[:index] + rows[index + 1:]))
        self.assertEqual(graphics.diagnose_setup_trace(*capture(*bad)), graphics.SetupTrace())

    def test_build_and_message_bounds(self):
        other = MOUNT.replace(b"26C5035r", b"26C5036a")
        for messages in (other, b"", MOUNT + b"\n" + other):
            with self.subTest(messages=messages):
                self.assertEqual(graphics.diagnose_setup_trace(*capture(stack(), messages=messages)),
                                 graphics.SetupTrace())
        window, header, tag = capture(stack())
        header["msg_bytes"] = 0
        self.assertEqual(graphics.diagnose_setup_trace(window, header, tag), graphics.SetupTrace())

    def test_build_across_ring_end(self):
        messages = MOUNT.ljust(graphics.BLOCK, b"\0")
        split = messages.index(b"5035r")
        window, header, tag = capture(stack(), messages=messages[split:] + messages[:split])
        header.update(msg_mode=1, msg_blocks=1, msg_head=2 * graphics.BLOCK - split)
        self.assertEqual(graphics.diagnose_setup_trace(window, header, tag),
                         graphics.SetupTrace(valid_samples=1, hits=1, first_s=0, last_s=0))

    def test_legacy_samples(self):
        window, header, tag = capture("")
        del header["msg_first"], header["msg_bytes"]
        self.assertEqual(graphics.diagnose_setup_trace(window, header, tag), graphics.SetupTrace())
        self.assertEqual(list(graphics.samples(window, header, tag)),
                         [(0, {"ws": "106", "login": "107", "setup": "705"}, {})])

    def test_captured_windows(self):
        reader = ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"
        captures = ROOT / "out/hardware-captures"
        for tag, expected, error in (
            ("m3b-1d085297", graphics.SetupTrace(valid_samples=176, hits=103, truncated=1,
                                               first_s=336, last_s=540), "NO_OWNERS_ALERT"),
            ("m3b-fb7c0550", graphics.SetupTrace(valid_samples=244, network_samples=111,
                                               network_first_s=620, network_last_s=840), "仍在初始设置"),
            ("m3b-c2392b7c", graphics.SetupTrace(), "GOP 画面接近纯色，缺少可见界面内容$"),
        ):
            with self.subTest(tag=tag):
                directory = captures / tag
                if not (directory / "logwin.bin").is_file():
                    self.skipTest(f"Local capture {tag} unavailable")
                window = (directory / "logwin.bin").read_bytes()
                header = runpy.run_path(str(reader))["header"](window)
                trial = json.loads((directory / "trial.json").read_text())
                self.assertEqual(graphics.diagnose_setup_trace(window, header, tag), expected)
                output = StringIO()
                with patch.object(Path, "write_bytes", autospec=True) as write, redirect_stdout(output):
                    with self.assertRaisesRegex(ValueError, error):
                        graphics.graphics(directory, window, header, trial, desktop=True)
                write.assert_called_once()
                path, png = write.call_args.args
                self.assertEqual(path, directory / "display.png")
                self.assertTrue(png.startswith(b"\x89PNG\r\n\x1a\n"))
                if expected.hits:
                    self.assertIn("NO_OWNERS_ALERT 首次=336s 末次=540s", output.getvalue())
                    self.assertIn("完整命中=103 疑似截断=1 有效样本=176", output.getvalue())
                elif expected.network_samples:
                    self.assertIn("mdmclient 回复设备注册查询，命中=111 首次=620s 末次=840s", output.getvalue())
                    self.assertNotIn("NO_OWNERS_ALERT", output.getvalue())
                else:
                    self.assertNotIn("[M4 Setup", output.getvalue())


if __name__ == "__main__":
    unittest.main()
