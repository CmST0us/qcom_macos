"""Replay the round 119 pixel stream without per-presentation timestamps."""
from contextlib import redirect_stdout
from dataclasses import replace
from io import StringIO
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), str(SCRIPTS / "50-verify"), *sys.path]):
    import test_dpu_scanout_log as dpu
    from test_dpu_vblank_trace import edge
    from aqua_motion_check import check_motion, read_pixels, report_pixels, report_timings


BEGIN = 99_990_000  # vblank_slot records the IRQ 10 ms before the status read.
END = BEGIN + 24_000_000
START = b"exec: pid 321 QcomMacosMotion\n"
EXIT = b"exit: pid 321 QcomMacosMotion status 0\n"
REPORT = (f"[Q8B] motion pid=321 begin={BEGIN} end={END} cpu=500000 "
          "samples=1440/2880/4320 at=105990000/111990000/117990000\n").encode()
MESSAGES = (START + b"[Q8B] stream begin hw=5997 ctl=81000101 idle=1000000\n" + EXIT
            + b"[Q8B] stream end hw=7440 samples=1441 missing=0 restore=1000000/1000000\n" + REPORT)


def pixel_line(i):
    # The interrupt observes the image latched on the preceding edge.
    frame = 6000 + i
    generation = 400 + i
    us = BEGIN + i * 1_000_000 // 60
    return f"[q8b-px] {frame} {us} {i:08x} {generation} {generation + 29} {frame - 1}\n"


class PixelTests(unittest.TestCase):
    lines = [pixel_line(i) for i in range(1441)]
    samples = list(read_pixels("".join(lines)))
    edges = [edge(6060, BEGIN + 1_000_000, 461, 62), edge(7380, END - 1_000_000, 1781, 1382)]

    def setUp(self):
        self.output = self.enterContext(redirect_stdout(StringIO()))
        self.pixels = self.samples.copy()

    def check(self, messages=MESSAGES):
        trial = dict(dpu.trial(3), motion_test=True, motion_report=True)
        return check_motion(trial, messages, self.pixels, {}, self.edges, [])

    def test_full_window_and_one_reused_signature_on_a_new_generation(self):
        self.assertTrue(all(p.times == () for p in self.pixels))
        self.assertEqual(self.check(), (1440, 1440, 1440))
        self.pixels[720] = replace(self.pixels[720], signature=self.pixels[719].signature)
        self.assertEqual(self.check(), (1439, 1440, 720))
        self.assertIn("实际新画面=59.958 FPS", self.output.getvalue())

    def test_same_generation_must_keep_its_signature_and_fence(self):
        last = self.pixels[-1]
        held = replace(self.pixels[-2], frame=last.frame, us=last.us)
        self.pixels[-1] = held
        self.assertEqual(self.check(), (1439, 1440, 1439))
        for bad in (replace(held, signature=last.signature), replace(held, fence=last.fence)):
            with self.subTest(pixel=bad), self.assertRaisesRegex(ValueError, "同代"):
                self.pixels[-1] = bad
                self.check()

    def test_constant_and_alternating_signatures_are_not_motion(self):
        for count in (1, 2, 3):
            with self.subTest(signatures=count), self.assertRaisesRegex(ValueError, "独立的新输出画面"):
                self.pixels = [replace(p, signature=f"{i % count:08x}") for i, p in enumerate(self.samples)]
                self.check()

    def test_short_stream_cannot_hide_missing_animation_edges_or_interior(self):
        # Make the stream counters self-consistent even when an edge is missing.
        messages = MESSAGES.replace(b"samples=1441", b"samples=1440")
        for index, shortened, reason in (
                (0, messages.replace(b"hw=5997", b"hw=5998"), "起止边沿"),
                (-1, messages.replace(b"hw=7440", b"hw=7439"), "起止边沿"),
                (720, messages, "采样跨帧")):
            with self.subTest(index=index), self.assertRaisesRegex(ValueError, reason):
                self.pixels = self.samples.copy()
                del self.pixels[index]
                self.check(shortened)

    def test_clock_and_latch_must_match_the_physical_edge(self):
        for index, change, reason in ((720, dict(us=self.pixels[719].us), "时钟"),
                                      (720, dict(us=self.pixels[720].us + 9000), "时钟"),
                                      (60, dict(us=self.pixels[60].us + 1), "VBlank"),
                                      (720, dict(fence=self.pixels[719].fence), "新 fence"),
                                      (720, dict(shown=self.pixels[718].frame), "锁存边沿")):
            with self.subTest(index=index, change=change), self.assertRaisesRegex(ValueError, reason):
                self.pixels = self.samples.copy()
                self.pixels[index] = replace(self.pixels[index], **change)
                self.check()

    def test_uniform_clock_drift_across_the_window(self):
        # 1,437 intervals in 24 s look plausible individually but average 59.875 Hz.
        drifted = [replace(p, us=BEGIN + i * (END - BEGIN) // 1437)
                   for i, p in enumerate(self.samples[:1438])]
        with self.assertRaisesRegex(ValueError, "硬件中断时钟"):
            report_pixels(drifted, BEGIN, END)

    def test_motion_report_requires_ordered_samples_inside_the_window(self):
        for old, new in ((b"end=123990000", b"end=99990000"), (b"105990000", b"105989999"),
                         (b"111990000", b"117990000"), (b"117990000", b"123990000")):
            with self.subTest(field=old), self.assertRaisesRegex(ValueError, "采样时间"):
                self.check(MESSAGES.replace(old, new))

    def test_stream_requires_complete_sampling_and_restore(self):
        for old, new in ((b"missing=0", b"missing=1"), (b"samples=1441", b"samples=1440"),
                         (b"hw=5997", b"hw=5998"), (b"hw=7440", b"hw=7439"),
                         (b"restore=1000000/1000000", b"restore=1000000/0"), (b"idle=1000000", b"idle=0")):
            with self.subTest(field=old), self.assertRaisesRegex(ValueError, "连续采样"):
                self.check(MESSAGES.replace(old, new))

    def test_one_process_and_one_successful_exit(self):
        with self.assertRaisesRegex(ValueError, "PID"):
            self.check(EXIT + MESSAGES.replace(EXIT, b""))
        for old, new in ((START, b""), (START, START * 2), (EXIT, b""), (EXIT, EXIT * 2),
                         (b"exit: pid 321", b"exit: pid 322"), (b"status 0", b"status 1"),
                         (REPORT, b""), (REPORT, REPORT * 2),
                         (b"motion pid=321", b"motion pid=322")):
            with self.subTest(field=old, replacement=new), self.assertRaisesRegex(ValueError, "PID"):
                self.check(MESSAGES.replace(old, new))

    def test_fixed_window_and_timing_order(self):
        # Include one second of pre-roll and one of post-roll. A repeated
        # signature in each must affect only the whole-animation statistic.
        messages = MESSAGES.replace(b"samples=1441", b"samples=1561").replace(b"hw=7440", b"hw=7560")
        messages = messages.replace(REPORT, (
            f"[Q8B] motion pid=321 begin={BEGIN} end={BEGIN+26_000_000} cpu=500000 "
            "samples=1560/3120/4680 at=106490000/112990000/119490000 span=26\n").encode())
        lines = []
        for i in range(1561):
            edge_us = BEGIN + (i - 1) * 1_000_000 // 60
            times = "/".join(str(edge_us + dt) for dt in (-5000, -4500, -4400, -4320, -3900, 1100))
            lines.append(pixel_line(i).rstrip() + " " + times + "\n")
        points = list(read_pixels("".join(lines)))
        trial = dict(dpu.trial(3), motion_test=True, motion_report=True, motion_seconds=26)
        for index in (2, 1559):
            points[index] = replace(points[index], signature=points[index-1].signature)
        self.assertEqual(check_motion(trial, messages, points, {}, self.edges, []), (1440, 1440, 1440))
        self.assertIn("新签名=1558/1560", self.output.getvalue())
        self.assertIn("新签名=1440/1440", self.output.getvalue())
        self.assertIn("GPU 写入至完成=500/500", self.output.getvalue())
        self.assertIn("逐刷新新画面达标", self.output.getvalue())
        valid = points[722]
        points[722] = replace(valid, signature=points[59].signature)
        self.assertEqual(check_motion(trial, messages, points, {}, self.edges, [])[0], 1439)
        self.assertIn("逐刷新新画面未达标", self.output.getvalue())
        with self.assertRaisesRegex(ValueError, "动画时长"):
            check_motion(trial, messages.replace(b" span=26", b""), points, {}, self.edges, [])
        # A late work-loop receipt stays absent until observed. Never use
        # zero in the retirement latency distribution.
        points[722] = replace(valid, times=valid.times[:-1] + (0,))
        self.assertEqual(check_motion(trial, messages, points, {}, self.edges, []), (1440, 1440, 1440))
        self.assertIn("同代完整记录=1439", self.output.getvalue())
        for invalid in ((), (valid.us, *valid.times[1:]), (*valid.times[:-1], valid.us + 1)):
            points[722] = replace(valid, times=invalid)
            with self.subTest(invalid=invalid), self.assertRaisesRegex(ValueError, "时间"):
                check_motion(trial, messages, points, {}, self.edges, [])

    def test_late_retirement_is_timed_from_original_latch(self):
        first, shown, repeated = self.samples[:3]
        first = replace(first, times=(0,) * 6)
        stages = tuple(first.us - n for n in (2000, 1800, 1600, 1400, 1000))
        shown = replace(shown, times=(*stages, 0))
        late = replace(shown, us=repeated.us, frame=repeated.frame, times=(*stages, first.us + 17666))
        report_timings([first, shown, late])
        self.assertIn("锁存至归还=17666/17666", self.output.getvalue())
        self.assertIn("窗内未观测到归还=0", self.output.getvalue())
        for returned in (1, repeated.us + 1):
            with self.subTest(returned=returned), self.assertRaisesRegex(ValueError, "迟到归还"):
                report_timings([first, shown, replace(late, times=(*stages, returned))])

    def test_sync_uses_only_the_animation_window(self):
        trial = dict(dpu.trial(2), motion_test=True, motion_report=True)
        samples = [(BEGIN - 1_000_000, 5940, 100), (BEGIN + 2_000_000, 6120, 160),
                   (END - 2_000_000, 7320, 960), (END + 1_000_000, 7500, 1020)]
        messages = START + EXIT + REPORT
        check_motion(trial, messages, [], {}, [], samples)
        self.assertIn("锁存=800/1200，快照估计=40.000 FPS", self.output.getvalue())
        with self.assertRaisesRegex(ValueError, "动画区间快照"):
            check_motion(trial, messages, [], {}, [], samples[:2] + samples[-1:])

    def test_dpu_replay_binds_pixels_to_observed_gpu_fences(self):
        trial = dict(dpu.trial(3), motion_test=True, motion_report=True)
        trial["boot_args"] = trial["boot_args"].replace("autoreset=104", "autoreset=124")
        rows = []
        for i in range(25):
            run = 2 + 60 * i
            slot = dpu.vblank_slot(i, 100 + i, 401 + 60 * i, run=run, longest=run)
            rows.append(slot + "".join(self.lines[max(0, 60 * i - 59):60 * i + 1]))
        rows.append(dpu.vblank_stop(25, 126, 1841))
        messages = b"".join(dpu.misr_rows()) + MESSAGES
        mode, output = dpu.replay(rows, trial, end=124, messages=messages)
        self.assertEqual(mode, 3)
        self.assertIn("实测 IRQ=60.000 Hz", output)
        self.assertIn("新签名=1440/1440", output)
        rows[0] = rows[0].replace("fence=430/431", "fence=429/431")
        with self.assertRaisesRegex(ValueError, "同代 GPU 写入"):
            dpu.replay(rows, trial, end=124, messages=messages)

    def test_historical_motion_trial_has_no_pixel_claim(self):
        trial = dict(dpu.trial(3), motion_test=True)
        rows = dpu.vblank_records()
        short = b"".join(dpu.misr_rows()[:4]).replace(b"crc=00000000", b"crc=00000001", 2)
        mode, output = dpu.replay(rows, trial, messages=short + START + EXIT)
        self.assertEqual(mode, 3)
        self.assertIn("早期试验", output)
        self.assertNotIn("[Scanout 像素]", output)
        with self.assertRaisesRegex(ValueError, "未声明"):
            dpu.replay(rows, trial, messages=short + START + EXIT + REPORT)
        rows[0] += self.lines[0]
        with self.assertRaisesRegex(ValueError, "采样声明"):
            dpu.replay(rows, trial)


if __name__ == "__main__":
    unittest.main()
