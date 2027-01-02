"""Native activation diagnostics must correlate independent, same-boot records."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import runpy
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import activation_diagnostics as activation  # noqa: E402
import display_log_decoder as graphics  # noqa: E402


TAG = "q8b-12345678"
MOUNT = "mount-complete volume FizzSeedUpdate26C5035r.arm64eSystemCryptex, requested by: init"
REPORT = "[Q8B] activation-report pid=193 category=3"
ENABLED = "[Q8B] activation-report enabled"
# LC_UUID values read independently from each slice of the 26C5035r executable.
ARM64E_UUID = "828906FF-D325-3BC9-9F28-0B3A8FD7AF5B"
X86_64_UUID = "9D5DFFA2-6446-39B8-BF6A-532F032816A2"
ARM64E_X1_UUID = "F0203149-DBE2-3DF6-AB1F-2D775A764774"
PC = 0x100400000 + activation.TRAP_OFFSET
FIRST = PC - activation.CALLER_DELTA


def sample(pid=193, seq=0, pc=PC, first=FIRST, uuid=ARM64E_UUID):
    # Real printk messages may be concatenated, and xpcproxy can share the PID.
    messages = [f"flags=0x80000exec: pid {pid} mobileactivation",
                f"exit: pid {pid} xpcproxy status 0"]
    slot = []
    for kind, code in ((6, 1), (10, 0x5600001)):
        messages.extend((
            f"sheng-exc: mobileactivationd[{pid}] exception type={kind:#x} code={code:#x} subcode={pc:#x}",
            f"sheng-exc: pc={pc:#x} esr=0xf2000001 image-uuid={uuid.upper()}"))
        slot.append(f"[exc {seq}] mobileactivationd[{pid}] t{kind} pc {pc:x} lr 0 far 0 esr f2000001 | {first:x}")
        seq += 1
    messages.append(f"exit: pid {pid} mobileactivation status 0x5 reason 2:5 flags 0")
    return "\n".join(messages), "\n".join(slot)


def diagnose(messages, *slots, mount=MOUNT):
    records = [(i * 2, {}, {}, slot) for i, slot in enumerate(slots)]
    return activation.diagnose_activation(mount + "\n" + messages, records)


RTC_ARG = f"q8b-rtc=0x{1798296000:08x}0000000c"
NSID_ARG = "q8b-nsid=0x00000007"
BOOT_ARG = "q8b-boot=0x000000000000002a"
UFS_SUFFIX = f"{RTC_ARG} {BOOT_ARG}"
NVME_SUFFIX = f"{RTC_ARG} {NSID_ARG} {BOOT_ARG}"


def clock_rows(adjustment=0):
    return [(0, {}, {}, "[q8b-clock] utc=1798296003 read=1798296002 floor=1798200000\n"
             "[timebase] frequency=19200000 physical=288000000 virtual=288000000 second=24000000"),
            (2, {}, {}, f"[q8b-clock] utc={1798296005 + adjustment} read=1798296002 floor=1798200000\n"
             "[timebase] frequency=19200000 physical=326400000 virtual=326400000 second=24000000")]


class ActivationTests(unittest.TestCase):
    def test_handoff_uses_only_the_recorded_rtc_sample(self):
        base = "q8b-ram=1 exc-name=mobileactivationd"
        trial = dict(boot_args=base, activation_reports=True)
        record = "Q8B RTC: utc=1798296000 counter=12 zone=2047"
        stamp = (1798296000 << 32) | 12
        expected = base + f" q8b-rtc={stamp:#018x}"
        self.assertEqual(activation.handoff_arguments(trial, [record]), expected)
        self.assertEqual(activation.handoff_arguments(trial, [record.replace("2047", "0")]), expected)
        self.assertEqual(activation.handoff_arguments(trial, ["Q8B RTC: unavailable"]), base)
        login_args = "q8b-ram=1 q8b-login-trace=1"
        login = dict(boot_args=login_args, login_trace=True)
        self.assertEqual(activation.handoff_arguments(login, [record]), login_args + f" q8b-rtc={stamp:#018x}")
        for args in (base, "q8b-login-trace=1", login_args + " q8b-login-trace=1", login_args + "0"):
            with self.subTest(args=args), self.assertRaises(ValueError):
                activation.handoff_arguments(dict(login, boot_args=args), [record])
        self.assertEqual(activation.handoff_arguments(dict(boot_args=base), []), base)
        with self.assertRaises(ValueError):
            activation.handoff_arguments(dict(boot_args=base), [record])
        for lines in ([], [record, record], [record.replace("2047", "30")],
                      [record.replace("=12 ", "=4294967296 ")], [record.replace("1798296000", "4102444800")]):
            with self.subTest(lines=lines), self.assertRaises(ValueError):
                activation.handoff_arguments(trial, lines)
        for args in (expected, base + " q8b-ram=1", "q8b-ram=1", base.replace("q8b-ram=1", "q8b-ram=0")):
            with self.subTest(args=args), self.assertRaises(ValueError):
                activation.handoff_arguments(dict(trial, boot_args=args), [record])

    def test_handoff_rejects_mixed_trial_modes_before_clock_fallback(self):
        login = "q8b-ram=1 q8b-login-trace=1"
        activation_args = "q8b-ram=1 exc-name=mobileactivationd"
        both = login + " exc-name=mobileactivationd"
        for trial in (
            dict(boot_args=login, login_trace=True, activation_reports=True),
            dict(boot_args=activation_args, login_trace=True, activation_reports=True),
            dict(boot_args=both, login_trace=True),
            dict(boot_args=both, activation_reports=True),
            dict(boot_args=login + " boot-ui-focus3=mdmclient", login_trace=True),
        ):
            for record in ("Q8B RTC: unavailable", "Q8B RTC: utc=1798296000 counter=12 zone=0"):
                with self.subTest(trial=trial, record=record), self.assertRaises(ValueError):
                    activation.handoff_arguments(trial, [record])
        with self.assertRaises(ValueError):
            activation.handoff_arguments(dict(boot_args=both), [])
        self.assertEqual(activation.handoff_arguments(dict(boot_args=login, login_trace=True),
                                                      ["Q8B RTC: unavailable"]), login)

    def test_clock_observation_uses_physical_counter(self):
        rows = clock_rows()
        args = f"fallback=0 {RTC_ARG}"
        trial = dict(host_utc_before=1798295999, host_utc_after=1798296250, activation_reports=True)
        with redirect_stdout(StringIO()) as output:
            activation.report_clock(rows, args, trial)
        self.assertIn("试验窗口内=True", output.getvalue())
        self.assertIn("初始来源=板钟", output.getvalue())
        self.assertIn("最大偏差=0s", output.getvalue())
        with redirect_stdout(StringIO()) as output:
            activation.report_clock(rows, args.replace("0000000c", "00000010"), trial)
        self.assertIn("无法比较", output.getvalue())
        with redirect_stdout(StringIO()) as output:
            activation.report_clock([], args, trial)
        self.assertIn("缺少有效", output.getvalue())
        with redirect_stdout(StringIO()) as output:
            activation.report_clock([(0, {}, {}, rows[0][3].replace("read=1798296002", "read=0"))], "", trial)
        self.assertIn("初始来源=平台下限", output.getvalue())

    def test_clock_reports_rollback_for_trial_and_installed_systems(self):
        trial = dict(host_utc_before=1798295999, host_utc_after=1798296250)
        for args in (f"fallback=0 {RTC_ARG}", f"fallback=0 {UFS_SUFFIX}", f"fallback=0 {NVME_SUFFIX}",
                     f"native-ufs-root=1 q8b-apfs=1 {UFS_SUFFIX}", f"q8b-nvme=0 {UFS_SUFFIX}",
                     f"native-ufs-root=1 q8b-apfs=1 q8b-nvme=1 {NVME_SUFFIX}"):
            with self.subTest(args=args), redirect_stdout(StringIO()) as output:
                # Two physical seconds elapse while the calendar moves back 58 seconds.
                activation.report_clock(clock_rows(adjustment=-60), args, trial)
                self.assertIn("试验窗口内=True", output.getvalue())
                self.assertIn("最大偏差=60s", output.getvalue())

    def test_installed_clock_suffix_must_be_complete(self):
        for selector, suffix in (("", UFS_SUFFIX), ("q8b-nvme=1 ", NVME_SUFFIX)):
            prefix = "native-ufs-root=1 q8b-apfs=1 " + selector
            for length in range(len(suffix)):
                with self.subTest(selector=selector, length=length):
                    self.assertIsNone(activation._clock_stamp(prefix + suffix[:length]))
            args = prefix.ljust(1023 - len(suffix)) + suffix
            self.assertEqual(activation._clock_stamp(args), (1798296000, 12))
            self.assertIsNone(activation._clock_stamp("x" + args))

    def test_ufs_clock_bounds_and_legacy_absence(self):
        self.assertIsNone(activation._clock_stamp(f"native-ufs-root=1 {BOOT_ARG}"))
        for utc, counter in ((1735689600, 0), (4102444799, 0xffffffff)):
            args = f"q8b-rtc=0x{utc:08x}{counter:08x} {BOOT_ARG}"
            self.assertEqual(activation._clock_stamp(args), (utc, counter))
        for utc in (1735689599, 4102444800):
            self.assertIsNone(activation._clock_stamp(f"q8b-rtc=0x{utc:08x}00000000 {BOOT_ARG}"))

    def test_clock_rejects_ambiguous_or_incomplete_suffix(self):
        trial = dict(host_utc_before=1798295999, host_utc_after=1798296250)
        nvme = NVME_SUFFIX
        for suffix in (
            f"{RTC_ARG} {RTC_ARG}", f"q8b-rtc=bad {nvme}", f"{NSID_ARG} {nvme}", f"{BOOT_ARG} {nvme}",
            f"q8b-nvme=0 {nvme}", f"q8b-nvme=1 q8b-nvme=1 {nvme}", f"q8b-rtc {nvme}",
            f"q8b-nvme=1 {RTC_ARG}", f"{RTC_ARG} {NSID_ARG}", f"q8b-nvme=1 {UFS_SUFFIX}",
            f"q8b-disk=auto {UFS_SUFFIX}", f"q8b-ram=1 {UFS_SUFFIX}", f"{NSID_ARG} {UFS_SUFFIX}",
            UFS_SUFFIX.replace(BOOT_ARG, "q8b-boot=0x0000000000000000"), f"{UFS_SUFFIX} {BOOT_ARG}",
            f"{RTC_ARG} {BOOT_ARG} {NSID_ARG}", f"{nvme} {BOOT_ARG}", f"{nvme} extra=1",
            RTC_ARG[:-1], RTC_ARG + "0", "q8b-rtc=0x000000000000000c", f"other-{nvme}",
            f"q8b-rtc=0x{4102444800:08x}0000000c", nvme.replace(" q8b-nsid", "  q8b-nsid"),
            nvme.replace(NSID_ARG, "q8b-nsid=0x00000000"), nvme.replace(NSID_ARG, "q8b-nsid=0xffffffff"),
            nvme.replace(NSID_ARG, "q8b-nsid=0x0000007"), nvme.replace(BOOT_ARG, "q8b-boot=0x0000000000000000"),
            nvme[:-1], nvme + "0", nvme[:-1] + "g", nvme[:-1] + "A", nvme + "\n", f"bad\0 {nvme}",
        ):
            with self.subTest(suffix=suffix), redirect_stdout(StringIO()) as output:
                activation.report_clock(clock_rows(), f"fallback=0 {suffix}", trial)
                self.assertNotIn("试验窗口内", output.getvalue())
                self.assertNotIn("最大偏差", output.getvalue())

    def test_ring_repetition_truncated_names_and_independent_slides(self):
        messages, slot = sample()
        more, next_slot = sample(243, 2, PC + 16384, FIRST + 16384)
        more = more.replace("mobileactivation ", "mobileactivationd ").replace("mobileactivation\n", "mobileactivationd\n")
        trace = diagnose(messages + "\n" + more, slot, slot, slot + "\n" + next_slot, next_slot)
        self.assertEqual(trace, activation.ActivationTrace(starts=2, traps=2, paired=2, brk=2, oic_site=2))
        self.assertEqual(diagnose(messages.replace("activationd[", "activation["), slot).paired, 1)

    def test_duplicate_or_inconsistent_evidence(self):
        messages, slot = sample()
        for bad in (slot.replace("[193]", "[194]"), slot.replace("[exc 1]", "[exc 3]"),
                    slot.splitlines()[0], slot.replace("t10", "t6"),
                    slot.replace("f2000001", "f2000002"), slot.replace(f"{PC:x}", "ff"),
                    slot + "\n" + slot.replace("t6", "t4")):
            with self.subTest(slot=bad):
                self.assertEqual(diagnose(messages, bad).paired, 0)
        for bad in (messages.splitlines()[-1], messages.replace("pid 193", "pid 100"),
                    messages.replace("mobileactivation ", "mobileactivationX "),
                    messages.replace("0x5 reason", "0x500 reason"), messages.replace("2:5", "2:4"),
                    messages.replace("type=0x6", "type=0xa"), messages.replace("code=0x1 ", "code=0x0 "),
                    messages.replace("subcode=0x", "subcode=0xb"), messages.replace("esr=0xf2", "esr=0xa2"),
                    messages + "\n" + messages):
            with self.subTest(message=bad):
                self.assertEqual(diagnose(bad, slot).paired, 0)

    def test_site_requires_build_image_and_its_specific_caller(self):
        for args in (dict(pc=PC + 4, first=FIRST + 4), dict(first=FIRST + 4),
                     dict(uuid="11111111-2222-3333-4444-555555555555")):
            with self.subTest(args=args):
                trace = diagnose(*sample(**args))
                self.assertEqual((trace.brk, trace.oic_site), (1, 0))
        for mount in ("", MOUNT.replace("26C5035r", "26C999"), MOUNT + "\n" + MOUNT.replace("26C5035r", "26C999")):
            self.assertEqual(diagnose(*sample(), mount=mount).oic_site, 0)
        messages, slot = sample()
        trace = diagnose(messages.replace("f2000001", "f2000002"), slot.replace("f2000001", "f2000002"))
        self.assertEqual((trace.paired, trace.brk, trace.oic_site), (1, 0, 0))

    def test_both_notifications_require_the_executed_arm64e_slice(self):
        messages, slot = sample()
        self.assertEqual(diagnose(messages, slot).oic_site, 1)
        for other in (X86_64_UUID, ARM64E_X1_UUID):
            for count in (1, 2):
                with self.subTest(uuid=other, replacements=count):
                    trace = diagnose(messages.replace(ARM64E_UUID, other, count), slot)
                    self.assertEqual((trace.paired, trace.brk, trace.oic_site), (1, 1, 0))

    def test_native_report_must_match_one_confirmed_crash(self):
        messages, slot = sample()
        base = messages + "\n" + ENABLED + "\n"
        for category in (1, 2, 3):
            event = REPORT.replace("category=3", f"category={category}")
            trace = diagnose(base + event + "\n" + event, slot)
            self.assertEqual((trace.reports, trace.oic_messages, trace.sep_messages),
                             (1, int(category >= 2), int(category == 3)))
        for bad in (REPORT.replace("193", "192"), REPORT.replace("category=3", "category=4"),
                    REPORT + "\n" + REPORT.replace("category=3", "category=2")):
            self.assertEqual(diagnose(base + bad, slot).reports, 0)
        self.assertEqual(diagnose(REPORT, slot).reports, 0)
        self.assertEqual(diagnose(ENABLED + "\n" + REPORT + "\n" + messages, slot).reports, 0)
        before_exit = messages.replace("exit: pid 193 mobileactivation", REPORT + "\nexit: pid 193 mobileactivation")
        self.assertEqual(diagnose(ENABLED + "\n" + before_exit, slot).reports, 1)
        self.assertEqual(diagnose(messages + "\n" + REPORT, slot).reports, 0)
        self.assertEqual(diagnose(messages, slot).sep_messages, 0)

    def test_wrong_tag_and_stale_slots(self):
        messages, slot = sample()
        header = dict(slot_first=1, slot_count=2, slots_written=1, slot_blocks=1)
        window = bytearray(graphics.BLOCK * 3)
        for i in range(2):
            text = f"#slot {i} t={i}s tag={TAG}\n" + (slot if i else "")
            pos = (1 + i) * graphics.BLOCK
            window[pos:pos + len(text)] = text.encode()
        with self.assertRaisesRegex(ValueError, "标签"):
            activation.report_activation(window, header, "q8b-deadbeef", messages)
        with redirect_stdout(StringIO()) as output:
            activation.report_activation(window, header, TAG, messages)
        self.assertIn("双源配对=0", output.getvalue())

    def test_real_capture_with_executable_uuid(self):
        tag = "m3b-9d40675a"
        path = ROOT / "out/hardware-captures" / tag / "logwin.bin"
        if not path.is_file():
            self.skipTest(f"Local capture {tag} unavailable")
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        window = path.read_bytes()
        header = reader["header"](window)
        self.assertEqual(header["tag"].split(b"\0")[0].decode(), tag)
        messages = reader["messages"](window, header).decode(errors="replace")
        self.assertEqual(messages.count("image-uuid=" + ARM64E_UUID), 28)
        trace = activation.diagnose_activation(messages, graphics._slots(window, header, tag))
        self.assertEqual(trace, activation.ActivationTrace(
            starts=14, traps=14, paired=14, brk=14, oic_site=14, sep_unavailable=True, reports=2))

    def test_real_capture_and_legacy_window(self):
        for tag, exits, pairs in (("m3b-4bb9319e", 14, 14), ("m3b-d4c5ced0", 18, 0)):
            with self.subTest(tag=tag):
                path = ROOT / "out/hardware-captures" / tag / "logwin.bin"
                if not path.is_file():
                    self.skipTest(f"Local capture {tag} unavailable")
                reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
                window = path.read_bytes()
                h = reader["header"](window)
                messages = reader["messages"](window, h).decode(errors="replace")
                self.assertEqual(h["tag"].split(b"\0")[0].decode(), tag)
                with redirect_stdout(StringIO()) as output:
                    activation.report_activation(window, h, tag, messages)
                self.assertIn(f"日志启动={exits} SIGTRAP={exits} 双源配对={pairs} BRK={pairs} OIC 校验失败调用点={pairs}",
                              output.getvalue())
                self.assertNotIn("DiagnosticReports", output.getvalue())
                self.assertNotIn("pc=", output.getvalue())
                if pairs:
                    self.assertIn("isSEPAvailable=NO", output.getvalue())
                    other = messages.replace("insn@pc-16", "unavailable")
                    trace = activation.diagnose_activation(other, graphics._slots(window, h, tag))
                    self.assertEqual((trace.paired, trace.oic_site), (14, 0))
                    mixed = messages.replace("sheng-ubt sheng-exc: #0", "other CPU\n" * 8 + "sheng-ubt sheng-exc: #0")
                    trace = activation.diagnose_activation(mixed, graphics._slots(window, h, tag))
                    self.assertEqual(trace.oic_site, 14)

    def test_partial_diagnostics_do_not_change_data_boot_verdict(self):
        tag = "m3b-4bb9319e"
        directory = ROOT / "out/hardware-captures" / tag
        if not (directory / "logwin.bin").is_file():
            self.skipTest("Local capture unavailable")
        trial = json.loads((directory / "trial.json").read_text())
        window = (directory / "logwin.bin").read_bytes()
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        start = reader["header"](window)["slot_first"] * graphics.BLOCK
        field = window.index(b"[q8b-ui] ws=", start) + len(b"[q8b-ui] ws")
        damaged = bytearray(window)
        damaged[field] = ord("?")
        verify = runpy.run_path(str(ROOT / "scripts/50-verify/verify-boot-logs.py"))
        errors = []
        with redirect_stdout(StringIO()) as output:
            verify["window"](damaged, trial, True, errors)
        self.assertEqual(errors, [])
        self.assertIn("无法配对", output.getvalue())
        self.assertIn("90 consecutive launchd samples", output.getvalue())


if __name__ == "__main__":
    unittest.main()
