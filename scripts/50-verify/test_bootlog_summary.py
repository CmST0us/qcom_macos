"""Offline checks for the RAM trial's numeric OSLog summary."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_activation_diagnostics import ENABLED, FIRST, MOUNT, REPORT, X86_64_UUID, activation, sample  # noqa: E402
from test_setup_assistant_frames import capture  # noqa: E402


SUMMARY = "[Q8B] bootlog status=0 events=5 count=1 hardware=0 activation=2 factory=13"
ROW = "[Q8B] bootlog pid=193 category=3"


def report(messages, *slots, **options):
    window, header, tag = capture(*slots, messages=messages.encode())
    with redirect_stdout(StringIO()) as output:
        activation.report_activation(window, header, tag, messages, **options)
    return output.getvalue()


def oslog(messages, *slots):
    output = report(messages, *slots, bootlog=True)
    return "\n".join(line for line in output.splitlines() if line.startswith("[Activation OSLog]"))


class BootLogTests(unittest.TestCase):
    def test_opt_in_keeps_ips_and_historical_trace_independent(self):
        crash, slot = sample()
        messages = "\n".join((MOUNT, ENABLED, crash, REPORT.replace("category=3", "category=1"), SUMMARY, ROW))
        previous = report(messages, slot)
        self.assertNotIn("OSLog", previous)
        self.assertEqual(previous, report(messages, slot, bootlog=False))
        self.assertTrue(report(messages, slot, bootlog=True).startswith(previous))
        self.assertEqual(activation.diagnose_activation(messages, [(2, {}, {}, slot)]),
                         activation.ActivationTrace(starts=1, traps=1, paired=1, brk=1, oic_site=1, reports=1))

    def test_categories_are_cumulative_and_printks_can_share_a_line(self):
        crash, slot = sample()
        for category in (1, 2, 3):
            with self.subTest(category=category):
                row = ROW.replace("category=3", f"category={category}")
                messages = "\n".join((MOUNT, "cpu0" + ENABLED, crash, "cpu1" + SUMMARY, "other", "cpu2" + row))
                output = oslog(messages, slot, slot)
                self.assertIn("status=0（成功） events=5 count=1", output)
                self.assertIn("目录 errno（0 表示存在） Hardware=0 MobileActivation=2 FactoryData=13", output)
                self.assertIn(f"同 PID 有日志=1 明示 OIC 失败={int(category >= 2)} "
                              f"同条消息含 SEP communication={int(category == 3)}", output)
                self.assertIn("缺少同 PID 交叉证据=0", output)

    def test_zero_events_and_failed_collection(self):
        empty = SUMMARY.replace("events=5 count=1", "events=0 count=0")
        self.assertIn("本次查询未返回匹配事件", oslog(ENABLED + "\n" + empty))
        crash, slot = sample()
        for status, reason in enumerate(("工具失败", "超限", "数据无效", "超时"), 1):
            for records in (empty, SUMMARY + "\n" + ROW):
                with self.subTest(status=status, records=records):
                    failed = records.replace("status=0", f"status={status}")
                    output = oslog("\n".join((MOUNT, ENABLED, crash, failed)), slot)
                    self.assertIn(f"status={status}（{reason}）", output)
                    self.assertIn("Hardware=0 MobileActivation=2 FactoryData=13", output)
                    self.assertIn("忽略全部事件", output)
                    self.assertNotIn("events=", output)
                    self.assertNotIn("count=", output)
                    self.assertNotIn("有日志", output)
                    self.assertNotIn("SEP communication", output)

    def test_detail_is_verified_per_pid_and_per_version(self):
        crash, slot = sample()
        prefix = "\n".join((MOUNT, ENABLED, crash, SUMMARY))
        row = ROW.replace("category=3", "category=2")
        output = oslog(prefix + "\n" + row + " detail=15", slot)
        self.assertIn("OIC 或 OIC/UCRT 校验失败=1 同条消息含 SEP communication=0", output)
        self.assertIn("OIC=1 OIC/UCRT=1 校验消息含隐私占位符=1 其他消息含 SEP communication=1", output)
        self.assertNotIn("前置=", output)
        for detail, before, after in ((25, 1, 0), (41, 0, 1), (57, 1, 1)):
            output = oslog(prefix + "\n" + row + f" detail={detail}", slot)
            self.assertIn(f"前置={before} 后置={after}", output)
            self.assertIn("同条消息含 SEP communication=0", output)
        self.assertIn("同条消息含 SEP communication=1", oslog(prefix + "\n" + ROW + " detail=2", slot))
        for bad in (ROW + " detail=0", row + " detail=17", row + " detail=8", row + " detail=65",
                    row.replace("category=2", "category=1") + " detail=40",
                    row.replace("category=2", "category=1") + " detail=4"):
            with self.subTest(bad=bad):
                self.assertNotIn("同 PID 有日志", oslog(prefix + "\n" + bad, slot))
        two = prefix.replace("count=1", "count=2")
        mixed = "\n".join((two, ROW, row.replace("193", "194") + " detail=1"))
        self.assertIn("混用两个版本", oslog(mixed, slot))

    def test_missing_truncated_out_of_order_or_repeated_records_reject_the_whole_report(self):
        crash, slot = sample()
        cases = [
            ([ENABLED], "缺少本轮摘要"),
            ([SUMMARY, ROW, ENABLED], "缺少 activation-report"),
            ([ENABLED, ROW, SUMMARY], "PID 记录早于摘要"),
            ([ENABLED, SUMMARY], "摘要截断"),
            ([ENABLED, SUMMARY, ROW[:-1]], "格式错误"),
            ([ENABLED, SUMMARY[:-3], ROW], "格式错误"),
            ([ENABLED, SUMMARY, ROW, "cpu" + SUMMARY], "重复的摘要"),
            ([ENABLED, SUMMARY, ROW, ENABLED], "重复的 activation-report"),
            ([ENABLED, SUMMARY, ROW, ROW.replace("193", "194")], "超过摘要声明数量"),
            ([ENABLED, SUMMARY.replace("count=1", "count=2"), ROW], "PID 记录=1/2"),
            ([ENABLED, SUMMARY.replace("count=1", "count=2"), ROW, ROW], "重复"),
            ([ENABLED, SUMMARY.replace("count=1", "count=2"), ROW, ROW.replace("=3", "=1")], "重复"),
            ([ENABLED, SUMMARY, ROW, "[Q8B] bootlog unexpected"], "格式错误"),
            ([ENABLED, SUMMARY, ROW + " extra"], "格式错误"),
        ]
        for records, reason in cases:
            with self.subTest(records=records):
                output = oslog("\n".join((MOUNT, crash, *records)), slot)
                self.assertIn(reason, output)
                self.assertNotIn("有日志", output)

    def test_numeric_fields_and_limits(self):
        full = SUMMARY.replace("events=5 count=1", "events=2048 count=16").replace("factory=13", "factory=107")
        rows = [ROW.replace("193", str(pid)) for pid in (*range(2, 17), 99999)]
        output = oslog("\n".join((ENABLED, full, *rows)))
        self.assertIn("events=2048 count=16", output)
        self.assertIn("FactoryData=107", output)
        self.assertIn("缺少同 PID 交叉证据=16", output)
        self.assertIn("越界", oslog("\n".join((ENABLED, full.replace("count=16", "count=17"), *rows))))
        self.assertIn("零值不一致", oslog("\n".join((ENABLED, SUMMARY.replace("count=1", "count=0")))))
        self.assertIn("零值不一致", oslog("\n".join((ENABLED, SUMMARY.replace("events=5", "events=0"), ROW))))
        records = "\n".join((ENABLED, SUMMARY, ROW))
        for field, value in (("status=0", "5"), ("events=5", "2049"),
                             ("count=1", "6"), ("hardware=0", "-1"), ("hardware=0", "108"),
                             ("activation=2", "108"), ("factory=13", "108"), ("factory=13", "4294967296"),
                             ("pid=193", "0"), ("pid=193", "1"), ("pid=193", "0193"),
                             ("pid=193", "100000"), ("category=3", "0"), ("category=3", "4")):
            with self.subTest(field=field, value=value):
                output = oslog(records.replace(field, field.partition("=")[0] + "=" + value))
                self.assertRegex(output, "格式错误|越界")
                self.assertNotIn("有日志", output)

    def test_cross_check_is_per_pid_and_precedes_the_header(self):
        crash, slot = sample()
        prefix = MOUNT + "\n" + ENABLED + "\n"
        records = SUMMARY + "\n" + ROW
        before_exit, exit_line = crash.rsplit("\n", 1)
        for text, ring in (
            (crash + "\n" + records.replace("193", "194"), slot),
            (records + "\n" + crash, slot),
            ("\n".join((SUMMARY, crash, ROW)), slot),
            ("\n".join((before_exit, SUMMARY, exit_line, ROW)), slot),
            (before_exit + "\n" + records, slot),
            (crash + "\n" + records, slot.replace("t10", "t6")),
            (crash + "\n" + records, slot.replace(f"{FIRST:x}", f"{FIRST + 4:x}")),
            (sample(uuid=X86_64_UUID)[0] + "\n" + records, slot),
            (crash + "\n" + records + "\n" + crash, slot),
        ):
            with self.subTest(text=text, ring=ring):
                output = oslog(prefix + text, ring)
                self.assertIn("同 PID 有日志=0 明示 OIC 失败=0 同条消息含 SEP communication=0", output)
                self.assertIn("缺少同 PID 交叉证据=1", output)

    def test_unverified_pid_cannot_upgrade_verified_pid(self):
        crash, slot = sample()
        other, next_slot = sample(194, 2, uuid=X86_64_UUID)
        messages = "\n".join((MOUNT, ENABLED, crash, other, SUMMARY.replace("count=1", "count=2"),
                              ROW.replace("category=3", "category=2"), ROW.replace("193", "194")))
        output = oslog(messages, slot, next_slot)
        self.assertIn("同 PID 有日志=1 明示 OIC 失败=1 同条消息含 SEP communication=0", output)
        self.assertIn("缺少同 PID 交叉证据=1", output)


if __name__ == "__main__":
    unittest.main()
