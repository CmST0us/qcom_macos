"""Offline login waits. Only the optional log windows come from hardware."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import unittest
from unittest.mock import patch

from test_setup_assistant_frames import MOUNT, ROOT, capture, capture_slots, graphics


SLIDE = 0x54000
IMAGE = 0x104000000
ACCOUNT = (0x58560, 0x7BD1C, 0x7CFBC, 0x117350)
SWITCH = (0x58B94, 0x7BEEC, 0x7CFBC, 0x117350)


class AccountEvidenceTests(unittest.TestCase):
    def test_account_exit_must_follow_one_matching_exec(self):
        report = runpy.run_path(str(ROOT / "scripts/50-verify/verify-boot-logs.py"))["account_status"]
        start = "[ 123.42]: exec: pid 209 QcomMacosUser\n"
        done = "[ 456.66]: exit: pid 209 QcomMacosUser status 0\n"
        self.assertIn("属于管理员组", report(start + "exit: pid 209 xpcproxy status 0\n" + done))
        for sample in (done, start, done + start, start * 2 + done, start + done * 2,
                       start + done.rstrip(), start + done + "flags=0x80000exit: pid 209 QcomMacosUser status 0x100\n",
                       start + done.replace("status 0", "status 0x"), start + done.replace("status 0", "status 0???"),
                       start + done.replace("209", "219"), start + done.replace("status 0", "status 0x9"),
                       start + done.replace("status 0", "status 0x100")):
            with self.subTest(sample=sample):
                self.assertNotIn("属于管理员组", report(sample))


def main_stack(role="B", pid=705, slide=SLIDE, image=IMAGE):
    rows = [f"STK{role} p{pid} cache+{slide:x} image={image:x} fperr=0"]
    rows.extend(f"STK{role} {index:02d} 1 2 3 4 5 6 7 8" for index in (1, 9, 17))
    return "\n".join(rows)


def worker(offsets=ACCOUNT, slide=SLIDE, image=IMAGE):
    chain = " ".join(f"{image + offset:x}" for offset in offsets)
    return (f"STKB#6 x1 p327(mbsystemadmi) 1 2 3 4 5 6 {slide + 0x184BBD594:x} 8 9\n"
            f"STKB#6+ a b {chain} c")


class LoginTraceTests(unittest.TestCase):
    @staticmethod
    def switch_stacks():
        # Different synthetic relocations for B, U and T. The UI fixture
        # names loginwindow PID 107 and the B worker names service PID 327.
        setup = main_stack() + "\n" + worker(SWITCH)
        service = (main_stack("U", 327, 0x40000, 0x100000000) +
                   "\nSTKU#2 x1 p-1() 1 2 1805fde88 1000138b0 10000bbac 6 7 8 9\nSTKU#2+ a b")
        login = (main_stack("T", 107, 0, 0x102000000) +
                 "\nSTKT#8 x1 p198(authd) 1 2 3 4 5 6 184bbd594 185173c84 1851738d4"
                 "\nSTKT#8+ 10200bb28 10200b1c0 c")
        return setup, login, service

    def test_switch_chain_requires_one_slot_and_counts_it_once(self):
        setup, login, service = self.switch_stacks()
        complete = "\n".join((setup, login, service))
        duplicate = login[login.index("\nSTKT#"):].replace("#8", "#9")
        extra = service[service.index("\nSTKU#"):].replace("#2", "#5")
        slots = (complete, setup + "\n" + login, setup + "\n" + service, login + "\n" + service,
                 "\n".join((setup, login + duplicate, service + extra)))
        trace = graphics.diagnose_setup_trace(*capture(*slots))
        self.assertEqual((trace.switch_samples, trace.login_service_samples), (4, 3))
        self.assertEqual((trace.switch_chain_samples, trace.switch_chain_first_s, trace.switch_chain_last_s),
                         (2, 0, 8))

    def test_authorization_after_switch_is_bound_to_the_last_session(self):
        setup, login, service = self.switch_stacks()
        start = "[q8b-ui] ws=106 login=107 setup=705\n" + "\n".join((setup, login, service))
        tail = "[q8b-ui] ws=106 login=107 setup=0\n" + login
        trace = graphics.diagnose_setup_trace(*capture_slots(tail, start, tail, start, tail, tail))
        self.assertEqual((trace.authorization_tail_samples, trace.authorization_tail_last_s), (2, 10))
        for different in (tail.replace("p198(authd)", "p199(authd)"), tail.replace("ws=106", "ws=126"),
                          tail.replace("login=107", "login=120"), tail.replace("STKT 09", "STKB 09"),
                          tail.replace("10200bb28", "10200bb29"), tail + "\n" + login, ""):
            with self.subTest(different=different):
                trace = graphics.diagnose_setup_trace(*capture_slots(start, tail, different, tail))
                self.assertEqual((trace.authorization_tail_samples, trace.authorization_tail_last_s), (1, 2))
        window, header, tag = capture_slots(start, tail, tail)
        trace = graphics.diagnose_setup_trace(window.replace(b" t=2s ", b" t=8s "), header, tag)
        self.assertEqual((trace.authorization_tail_samples, trace.authorization_tail_last_s), (0, None))

    def test_switch_chain_rejects_mismatched_roles_peers_and_frames(self):
        setup, login, service = self.switch_stacks()
        complete = "\n".join((setup, login, service))
        for old, new in (
            ("STKB p705", "STKB p706"), ("p327(mbsystemadmi)", "p328(mbsystemadmi)"),
            ("STKU p327", "STKU p328"), ("STKT p107", "STKT p108"),
            ("STKT 17", "STKU 17"), ("STKU 09", "STKT 09"),
            ("STKU#2 x1", "STKU#2 x0"), ("STKU#2", "STKU#1"), ("STKT#8", "STKT#1"),
            ("STKT#8 x1", "STKT#8 x0"), ("STKT#8+", "STKT#9+"), ("STKT#8+", "STKU#8+"),
            ("STKU#2+", "STKU#3+"), ("p198(authd)", "p0(authd)"), ("p198(authd)", "p107(authd)"),
            ("(authd)", "(other)"), ("cache+40000", "cache+0"), ("cache+0 ", "cache+4000 "),
            ("image=100000000", "image=100004000"), ("image=102000000", "image=102004000"),
            ("1805fde88", "0"), ("1000138b0", "0"), ("10000bbac", "0"),
            ("1000138b0 10000bbac 6", "1000138b0 6 10000bbac"),
            ("184bbd594", "0"), ("185173c84", "0"), ("1851738d4", "0"),
            ("10200bb28", "0"), ("10200b1c0", "0"), ("10200bb28", "a 10200bb28"),
        ):
            with self.subTest(old=old, new=new):
                self.assertIn(old, complete)
                trace = graphics.diagnose_setup_trace(*capture(complete.replace(old, new)))
                self.assertEqual((trace.switch_chain_samples, trace.switch_chain_first_s,
                                  trace.switch_chain_last_s), (0, None, None))

        other_peer = login[login.index("\nSTKT#"):].replace("#8", "#9").replace("p198", "p199")
        invalid = (complete.replace(worker(SWITCH), worker()), complete + "\n" + main_stack("T", 107),
                   complete + "\n" + main_stack("U", 328), "\n".join((setup, login + other_peer, service)))
        self.assertEqual(graphics.diagnose_setup_trace(*capture(*invalid)).switch_chain_samples, 0)

    def test_phases_relocation_and_one_sample_per_slot(self):
        first = main_stack() + "\n" + worker()
        duplicate = worker().replace("#6", "#7").replace("x1", "x3")
        relocated = main_stack(slide=0, image=0x102218000) + "\n" + worker(SWITCH, 0, 0x102218000)
        trace = graphics.diagnose_setup_trace(*capture(first + "\n" + duplicate, first, "", relocated))
        self.assertEqual((trace.login_samples, trace.login_first_s, trace.login_last_s), (3, 0, 6))
        self.assertEqual(trace, graphics.SetupTrace(
            valid_samples=3, account_samples=2, account_first_s=0, account_last_s=2,
            switch_samples=1, switch_first_s=6, switch_last_s=6))

    def test_one_worker_requires_sync_xpc_and_the_complete_ordered_chain(self):
        sample = main_stack() + "\n" + worker()
        xpc = f"{SLIDE + 0x184BBD594:x}"
        for old, new in (
            ("p705", "p706"), ("fperr=0", "fperr=2"), ("image=104000000", "image=0"),
            ("cache+54000", "cache+0"), ("image=104000000", "image=104004000"),
            ("#6", "#1"), ("x1", "x0"), ("p327", "p0"), ("p327", "p705"),
            ("mbsystemadmi", "other"), ("STKB#6+", "STKB#7+"), ("STKB#6+", "STKU#6+"),
            ("1 2 3 4 5 6", "1 2 3"), (xpc, "0"), ("10407cfbc", "0"),
            ("104058560", "104058b94"), ("10407bd1c", "10407bd1c 1"),
        ):
            with self.subTest(old=old, new=new):
                self.assertIn(old, sample)
                trace = graphics.diagnose_setup_trace(*capture(sample.replace(old, new)))
                self.assertEqual(trace.login_samples, 0)
        late = sample.replace(xpc, "0") + " " + xpc
        head, tail = sample.split("\nSTKB#6+")
        mixed = sample + "\n" + worker().replace("p327", "p328").replace("#6", "#8")
        both = sample + "\n" + worker(SWITCH).replace("#6", "#7")
        self.assertEqual(graphics.diagnose_setup_trace(*capture(
            late, head, "STKB#6+" + tail, mixed, both, sample + "\n" + main_stack(pid=706))).login_samples, 0)

    def test_service_needs_one_complete_matching_u_stack_in_the_same_slot(self):
        setup = main_stack() + "\n" + worker()
        service = main_stack("U", 327)
        paired = setup + "\n" + service
        bad = (main_stack("U", 328), main_stack("T", 327), service.replace("fperr=0", "fperr=1"),
               service.split("\nSTKU 17")[0], service + "\n" + main_stack("U", 328),
               service + "\n[q8b-ui] setup=705 chooser=327")
        slots = [setup, service, paired, *(setup + "\n" + other for other in bad)]
        trace = graphics.diagnose_setup_trace(*capture(*slots))
        self.assertEqual(trace.login_samples, 2 + len(bad))
        self.assertEqual(trace.login_service_samples, 1)

    def test_requires_one_known_build(self):
        other = MOUNT.replace(b"26C5035r", b"26C5036a")
        paired = "\n".join((main_stack(), worker(), main_stack("U", 327)))
        switch = "\n".join(self.switch_stacks())
        for messages in (b"", other, MOUNT + b"\n" + other):
            with self.subTest(messages=messages):
                self.assertEqual(graphics.diagnose_setup_trace(*capture(paired, switch, messages=messages)),
                                 graphics.SetupTrace())

    def test_display_reports_waits_without_failing(self):
        gop = ("[q8b-gop] stage=10 reg=1 ws=106 open=1/1 copy=1 surface=1 cpu=0/1 "
               "retire=1 fail=0 shot=1/1/00000000")
        window, header, tag = capture(main_stack() + "\n" + worker(), "\n".join(self.switch_stacks()),
                                      self.switch_stacks()[1] + "\n" + gop)
        output = StringIO()
        trial = dict(tag=tag, display=True, profile="data-resume")
        with (patch.object(graphics, "check_export"), patch.object(Path, "read_bytes", return_value=b""),
              patch.object(graphics, "read_frame"), patch.object(graphics, "write_png"),
              patch.object(graphics, "has_visible_content", return_value=True), redirect_stdout(output)):
            graphics.graphics(Path("."), window, dict(header, export_generation=1), trial, desktop=False)
        self.assertIn("mbsystemadministration 的快照=2 首次=0s 末次=2s 同槽 STKU 主线程 PID 匹配=1",
                      output.getvalue())
        self.assertIn("建账等待=1 首次=0s 末次=0s", output.getvalue())
        self.assertIn("会话切换等待=1 首次=2s 末次=2s", output.getvalue())
        self.assertIn("快速用户切换三方同槽等待=1 首次=2s 末次=2s", output.getvalue())
        self.assertIn("loginwindow AuthorizationCopyRights", output.getvalue())
        self.assertIn("仍等待同一 authd，连续快照=1 末次=4s 延续=2s", output.getvalue())
        self.assertNotIn("失败", output.getvalue())

    def captured_trace(self, tag):
        path = ROOT / "out/hardware-captures" / tag / "logwin.bin"
        if not path.is_file():
            self.skipTest(f"Local capture {tag} unavailable")
        header = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))["header"]
        window = path.read_bytes()
        return graphics.diagnose_setup_trace(window, header(window), tag)

    def test_captured_log_windows(self):
        trace = self.captured_trace("m3b-b84e3612")
        self.assertEqual((trace.login_samples, trace.login_first_s, trace.login_last_s), (0, None, None))
        self.assertEqual((trace.account_samples, trace.account_first_s, trace.account_last_s), (0, None, None))
        self.assertEqual((trace.switch_samples, trace.switch_first_s, trace.switch_last_s), (0, None, None))
        self.assertEqual((trace.login_service_samples, trace.switch_chain_samples), (0, 0))

    def test_captured_switch_chain(self):
        for tag, account, switch, paired, chain, tail in (
            ("m3b-983a8b8f", (2, 414, 416), (152, 418, 720), 0, (0, None, None), (0, None)),
            ("m3b-6ff739e3", (2, 430, 434), (76, 438, 738), 78, (76, 438, 738), (5, 758)),
            ("m3b-471714e0", (1, 450, 450), (76, 454, 754), 77, (75, 458, 754), (5, 774)),
            ("m3b-9bbd7a80", (2, 470, 474), (76, 478, 778), 78, (75, 482, 778), (11, 822)),
            ("m3b-80dfbce0", (1, 454, 454), (76, 458, 758), 77, (75, 462, 758), (9, 794)),
        ):
            with self.subTest(tag=tag):
                trace = self.captured_trace(tag)
                self.assertEqual((trace.login_samples, trace.login_first_s, trace.login_last_s),
                                 (account[0] + switch[0], account[1], switch[2]))
                self.assertEqual((trace.account_samples, trace.account_first_s, trace.account_last_s), account)
                self.assertEqual((trace.switch_samples, trace.switch_first_s, trace.switch_last_s), switch)
                self.assertEqual(trace.login_service_samples, paired)
                self.assertEqual((trace.switch_chain_samples, trace.switch_chain_first_s, trace.switch_chain_last_s),
                                 chain)
                self.assertEqual((trace.authorization_tail_samples, trace.authorization_tail_last_s), tail)


if __name__ == "__main__":
    unittest.main()
