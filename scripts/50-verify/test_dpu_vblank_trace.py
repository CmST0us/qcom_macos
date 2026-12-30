"""Offline INTF6 reporting checks with independent IRQ and status clocks."""
from contextlib import redirect_stdout
from dataclasses import replace
from io import StringIO
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from dpu_vblank_trace import VBlank, report_vblank  # noqa: E402


def edge(hw, us, done, run, *, longest=None):
    return VBlank(sample_us=us + 10_000, pending=False, run=run, longest=longest or run,
                  irq=hw - 5000, hw=hw, us=us, work=done, done=done, repeat=0,
                  gaps=0, dup=0, last=hw)


def report(*samples):
    with redirect_stdout(StringIO()) as output:
        report_vblank(samples)
    return output.getvalue()


class VBlankReportTests(unittest.TestCase):
    start = edge(6000, 100_000_000, 12, 1)
    end = edge(6600, 109_999_999, 612, 601)

    def test_edge_window_survives_short_status_interval_and_stale_tail(self):
        short = report(self.start, self.end)
        self.assertIn("逐刷新连续锁存", short)
        self.assertNotIn("快照估算", short)
        # Only the stale tail spans ten seconds on the status clock.
        tail = replace(edge(6720, 112_000_000, 612, 601), last=6600)
        text = report(self.start, self.end, tail)
        self.assertIn("逐刷新连续锁存", text)
        self.assertIn("IRQ 边沿间隔=9.999999 秒，INTF6=6000→6600", text)
        self.assertIn("新增锁存/物理帧=600/600，实测锁存=60.000 FPS", text)
        self.assertLess(text.index("实测锁存="), text.index("快照估算）=50.000 FPS"))
        self.assertIn("独立画面变化需逐帧像素证据", text)

    def test_equal_coverage_prefers_longer_run_over_faster_irq_clock(self):
        text = report(self.start, self.end, edge(6720, 112_000_002, 732, 721))
        self.assertIn("INTF6=6000→6720，新增锁存/物理帧=720/720", text)

    def test_round_119_selects_best_partial_coverage(self):
        text = report(edge(7693, 131_086_561, 1549, 45, longest=84),
                      edge(8294, 141_103_226, 2148, 29, longest=565),
                      edge(8414, 143_103_227, 2268, 149, longest=565),
                      edge(9014, 153_103_226, 2866, 432, longest=565))
        self.assertIn("间断锁存（2 次刷新未新增锁存）", text)
        self.assertIn("INTF6=7693→8414，新增锁存/物理帧=719/721，平均锁存=59.834 FPS", text)
        self.assertIn("锁存覆盖率=99.723%", text)
        self.assertNotIn("逐刷新连续锁存", text)

    def test_unconfirmed_edges_and_short_spans_leave_only_estimate(self):
        end = edge(6600, 110_000_000, 612, 601)
        for start, stop in (
                (replace(self.start, last=5999), replace(end, run=600, longest=600)),
                (self.start, replace(edge(6600, 110_000_000, 12, 1), last=6000)),
                (self.start, replace(end, dup=1, irq=end.irq + 1)),
                (replace(self.start, pending=True), replace(end, gaps=1, irq=end.irq - 1)),
                (self.start, edge(6599, 110_000_000, 611, 600)),
                (self.start, replace(end, us=109_999_000))):
            with self.subTest(start=start, stop=stop):
                text = report(start, stop)
                self.assertIn("未找到两端均确认锁存", text)
                self.assertNotIn("IRQ 边沿间隔=", text)
                self.assertIn("仅供对照", text)


if __name__ == "__main__":
    unittest.main()
