"""Offline RAM-login diagnostics. No framebuffer or trial manifest is needed."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import unittest
from unittest.mock import patch

import test_m4_login_trace as trace
from test_m4_setup_trace import MOUNT, ROOT, capture_slots, graphics
from m4_login import report_login_session


OLD = "ws=106 login=107 setup=705"
NEW = "ws=216 login=217 setup=0"
RAM = "[q8b-ram] bytes=4096 wr=1 fail=0"
SWITCH = trace.LoginTraceTests.switch_stacks()[1]
WAIT = SWITCH.replace("STKT p107", "STKT p217")
MESSAGES = MOUNT + b"""
[ 45.000000]: exec: pid 301 SecurityAgent
[ 46.000000]: exec: pid 302 authorizationhos
[ 47.000000]: exec: pid 303 UserSelector
[ 50.100000]: exit: pid 107 loginwindow status 0x9
[ 50.200000]: exec: pid 217 loginwindow
[ 50.300000]: exit: pid 705 Setup Assistant status 0xf reason 1:15 flags 0
[ 50.400000]: exit: pid 106 WindowServer status 0
[ 50.500000]: exec: pid 216 WindowServer
[ 51.500000]: flags=0x80000exec: pid 401 SecurityAgent
[ 52.500000]: exec: pid 402 UserSelector
[ 52.600000]: exit: pid 402 UserSelector status 0
[ 53.500000]: exec: pid 403 authorizationhos
[ 55.000000]: exec: pid 404 UserSelector
[ 56.000001]: exec: pid 405 UserSelector
"""


def slot(second, ui=NEW, stack=WAIT, ticks=24_000_000):
    return (f"[q8b-ui] {ui} chooser=0 finder=0 dock=0 setupstatus=15\n{RAM}\n"
            f"[timebase] absolute={second * ticks} second={ticks}\n{stack}")


SLOTS = (slot(50, OLD, SWITCH), slot(52, stack=SWITCH), slot(54), slot(56))
MID = "ws=106 login=217 setup=0"
SPLIT = (SLOTS[0], slot(52, MID), *SLOTS[2:])
SPLIT_MESSAGES = (MESSAGES.replace(b"50.400000", b"52.100000").replace(b"50.500000", b"52.200000")
                  .replace(b"51.500000", b"52.300000"))


def report(window, header, tag, **options):
    output = StringIO()
    with redirect_stdout(output):
        report_login_session(window, header, tag, **options)
    return output.getvalue()


def configured_slot(second, ui=NEW, stack=WAIT):
    return slot(second, ui, stack).replace("setupstatus=15", "setupstatus=0")


DIRECT = (configured_slot(48, "ws=0 login=0 setup=0", ""),
          configured_slot(50, "ws=216 login=0 setup=0", ""),
          configured_slot(52, stack=""), configured_slot(54), configured_slot(56))
DIRECT_MESSAGES = MOUNT + b"""
[ 48.500000]: exec: pid 198 authd
[ 49.000000]: exec: pid 216 WindowServer
[ 50.200000]: exec: pid 217 loginwindow
[ 51.500000]: flags=0x80000exec: pid 401 SecurityAgent
[ 52.500000]: exec: pid 402 UserSelector
[ 52.600000]: exit: pid 402 UserSelector status 0
[ 53.500000]: exec: pid 403 authorizationhos
[ 56.000000]: exec: pid 404 UserSelector
[ 56.000001]: exec: pid 405 UserSelector
"""


class ConfiguredLoginTests(unittest.TestCase):
    def direct(self, rows=DIRECT, messages=DIRECT_MESSAGES):
        return report(*capture_slots(*rows, messages=messages), configured=True)

    def test_direct_login_is_opt_in_and_counts_snapshots(self):
        capture = capture_slots(*DIRECT, messages=DIRECT_MESSAGES)
        self.assertEqual(report(*capture), "")
        self.assertEqual(report(*capture, configured=False), "")
        self.assertEqual(report(*capture, configured="false"), "")
        with self.assertRaises(TypeError):
            report_login_session(*capture, True)
        self.assertEqual(self.direct(), (
            "[M4 Login 26C5035r] BootLog t=4s 预置卷直接进入登录窗口 WindowServer=216 loginwindow=217 "
            "授权页等待 authd=198 快照=2 首次=6s 末次=8s\n"
            "[M4 Login] SecurityAgent 启动=1 msgbuf t=51.500000s\n"
            "[M4 Login] authorizationhos 启动=1 msgbuf t=53.500000s\n"
            "[M4 Login] UserSelector 启动=2 msgbuf t=52.500000s,56.000000s\n"))
        extra_worker = WAIT[WAIT.index("\nSTKT#"):].replace("#8", "#9")
        desktop = configured_slot(58).replace("finder=0", "finder=901")
        self.assertEqual(self.direct((*DIRECT[:-1], DIRECT[-1] + extra_worker, desktop)), self.direct())
        self.assertEqual(self.direct((*DIRECT, desktop, configured_slot(60, OLD, SWITCH))), "")

    def test_complete_session_and_live_message_bytes_only(self):
        self.assertEqual(self.direct(DIRECT[-1:]), "")
        self.assertEqual(self.direct((*DIRECT[:2], configured_slot(52))), "")
        self.assertIn("快照=2 首次=0s 末次=2s", self.direct(DIRECT[-2:]))
        cut = 37
        wrapped = DIRECT_MESSAGES[-cut:] + DIRECT_MESSAGES[:-cut]
        window, header, tag = capture_slots(*DIRECT, messages=wrapped)
        header.update(msg_mode=1, msg_head=len(wrapped) + cut)
        self.assertEqual(report(window, header, tag, configured=True), self.direct())
        window, header, tag = capture_slots(*DIRECT, messages=DIRECT_MESSAGES)
        for changed in (dict(msg_bytes=DIRECT_MESSAGES.index(b"403")), dict(write_errors=1),
                        dict(msg_mode=1, msg_head=1), dict(msg_mode=2),
                        dict(msg_bytes=graphics.BLOCK + 1), dict(slot_count=len(DIRECT) - 1)):
            with self.subTest(changed=changed):
                self.assertEqual(report(window, dict(header, **changed), tag, configured=True), "")

    def test_loginwindow_can_start_before_windowserver(self):
        rows = list(DIRECT)
        rows[0] = rows[0].replace(RAM, "[q8b-ram] bytes=0 wr=0 fail=0")
        rows[1] = configured_slot(50, "ws=0 login=217 setup=0", "")
        rows[2] = rows[2].replace("[timebase] ", "[timebase] frequency=19200000 physical=998400000 virtual=0 ")
        messages = DIRECT_MESSAGES.replace(
            b"216 WindowServer\n[ 50.200000]: exec: pid 217 loginwindow",
            b"217 loginwindow\n[ 50.200000]: exec: pid 216 WindowServer")
        self.assertEqual(self.direct(rows, messages), self.direct())
        self.assertEqual(self.direct(rows, DIRECT_MESSAGES), "")

    def test_setup_anywhere_excludes_direct_login(self):
        for index in (0, 2, -1):
            rows = list(DIRECT)
            rows[index] = rows[index].replace("setup=0", "setup=705")
            self.assertEqual(self.direct(rows), "")
        for extra in ("setupstatus=15", "setupstatus=0\nSTKB p705 cache+0 image=102000000",
                      "setupstatus=0\nSTKB Setup Assistant p705 cache+0 image=0",
                      "setupstatus=0\n[q8b-footprint]\npass=1 tasks=8 wsmb=0 setupmb=6 langmb=0"):
            self.assertEqual(self.direct((DIRECT[0].replace("setupstatus=0", extra), *DIRECT[1:])), "")
        for event in (b"[ 48.000000]: exec: pid 705 Setup Assistant\n",
                      b"[ 57.000000]: exit: pid 705 Setup Assistant status 0\n"):
            self.assertEqual(self.direct(messages=DIRECT_MESSAGES + event), "")
        self.assertEqual(self.direct(SLOTS, MESSAGES), "")

    def test_only_complete_paired_helper_exit_can_lack_a_timestamp(self):
        line = b"[ 52.600000]: exit: pid 402 UserSelector status 0\n"
        joined = b"flags=0x80000exit: pid 402 UserSelector status 0\n"
        self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(line, joined)), self.direct())
        for bad in (
            joined.replace(b"402", b"403"), joined.replace(b"UserSelector", b"SecurityAgent"),
            joined.replace(b" status 0", b""), joined.replace(b"status 0", b"status 0x"),
            joined + joined, line + joined, b"[ 52.600000]: [ 52.600001]: " + joined,
            b"exec: pid 499 UserSelector\n", b"exit: pid 705 Setup Assistant status 0\n",
        ):
            with self.subTest(bad=bad):
                self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(line, bad)), "")

    def test_only_same_boot_matching_processes_and_helpers(self):
        for old, new in (
            (MOUNT, b""), (MOUNT, MOUNT + MOUNT.replace(b"26C5035r", b"26C5036a")),
            (b"216 WindowServer", b"206 WindowServer"), (b"217 loginwindow", b"107 loginwindow"),
            (b"198 authd", b"199 authd"), (b"49.000000", b"48.000000"),
            (b"49.000000", b"50.000001"), (b"50.200000", b"50.000000"),
            (b"50.200000", b"52.000001"), (b"51.500000", b"50.100000"),
            (b"51.500000", b"51"), (b"401 SecurityAgent", b"198 SecurityAgent"),
            (b"402 UserSelector", b"401 UserSelector"), (b"403 authorizationhos", b"403 other"),
            (b"53.500000", b"56.000001"), (b"flags=0x80000", b"[ 51.000000]: "),
        ):
            with self.subTest(old=old, new=new):
                self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(old, new)), "")
        for name in (b"WindowServer", b"loginwindow", b"SecurityAgent", b"authorizationhos"):
            line = next(line for line in DIRECT_MESSAGES.splitlines(keepends=True) if name in line)
            for count in (0, 2):
                with self.subTest(name=name, count=count):
                    self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(line, line * count)), "")
        authd = b"[ 48.500000]: exec: pid 198 authd\n"
        self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(authd, authd * 2)), "")
        early = b"[ 48.600000]: exec: pid 301 SecurityAgent\n"
        self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(authd, authd + early)), self.direct())
        collision = early.replace(b"301", b"217")
        self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(authd, authd + collision)), "")
        for process in (b"216 WindowServer", b"217 loginwindow", b"198 authd"):
            for stamp in (b"[ 55.000000]: ", b""):
                event = stamp + b"exit: pid " + process + b" status 0\n"
                self.assertEqual(self.direct(messages=DIRECT_MESSAGES.replace(b"[ 56.", event + b"[ 56.", 1)), "")

    def test_wait_and_clock_must_be_independent_and_consistent(self):
        for old, new in (
            ("STKT p217", "STKT p107"), ("10200bb28", "0"), ("p198(authd)", "p216(authd)"),
            ("p198(authd)", "p217(authd)"), ("finder=0", "finder=700"), ("chooser=0", "chooser=701"),
            ("setup=0", ""), ("ws=216", "ws=217"), ("[timebase]", ""), (RAM, ""),
        ):
            with self.subTest(old=old):
                self.assertEqual(self.direct([row.replace(old, new) for row in DIRECT]), "")
        for middle in (
            configured_slot(54, stack=WAIT.replace("p198", "p199")),
            configured_slot(54, NEW.replace("217", "218")), configured_slot(50), configured_slot(55),
            configured_slot(54).replace("second=24000000", "second=12000000"),
            configured_slot(54).replace(RAM, RAM + "\n[q8b-ram] bytes=4096 wr=2 fail=1"),
            configured_slot(54) + "\n[timebase] absolute=1 second=1",
            configured_slot(54) + "\n[timebase] absolute=0 second=0",
        ):
            self.assertEqual(self.direct((*DIRECT[:3], middle, DIRECT[-1])), "")
        window, header, tag = capture_slots(*DIRECT, messages=DIRECT_MESSAGES)
        self.assertEqual(report(window, header, tag + "0", configured=True), "")
        self.assertEqual(report(window, dict(header, tag=b"other"), tag, configured=True), "")
        self.assertEqual(report(window.replace(b" t=4s ", b" t=9s "), header, tag, configured=True), "")


class LoginSessionTests(unittest.TestCase):
    def test_only_launches_in_new_session_and_waits_in_matching_slots(self):
        expected = (
            "[M4 Login 26C5035r] BootLog t=2s 设置助理已退出 WindowServer=216 loginwindow=217 "
            "授权页等待 authd=198 快照=2 首次=4s 末次=6s\n"
            "[M4 Login] SecurityAgent 启动=1 msgbuf t=51.500000s\n"
            "[M4 Login] authorizationhos 启动=1 msgbuf t=53.500000s\n"
            "[M4 Login] UserSelector 启动=2 msgbuf t=52.500000s,55.000000s\n")
        self.assertEqual(report(*capture_slots(*SLOTS, messages=MESSAGES)), expected)
        cut = 40
        rotated = MESSAGES[-cut:] + MESSAGES[:-cut]
        window, header, tag = capture_slots(*SLOTS, messages=rotated)
        header.update(msg_mode=1, msg_head=len(rotated) + cut)
        self.assertEqual(report(window, header, tag), expected)

    def test_each_replacement_requires_its_own_exit_then_exec(self):
        for rows, messages in ((SLOTS, MESSAGES), (SPLIT, SPLIT_MESSAGES)):
            for event in (b"exit: pid 705", b"exit: pid 107", b"exit: pid 106", b"exec: pid 217", b"exec: pid 216"):
                line = next(line for line in messages.splitlines(keepends=True) if event in line)
                for count in (0, 2):
                    with self.subTest(split=rows == SPLIT, event=event, count=count):
                        changed = messages.replace(line, line * count)
                        self.assertEqual(report(*capture_slots(*rows, messages=changed)), "")

    def test_split_handoff_uses_the_first_complete_pair(self):
        # The middle slot already has a matching loginwindow stack but still uses the old WS.
        output = report(*capture_slots(*SPLIT, messages=SPLIT_MESSAGES))
        self.assertIn("BootLog t=4s 设置助理已退出 WindowServer=216 loginwindow=217", output)
        self.assertIn("authd=198 快照=2 首次=4s 末次=6s", output)
        for old, new in (
            (b"52.100000", b"52.000000"), (b"50.300000", b"52.000001"),
            (b"50.200000", b"52.000001"), (b"52.200000", b"54.000001"),
            (b"107 loginwindow", b"108 loginwindow"), (b"106 WindowServer", b"105 WindowServer"),
            (b"217 loginwindow", b"218 loginwindow"), (b"216 WindowServer", b"215 WindowServer"),
            (b"exit: pid 106 WindowServer status 0\n[ 52.200000]: exec: pid 216 WindowServer",
             b"exec: pid 216 WindowServer\n[ 52.200000]: exit: pid 106 WindowServer status 0"),
        ):
            with self.subTest(old=old):
                changed = SPLIT_MESSAGES.replace(old, new)
                self.assertEqual(report(*capture_slots(*SPLIT, messages=changed)), "")
        for middle in (
            slot(52, OLD), slot(52, MID.replace("217", "218")), slot(52, MID.replace("106", "0")),
            slot(52, MID + " loginstatus=0"), slot(52, MID).replace("setupstatus=15", "setupstatus=0"),
            slot(49, MID), slot(55, MID), slot(52, MID).replace(RAM, ""), slot(52, MID, ticks=12_000_000),
        ):
            self.assertEqual(report(*capture_slots(SPLIT[0], middle, *SPLIT[2:], messages=SPLIT_MESSAGES)), "")
        for ui in (MID, NEW + " wsstatus=9", NEW.replace("217", "218")):
            rows = (*SPLIT[:2], slot(54, ui), SPLIT[-1])
            self.assertEqual(report(*capture_slots(*rows, messages=SPLIT_MESSAGES)), "")

    def test_missing_or_conflicting_evidence_is_silent(self):
        other = MOUNT.replace(b"26C5035r", b"26C5036a")
        for messages in (b"", MESSAGES.replace(MOUNT, other), other + MESSAGES):
            self.assertEqual(report(*capture_slots(*SLOTS, messages=messages)), "")
        for old, new in (
            (b"705 Setup Assistant", b"706 Setup Assistant"), (b"status 0xf", b"status 0"),
            (b"107 loginwindow", b"217 loginwindow"), (b"106 WindowServer", b"105 WindowServer"),
            (b"217 loginwindow", b"107 loginwindow"), (b"216 WindowServer", b"215 WindowServer"),
            (b"50.300000", b"49.300000"), (b"50.500000", b"52.500000"),
            (b"51.500000", b"50.450000"), (b"53.500000", b"56.500000"),
            (b"401 SecurityAgent", b"401 SecurityAgentX"), (b"403 authorizationhos", b"403 authorizationhost"),
            (b"exec: pid 401 SecurityAgent", b"exit: pid 401 SecurityAgent status 0"),
            (b"exec: pid 403 authorizationhos\n", b"exec: pid 403 authorizationhos"),
            (b"401 SecurityAgent", b"198 SecurityAgent"), (b"403 authorizationhos", b"401 authorizationhos"),
            (b"401 SecurityAgent", b"217 SecurityAgent"), (b"UserSelector", b"UserSelectorX"),
            (b"flags=0x80000", b"[ 48.100000]: "), (b"51.500000", b"51"),
        ):
            messages = MESSAGES.replace(old, new)
            with self.subTest(old=old, new=new):
                self.assertEqual(report(*capture_slots(*SLOTS, messages=messages)), "")

    def test_bad_handoff_stale_stack_and_mixed_peers(self):
        for old, new in (
            (OLD, "ws=106 login=107 setup=0"), (NEW, "ws=106 login=217 setup=0"),
            (NEW, "ws=216 login=107 setup=0"), (NEW, "ws=217 login=217 setup=0"),
            (NEW, "ws=216 login=217 setup=705"), ("finder=0", "finder=216"),
            ("STKT p217", "STKT p107"), ("STKT 17", "STKU 17"), ("10200bb28", "0"),
            ("p198(authd)", "p216(authd)"), ("p198(authd)", "p705(authd)"),
            ("p198(authd)", "p217(authd)"), ("[timebase]", ""), (RAM, ""),
        ):
            with self.subTest(old=old, new=new):
                rows = [row.replace(old, new) for row in SLOTS]
                self.assertEqual(report(*capture_slots(*rows, messages=MESSAGES)), "")
        for last in (slot(56, stack=WAIT.replace("p198", "p199")), slot(56, OLD, SWITCH)):
            self.assertEqual(report(*capture_slots(*SLOTS[:-1], last, messages=MESSAGES)), "")
        window, header, tag = capture_slots(*SLOTS, messages=MESSAGES)
        self.assertEqual(report(window, header, tag + "0"), "")
        self.assertEqual(report(window, dict(header, tag=b"m3b-00000000"), tag), "")
        self.assertEqual(report(window.replace(b" t=2s ", b" t=8s "), header, tag), "")

    def test_graphics_only_reports_for_setup_ram_login_trace(self):
        gop = ("[q8b-gop] stage=10 reg=1 ws=216 open=1/1 copy=1 surface=1 cpu=0/1 "
               "retire=1 fail=0 shot=1/1/00000000")
        rows = (*SLOTS[:-1], SLOTS[-1] + "\n" + gop)
        for enabled, ram, messages, visible in (
            (True, "setup", MESSAGES, True), (False, "setup", MESSAGES, False),
            (True, None, MESSAGES, False), (True, "setup", MOUNT, False),
        ):
            window, header, tag = capture_slots(*rows, messages=messages)
            trial = dict(tag=tag, display=True, profile="m3b-resume", login_trace=enabled, ram_trial=ram)
            output = StringIO()
            with (patch.object(graphics, "check_export"), patch.object(Path, "read_bytes", return_value=b""),
                  patch.object(graphics, "read_frame"), patch.object(graphics, "write_png"),
                  patch.object(graphics, "has_visible_content", return_value=True), redirect_stdout(output)):
                graphics.graphics(Path("."), window, dict(header, export_generation=1), trial, desktop=False)
            self.assertEqual("[M4 Login" in output.getvalue(), visible)

    def captured_window(self, tag):
        root = ROOT / "out/hardware-captures" / tag
        if not (root / "logwin.bin").is_file():
            self.skipTest(f"Local capture {tag} unavailable")
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        window = (root / "logwin.bin").read_bytes()
        return window, reader["header"](window), tag

    def test_round_35_direct_login(self):
        window, header, tag = self.captured_window("m3b-efc4bda1")
        self.assertEqual(report(window, header, tag), "")
        self.assertEqual(report(window, header, tag, configured=True), (
            "[M4 Login 26C5035r] BootLog t=6s 预置卷直接进入登录窗口 WindowServer=106 loginwindow=109 "
            "授权页等待 authd=119 快照=57 首次=36s 末次=148s\n"
            "[M4 Login] SecurityAgent 启动=1 msgbuf t=47.588603s\n"
            "[M4 Login] authorizationhos 启动=1 msgbuf t=158.875829s\n"
            "[M4 Login] UserSelector 启动=1 msgbuf t=68.585690s\n"))

        # Keep msgbuf intact. The 144s and 146s slots bracket the helper's
        # exec at 158.875829s on the kernel clock. A later UserSelector is on the desktop.
        counts = {row[0]: count for count, row in enumerate(graphics._slots(window, header, tag), 1)}
        before = dict(header, slots_written=counts[144])
        after = dict(header, slots_written=counts[146])
        self.assertEqual(report(window, before, tag, configured=True), "")
        self.assertIn("快照=56 首次=36s 末次=146s", report(window, after, tag, configured=True))

    def test_round_35_rejects_unbound_events_and_stale_waits(self):
        window, header, tag = self.captured_window("m3b-efc4bda1")
        for old, new in (
            (b"158.875829", b"xxx.xxxxxx"),
            (b"exit: pid 488 authorizationhos", b"exit: pid 489 authorizationhos"),
            (b"exec: pid 109 loginwindow", b"exec: pid 108 loginwindow"),
            (b"p119(authd)", b"p109(authd)"),
        ):
            with self.subTest(old=old):
                self.assertGreater(window.count(old), 0)
                changed = window.replace(old, new)
                self.assertEqual(report(changed, header, tag, configured=True), "")

    def test_rounds_29_to_31_have_no_completed_handoff(self):
        for tag in ("m3b-6ff739e3", "m3b-471714e0", "m3b-9bbd7a80"):
            with self.subTest(tag=tag):
                self.assertEqual(report(*self.captured_window(tag)), "")

    def test_round_33(self):
        window, header, tag = self.captured_window("m3b-f9ea3683")
        self.assertEqual(report(window, header, tag), (
            "[M4 Login 26C5035r] BootLog t=978s 设置助理已退出 WindowServer=2332 loginwindow=2326 "
            "授权页等待 authd=118 快照=122 首次=990s 末次=1440s\n"
            "[M4 Login] SecurityAgent 启动=1 msgbuf t=998.190658s\n"
            "[M4 Login] authorizationhos 启动=1 msgbuf t=1070.664472s\n"
            "[M4 Login] UserSelector 启动=2 msgbuf t=1013.388812s,1072.773706s\n"))

    def test_round_32(self):
        window, header, tag = self.captured_window("m3b-80dfbce0")
        self.assertEqual(report(window, header, tag), (
            "[M4 Login 26C5035r] BootLog t=1050s 设置助理已退出 WindowServer=2416 loginwindow=2410 "
            "授权页等待 authd=124 快照=103 首次=1066s 末次=1440s\n"
            "[M4 Login] SecurityAgent 启动=1 msgbuf t=1073.981604s\n"
            "[M4 Login] authorizationhos 启动=1 msgbuf t=1156.248414s\n"
            "[M4 Login] UserSelector 启动=3 msgbuf t=1089.005571s,1158.355210s,1244.014345s\n"))
        decoded = ROOT / "out/hardware-captures" / tag / "decoded" / "m3b-80dfbce0-efef196"
        if (decoded / "slots.txt").is_file() and (decoded / "msgbuf.txt").is_file():
            slots = "\n".join(row for _, _, _, row in graphics._slots(window, header, tag))
            self.assertTrue(slots == (decoded / "slots.txt").read_text())
            self.assertTrue(graphics._messages(window, header) == (decoded / "msgbuf.txt").read_bytes())

        # Leave the entire msgbuf intact. The old switch tail and the new
        # page before authorizationhos starts cannot borrow future launches.
        counts = {row[0]: count for count, row in enumerate(graphics._slots(window, header, tag), 1)}
        for second in (794, 1142):
            self.assertEqual(report(window, dict(header, slots_written=counts[second]), tag), "")
        old = b"exit: pid 1905 Setup Assistant"
        self.assertEqual(window.count(old), 1)
        changed = window.replace(old, b"exit: pid 1906 Setup Assistant")
        self.assertEqual(report(changed, header, tag), "")


if __name__ == "__main__":
    unittest.main()
