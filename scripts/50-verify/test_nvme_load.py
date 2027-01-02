"""用装机控制台的单次启动行格式回放 NVMe 负载验收入口。"""
from contextlib import redirect_stderr, redirect_stdout
from io import BytesIO, StringIO
import json
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch


with patch.object(sys, "path", sys.path.copy()):
    main = runpy.run_path(str(Path(__file__).with_name("verify-nvme-load.py")))["main"]

TAG = "Q8B q8b-0000abcd "
QBH1 = TAG + "QBH1 attempt=0x123456780000abcd ready=10 rounds=11 observed=15 data=2 hdr=0 uptime=20"
LINK = (TAG + "[q8b-nvme-link] fault=0 checks=70de csts=1 ltssm=111 irq=0 debug=1/2"
        " parf=0/0/0/0 aer=0/0/0/0 rc=1/2/3/4 up=0/0/0/0 down=0/0/0/0 ep=1/2/3/4 bar=40000004/40000004")
FAILURE = (TAG + "[q8b-nvme] controller q=1 cid=1898 op=0x1 nsid=1 cdw10=0x2dd2cc0 cdw11=0"
           " cdw12=0x40000007 sq=0 cqe=0x75a csts=0xffffffff")


def live(rounds, data, *, ms=None, extra=0):
    begin = rounds * 2000 + 9000 if ms is None else ms
    return (TAG + f"LIVE 0 [q8b-ui] ws=178 login=185 setup=0 finder=900 dock=891 chooser=0 frame={rounds * 5}"
            f" logstate=2 rounds={rounds} logerr=0 rooterr=0 dataerr=0 wrmib={data}"
            f" wbegin={begin} wend={begin + 1} wpages={data * 256 + extra} restart=0")


def health(seq, up, written, read=4000):
    return (TAG + f"[q8b-nvme-health] seq={seq} up={up} k=347 peak=352 sensor=0/0/0 warning=0 limits=353/358"
            " range=273/358 hctm=338/343 ps=0 apst=-1 mins=553/7 events=38/90 secs=110/424"
            f" unsafe=91 media=2 errors=21 read={read} written={written} maxus=512/1234")


# 中间三条 LIVE 首尾恰好 3072 MiB / 180000 ms，两侧均超出窗口。
FIRST = health(10, 50, 2000)
LAST = health(119, 592, 10192, 12192)
ROWS = [QBH1, live(21, 1000), FIRST, LINK,
        live(111, 3560, ms=231001), health(30, 231, 4560),
        live(156, 5096), health(44, 321, 6096),
        live(201, 6632), health(80, 411, 7632),
        live(291, 9192), LAST, LINK]


class NvmeLoadTests(unittest.TestCase):
    def run_log(self, rows, *, ok=False, as_json=True, mib=None):
        data = ("\r\n".join(rows) + "\r\n").encode()
        out, err = StringIO(), StringIO()
        args = ["boot.log"]
        if as_json:
            args.append("--json")
        if mib is not None:
            args.extend(["--mib", str(mib)])
        with patch.object(Path, "open", return_value=BytesIO(data)), redirect_stdout(out), redirect_stderr(err):
            rc = main(args)
        self.assertEqual(rc, 0 if ok else 1, out.getvalue() + err.getvalue())
        if not as_json:
            return out.getvalue() + err.getvalue()
        result = json.loads(out.getvalue())
        self.assertEqual(result["status"], "PASS" if ok else "FAIL")
        self.assertEqual(bool(result["errors"]), not ok)
        return result

    def reject(self, rows, reason):
        self.assertIn(reason, " ".join(self.run_log(rows)["errors"]))

    def test_actual_samples_and_heat_are_observations(self):
        hot = ROWS[7].replace("k=347 peak=352", "k=361 peak=361").replace("warning=0", "warning=a")
        warm = ROWS[9].replace("peak=352", "peak=361")
        end = LAST.replace("peak=352", "peak=361").replace("553/7", "554/8")
        end = end.replace("38/90", "39/90").replace("110/424", "112/453")
        rows = [*ROWS[:7], hot, ROWS[8], warm, ROWS[10], end, LINK]
        rows[3:3] = [live(22, 1234), TAG + "GPU point=2", FIRST]
        report = self.run_log(rows, ok=True)
        self.assertEqual(report["samples"], 5)
        self.assertEqual(report["data_mib"], 8192)
        self.assertEqual(report["written_mib"], 8192)
        self.assertEqual(report["read_mib"], 8192)
        self.assertEqual(report["window"], dict(data_mib=3072, pages=786432, start_ms=231001, end_ms=411001))
        self.assertEqual(report["target_mib"], 8192)
        self.assertIn("QcomMacosIO", report["scope"])
        self.assertEqual(report["warning_or"], 10)
        self.assertEqual(report["events"], [1, 0])
        self.assertEqual(report["secs"], [2, 29])
        self.assertEqual(report["mins"], [1, 1])
        text = self.run_log(rows, ok=True, as_json=False)
        for field in ("PASS", "361 K", "warning=0xa", "ps=0", "hctm=", "3072 MiB", "180000 ms",
                      "read=8192 MiB", "QcomMacosIO"):
            self.assertIn(field, text)

    def test_thermal_pacing_needs_matching_idle_capability(self):
        rows = [row.replace("apst=-1", "apst=1") + f" ps3=3900/11000 idle=50 pauses={i}"
                if "[q8b-nvme-health]" in row else row for i, row in enumerate(ROWS)]
        result = self.run_log(rows, ok=True)
        self.assertEqual(result["pauses"], 9)
        self.reject([row.replace("apst=1", "apst=0") for row in rows], "APST")
        self.reject([row.replace("pauses=11", "pauses=1") for row in rows], "pauses")

    def test_window_uses_outer_live_bounds_and_exact_pages(self):
        self.reject([*ROWS[:4], live(111, 3560, ms=231000), *ROWS[5:]], "180")
        short = self.run_log([*ROWS[:4], live(111, 3560, ms=231001, extra=1), *ROWS[5:]])
        self.assertEqual(short["window"]["pages"], 786431)
        self.assertEqual(short["window"]["data_mib"], 3071.99609375)
        self.reject([QBH1, live(21, 1000, extra=1), *ROWS[2:]], "data_mib")

    def test_cached_smart_time_cannot_shorten_the_live_window(self):
        # 复现旧报告的 3103 MiB / 180 s。模拟同源采样间隔 182 s，窗口须右移到第二个起点。
        rows = [*ROWS[:4], live(178, 2750, ms=383000), health(179, 382, 2748),
                live(180, 2792, ms=387000), health(180, 384, 2761),
                live(265, 5853, ms=564999), health(265, 562, 5813),
                live(400, 9192, ms=800000), health(400, 799, 10192, 12192), LINK]
        report = self.run_log(rows)
        self.assertEqual(report["window"]["data_mib"], 3061)
        self.assertEqual(report["window"]["start_ms"], 387000)
        self.assertEqual(len(report["errors"]), 1)
        self.assertIn("3072", report["errors"][0])

    def test_all_live_inside_smart_coverage_count(self):
        # 缓存重复、缺失一条 SMART 均不影响中间 LIVE 的独立计时。
        report = self.run_log([*ROWS[:5], FIRST, *ROWS[6:9], *ROWS[10:]], ok=True)
        self.assertEqual(report["samples"], 3)
        self.assertEqual(report["window"]["pages"], 786432)
        sparse = [QBH1, ROWS[1], FIRST, LINK, ROWS[10], LAST]
        self.assertIsNone(self.run_log(sparse)["window"])

    def test_legacy_log_preserves_stats_without_a_window(self):
        old = [row.split(" wbegin=")[0] if " wbegin=" in row else row for row in ROWS]
        report = self.run_log(old)
        self.assertIsNone(report["window"])
        self.assertEqual(report["data_mib"], 8192)
        self.assertEqual(report["last"]["peak"], 352)
        self.assertIn("缺少同源", self.run_log(old, as_json=False))
        self.reject([*ROWS[:6], old[6], *ROWS[7:]], "混用")

    def test_live_write_fields_are_consistent_unsigned_and_ordered(self):
        row = ROWS[6]
        for key in ("wbegin", "wend", "wpages"):
            field = next(item for item in row.split() if item.startswith(key + "="))
            for value in ("", f" {key}={1 << 64}", f" {key}=-1", f" {field} {field}"):
                with self.subTest(key=key, value=value):
                    self.reject([*ROWS[:6], row.replace(" " + field, value), *ROWS[7:]], "LIVE")
        self.reject([*ROWS[:6], row.replace("wrmib=5096", "wrmib=5095"), *ROWS[7:]], "wpages")
        self.reject([*ROWS[:6], row.replace("wend=321001", "wend=320999"), *ROWS[7:]], "wend")
        self.reject([*ROWS[:6], live(156, 5096, ms=231000), *ROWS[7:]], "回退")
        self.reject([*ROWS[:6], row.replace("wend=321001", "wend=411010"), *ROWS[7:]], "重叠")
        self.reject([*ROWS[:2], live(22, 1000, extra=1), live(23, 1000), *ROWS[2:]], "wpages")
        maximum = (1 << 64) - 1
        report = self.run_log(ROWS + [live(292, 1 << 25, ms=maximum - 1)], ok=True)
        self.assertEqual(report["final_live"]["wend"], maximum)
        self.assertEqual(report["final_live"]["wpages"], 1 << 33)
        self.assertEqual(report["data_mib"], 8192)

    def test_target_applies_to_all_three_totals(self):
        self.reject([*ROWS[:11], health(119, 592, 10192)], "read_mib")
        self.reject([*ROWS[:11], health(119, 592, 10192, 12191)], "read_mib")
        report = self.run_log(ROWS, mib=12288)
        self.assertEqual(len(report["errors"]), 3)
        full = [*ROWS[:10], live(291, 13288), health(119, 592, 14288, 16288), LINK]
        self.assertEqual(self.run_log(full, ok=True, mib=12288)["target_mib"], 12288)
        for value in ("8191", "0", "-1", "8192.5", "abc"):
            with self.subTest(value=value), self.assertRaises(SystemExit) as error:
                self.run_log(ROWS, mib=value)
            self.assertEqual(error.exception.code, 2)

    def test_invalid_uart_marker_latches_and_preserves_totals(self):
        invalid = TAG + "[q8b-nvme-invalid]"
        report = self.run_log([*ROWS[:3], invalid, invalid, *ROWS[3:]])
        self.assertEqual(len(report["errors"]), 1)
        self.assertIn("第 4 行", report["errors"][0])
        self.assertIn("畸形", report["errors"][0])
        self.assertEqual(report["read_mib"], 8192)

    def test_receipt_is_unique_and_bound_to_tag(self):
        self.reject(ROWS[1:], "QBH1")
        self.reject(ROWS + [QBH1], "重复 QBH1")
        self.reject(ROWS + [LINK.replace("abcd", "acbd")], "启动标签")
        self.reject(ROWS + ["UEFI Ver"], "启动标签")
        for old, new in (("780000abcd", "780000abce"), ("ready=10", "ready=12"),
                         ("observed=15", "observed=7"), ("hdr=0", "hdr=1")):
            with self.subTest(old=old):
                self.reject([QBH1.replace(old, new), *ROWS[1:]], "QBH1")
        self.run_log([QBH1.replace("data=2 hdr=0", "data=3 hdr=1"), *ROWS[1:]], ok=True)

    def test_late_receipt_and_limited_initial_pcie_probe(self):
        blocked = LINK.replace("checks=70de", "checks=20003").replace("irq=0", "irq=42000")
        rows = [live(18, 710), health(8, 44, 1900), *ROWS]
        report = self.run_log([blocked if row == LINK else row for row in rows], ok=True)
        self.assertEqual(report["link"]["checks"], "20003")
        self.assertEqual(report["first"]["seq"], 10)

    def test_old_and_malformed_records(self):
        self.reject([QBH1, live(21, 9000)], "q8b-nvme-health")
        self.reject([row for row in ROWS if row != LINK], "q8b-nvme-link")
        self.reject(ROWS + [LINK[:-16]], "链路字段")
        self.reject(ROWS + [FAILURE + " invalid"], "格式")
        self.reject(ROWS + [live(292, 9193).replace(" logerr=0", "")], "logerr")
        self.reject(ROWS + [live(292, 9193) + " logerr=0"], "重复")
        for old, new in (("seq=10", "seq=0"), ("k=347", "k=0"), ("k=347", "k=353"),
                         ("ps=0", "ps=32"), ("up=50", "up=4294967296"), (" events=38/90", "")):
            with self.subTest(old=old):
                self.reject([*ROWS[:2], FIRST.replace(old, new), *ROWS[3:]], "SMART")

    def test_only_distinct_post_receipt_samples_count(self):
        self.reject([live(12, 1000), FIRST, QBH1, *ROWS[1:]], "8192")
        stale = [QBH1, live(21, 1000), FIRST, LINK, live(23, 9500), FIRST]
        self.reject(stale, "首尾")
        self.assertIn("seq=10", self.run_log(stale, as_json=False))
        self.reject([QBH1, live(10, 1000), *ROWS[2:]], "rounds")
        self.reject([QBH1, ROWS[1].replace("LIVE 0", "LIVE 1"), *ROWS[2:]], "request")

    def test_stale_or_unpaired_data_does_not_extend_load(self):
        self.run_log(ROWS + [live(292, 9250), LAST], ok=True)
        self.reject(ROWS + [live(292, 9250), LAST, live(294, 9500), LAST], "停滞")
        self.reject(ROWS[:3] + [health(12, 55, 2222)] + ROWS[3:], "独立 LIVE")
        self.reject([QBH1, FIRST, *ROWS[1:]], "独立 LIVE")
        self.reject([*ROWS[:10], live(291, 9191), LAST, live(293, 10000), LAST], "8192")
        self.reject([*ROWS[:10], live(291, 9191), LAST, live(293, 10000)], "8192")
        self.reject([*ROWS[:11], health(119, 592, 10191, 12192)], "written_mib")
        self.reject([*ROWS[:8], live(201, 6631), *ROWS[9:]], "3072")
        self.run_log([*ROWS[:9], health(80, 412, 7632), *ROWS[10:]], ok=True)
        self.reject([*ROWS[:8], live(201, 6631), ROWS[9], live(202, 7000), ROWS[9], *ROWS[10:]], "3072")

    def test_counter_and_time_regressions(self):
        for sample, reason in ((health(10, 50, 2001), "seq"), (health(9, 55, 2001), "seq"),
                               (health(11, 50, 2001), "up"), (health(12, 49, 2001), "up"),
                               (health(12, 54, 2001, 3999), "read"), (health(12, 54, 1999), "written")):
            with self.subTest(sample=sample):
                self.reject([*ROWS[:3], live(22, 1010), sample, *ROWS[3:]], reason)
        self.reject(ROWS + [live(292, 9193), health(121, 595, 10200, 12200).replace("media=2", "media=3")],
                    "media")
        self.reject(ROWS + [live(292, 9191)], "wrmib")
        self.reject(ROWS + [live(290, 9200)], "rounds")
        self.reject(ROWS + [live(291, 9192, ms=594000), live(291, 9192, ms=597000)], "rounds")

    def test_desktop_and_storage_must_survive(self):
        self.reject([QBH1, ROWS[1].replace("finder=900", "finder=0"), *ROWS[2:]], "8192")
        self.reject([*ROWS[:6], live(130, 4000).replace("dock=891", "dock=0"), *ROWS[6:]], "PID")
        for key in ("finder=900", "dock=891", "ws=178", "login=185"):
            with self.subTest(key=key):
                changed = ROWS[6].replace(key, key.split("=")[0] + "=789")
                self.reject([*ROWS[:6], changed, *ROWS[7:]], "PID")
        for key in ("finder=900", "dock=891", "ws=178"):
            self.reject(ROWS + [live(292, 9200).replace(key, key.split("=")[0] + "=0")], "Finder/Dock")
        for field in ("logerr", "rooterr", "dataerr", "logstate"):
            bad = live(23, 1040).replace(field + ("=2" if field == "logstate" else "=0"), field + "=3")
            self.reject([*ROWS[:3], bad, *ROWS[3:]], field)

    def test_latched_command_and_link_faults(self):
        for error in (FAILURE, FAILURE + " phase=wait up=594 us=501"):
            report = self.run_log(ROWS + [error, error])
            self.assertEqual(len(report["errors"]), 1)
            self.assertIn("cid=1898", report["errors"][0])
        for old, new in (("fault=0", "fault=1"), ("70de", "f0de"), ("70de", "18003"),
                         ("csts=1", "csts=0"), ("csts=1", "csts=3"), ("csts=1", "csts=ffffffff")):
            with self.subTest(new=new):
                self.reject([*ROWS[:3], LINK.replace(old, new), *ROWS[3:]], "链路异常")


if __name__ == "__main__":
    unittest.main()
