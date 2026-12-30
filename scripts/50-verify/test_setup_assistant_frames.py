"""Offline desktop frame and Setup Assistant checks. Keep captures read-only."""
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
import display_log_decoder as graphics  # noqa: E402

TAG = "q8b-12345678"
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
    default_ui = "[q8b-ui] ws=106 login=107 setup=705\n[stacks]\n"
    return capture_slots(*(text if "[q8b-ui]" in text else default_ui + text for text in stacks), messages=messages)


def capture_slots(*rows, messages=MOUNT):
    header = dict(msg_first=1, msg_bytes=len(messages), slot_first=2,
                  slot_blocks=1, slot_count=len(rows), slots_written=len(rows))
    window = bytearray(2 * graphics.BLOCK)
    window[graphics.BLOCK:graphics.BLOCK + len(messages)] = messages
    for index, text in enumerate(rows):
        slot = f"#slot {index} t={index * 2}s tag={TAG}\n{text}\n"
        window.extend(slot.encode().ljust(graphics.BLOCK, b"\0"))
    return window, header, TAG


class DesktopFrameTests(unittest.TestCase):
    desktop = "ws=106 login=109 setup=0 finder=1801 dock=1802 chooser=0"
    setup = "ws=106 login=109 setup=699 finder=0 dock=0 chooser=0"
    shot = "1/1266/568a1b80"

    def slot(self, copies, ui=desktop, shot="0/0/00000000"):
        return (f"[q8b-ui] {ui}\n[q8b-gop] stage=10 reg=1 ws=106 open=1/1 copy={copies} "
                f"surface=1 cpu=0/1 retire=1 fail=0 shot={shot}")

    def published(self, copies=1266):
        return [self.slot(copies, shot=self.shot)] * 6

    def verify(self, rows, *, desktop=True, generation=1266, **metadata):
        window, header, tag = capture_slots(*rows)
        header.update(first_lba=31246080 - graphics.LOG_BLOCKS, window_blocks=graphics.LOG_BLOCKS,
                      export_below=graphics.EXPORT_BLOCKS, export_blocks=graphics.EXPORT_BLOCKS,
                      export_first=0, export_bytes=graphics.FRAME_BYTES, export_generation=generation)
        trial = dict(tag=tag, display=True, profile="data-resume", **metadata)
        with patch.object(Path, "read_bytes", return_value=b""), patch.object(graphics, "read_frame"), \
                patch.object(graphics, "write_png"), patch.object(graphics, "has_visible_content", return_value=True), \
                redirect_stdout(StringIO()) as output:
            graphics.graphics(Path("."), window, header, trial, desktop)
        return output.getvalue()

    def test_direct_desktop_export_between_latches(self):
        rows = [self.slot(1263, self.setup), self.slot(1264), self.slot(1265), *self.published(1267)]
        direct = [row.replace("copy=", "copy=0 direct=").replace("cpu=0/1", "cpu=0/0") for row in rows]
        # Isolate the desktop and SHOT checks from the hardware reports tested in test_dpu_scanout_log.
        for mode in (2, 3):
            with self.subTest(mode=mode), patch("adreno_gpu_log.check_gpu"), patch("dpu_scanout_log.check_dpu") as check:
                output = self.verify(direct, gpu_mode=4, dpu_mode=mode)
                check.assert_called_once()
                self.assertEqual(check.call_args.kwargs["messages"], MOUNT)
                self.assertEqual(check.call_args.kwargs["export_generation"], 1266)
                self.assertIn("[DPU] 1920x1080 frame=1266", output)
                self.assertIn("桌面进程持续运行", output)
                with self.assertRaisesRegex(ValueError, "导出"):
                    self.verify(direct, desktop=False, generation=1267, gpu_mode=4, dpu_mode=mode)
                for index, old, new, reason in (
                        (1, "direct=1264", "direct=1266", "旧帧"),
                        (2, "direct=1265", "direct=1267", "计数范围"),
                        (3, "direct=1267", "direct=1265", "计数范围"),
                        (4, "direct=1267", "direct=1266", "回退"),
                        (5, "direct=1267", "", "direct")):
                    bad = direct.copy()
                    bad[index] = bad[index].replace(old, new)
                    with self.subTest(index=index), self.assertRaisesRegex(ValueError, reason):
                        self.verify(bad, gpu_mode=4, dpu_mode=mode)

    def test_probe_and_legacy_gop_still_require_a_cpu_present(self):
        rows = [self.slot(1264, self.setup), self.slot(1265), *self.published()]
        bad = [row.replace("cpu=0/1", "cpu=0/0") for row in rows]
        self.assertIn("[GOP] 1920x1080 frame=1266", self.verify(rows))
        with self.assertRaisesRegex(ValueError, "IOSurface"):
            self.verify(bad)
        with patch("adreno_gpu_log.check_gpu"), patch("dpu_scanout_log.check_dpu", return_value=1):
            self.assertIn("[GOP] 1920x1080 frame=1266", self.verify(rows, gpu_mode=4, dpu_mode=1))
            with self.assertRaisesRegex(ValueError, "IOSurface"):
                self.verify(bad, gpu_mode=4, dpu_mode=1)

    def test_mixed_present_fails_even_when_direct_covers_the_export(self):
        with patch.object(sys, "path", [str(Path(__file__).resolve().parent), *sys.path]):
            import test_dpu_scanout_log as dpu
        info = dpu.trial()
        original_tag = info.pop("tag")
        info["boot_args"] = info["boot_args"].replace(original_tag, TAG)
        rows = []
        for index, record in enumerate(dpu.records()[:3]):
            shot = "1/13/568a1b80" if index == 2 else "0/0/00000000"
            rows.append(record.partition("\n")[2].replace("[q8b-gop]", f"[q8b-gop] shot={shot}"))
        # Replay just the live samples through both hardware validators.
        with patch("adreno_gpu_log.check_gpu_stop"), patch("dpu_scanout_log._check_stop"), patch("dpu_scanout_log.check_misr"):
            output = self.verify(rows, desktop=False, generation=13, **info)
            self.assertIn("[DPU] 1920x1080 frame=13", output)
            rows[-1] = rows[-1].replace("copy=0 cpu=0/0", "copy=1 cpu=1/0")
            with self.assertRaisesRegex(ValueError, "DPU.*复制"):
                self.verify(rows, desktop=False, generation=13, **info)

    def test_round_104_fallback_fails_the_graphics_entry_point(self):
        directory = ROOT / "out/hardware-captures/m3b-675512cc"
        if not (directory / "logwin.bin").is_file():
            self.skipTest("Round 104 capture unavailable")
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        trial = json.loads((directory / "trial.json").read_text())
        window = (directory / "logwin.bin").read_bytes()
        header = reader["header"](window)
        with patch.object(graphics, "write_png"), redirect_stdout(StringIO()), \
                self.assertRaisesRegex(ValueError, "DPU.*复制"):
            graphics.graphics(directory, window, header, trial, desktop=False)

    def vblank_capture(self, tag, *, desktop):
        directory = ROOT / "out/hardware-captures" / tag
        if not (directory / "logwin.bin").is_file():
            self.skipTest("需要本地硬件 VBlank 采集")
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        trial = json.loads((directory / "trial.json").read_text())
        window = (directory / "logwin.bin").read_bytes()
        with patch.object(graphics, "write_png"), redirect_stdout(StringIO()) as output:
            graphics.graphics(directory, window, reader["header"](window), trial, desktop)
        return output.getvalue()

    def test_vblank_display_capture(self):
        report = self.vblank_capture("m3b-14161f6e", desktop=False)
        self.assertIn("截图帧=491", report)
        self.assertIn("实测 IRQ=60.000 Hz", report)
        self.assertIn("最长连续锁存=11 帧", report)
        self.assertIn("12.731 FPS", report)
        self.assertNotIn("实测锁存=", report)
        self.assertIn("运行末槽=631，终态锁存=665", report)

    def test_vblank_desktop_capture(self):
        report = self.vblank_capture("m3b-38082ed6", desktop=True)
        self.assertIn("截图帧=3020", report)
        self.assertIn("最长连续锁存=629 帧", report)
        self.assertIn("快照估算）=60.054 FPS", report)
        self.assertIn("IRQ 边沿间隔=10.016666 秒", report)
        self.assertIn("INTF6=8294→8895，新增锁存/物理帧=601/601，实测锁存=60.000 FPS", report)
        self.assertIn("运行末槽=3027，终态锁存=3028", report)

    def test_setup_frame_reused_after_process_switch(self):
        # Round 27: the account form had already reached copy 1266 before
        # the simulated switch. A later redraw must not rescue its export.
        rows = [self.slot(1266, self.setup), self.slot(1266), *self.published(), self.slot(1267, shot=self.shot)]
        self.verify(rows, desktop=False)
        with self.assertRaisesRegex(ValueError, "旧帧"):
            self.verify(rows)

    def test_static_desktop_or_copy_during_export(self):
        self.verify([self.slot(1264, self.setup), self.slot(1265), self.slot(1266), *self.published()])
        self.verify([self.slot(1264, self.setup), self.slot(1265), *self.published(1267)])

    def test_direct_login_requires_a_redraw_after_the_first_desktop_sample(self):
        login = self.desktop.replace("finder=1801 dock=1802", "finder=0 dock=0")
        self.verify([self.slot(1265, login), self.slot(1265), *self.published()])
        with self.assertRaisesRegex(ValueError, "旧帧"):
            self.verify([self.slot(1265, login), self.slot(1266), *self.published()])

    def test_round_35_interactive_desktop(self):
        directory = ROOT / "out/hardware-captures/m3b-efc4bda1"
        if not (directory / "logwin.bin").is_file():
            self.skipTest("Round 35 capture unavailable")
        reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
        trial = json.loads((directory / "trial.json").read_text())
        window = (directory / "logwin.bin").read_bytes()
        header = reader["header"](window)
        readings = list(graphics.samples(window, header, trial["tag"], autoreset=840))
        desktop = [(time, gop) for time, ui, gop in readings
                   if graphics._session_pids(ui) == ("106", "109", "0", "0", "755", "753")]
        self.assertEqual((len(desktop), desktop[0][0], desktop[-1][0]), (334, 174, 840))
        self.assertEqual([time for time, gop in desktop if gop["shot"] == "1/1467/fb39080e"],
                         list(range(812, 841, 2)))
        with patch.object(graphics, "write_png"), redirect_stdout(StringIO()) as out:
            graphics.graphics(directory, window, header, trial, desktop=True)
        self.assertIn("预置卷直接进入登录窗口", out.getvalue())
        self.assertIn("桌面进程持续运行", out.getvalue())

    def test_round_36_first_setup_reaches_login_but_not_desktop(self):
        tag = "m3b-8c5a14e3"
        directory = ROOT / "out/hardware-captures" / tag
        if not (directory / "logwin.bin").is_file():
            self.skipTest("Round 36 capture unavailable")
        verify = runpy.run_path(str(ROOT / "scripts/50-verify/verify-boot-logs.py"))["main"]
        with patch.object(graphics, "write_png"), redirect_stdout(StringIO()) as output:
            with patch.object(sys, "argv", ["verify-boot-logs.py", "--tag", tag, "--graphics", "display"]):
                self.assertEqual(verify(), 0)
            with patch.object(sys, "argv", ["verify-boot-logs.py", "--tag", tag, "--graphics", "desktop"]):
                self.assertEqual(verify(), 1)
        text = output.getvalue()
        self.assertIn("已核实 415 槽的实际种子身份 812899f90855", text)
        self.assertIn("认证节点用户一致，账户策略允许认证", text)
        self.assertNotIn("预置管理员", text)
        self.assertIn("OD 密码更改返回错误 错误码=5103 次数=1 首次=486s", text)
        for pid, seconds in ((1341, 494), (2600, 1208)):
            self.assertIn(f"PID={pid} PAM 认证失败 错误码=9 次数=1 首次={seconds}s", text)
        self.assertEqual(text.count("[FAIL]"), 1)
        self.assertIn("Display desktop 验收失败 桌面进程未全部运行", text)

    def test_boot_before_gop_registration_and_desktop_restart(self):
        previous = self.desktop.replace("login=109", "login=107")
        self.verify(["[initproc] pid=1 name=launchd", self.slot(1265, previous),
                     self.slot(1265), *self.published()])

    def test_gop_can_retain_previous_windowserver_only_at_session_boundary(self):
        # The GOP reports the last successful open even after that process exits.
        boundary = self.slot(1265, "ws=0 login=0 setup=0 finder=0 dock=0 chooser=0")
        boundary = boundary.replace("ws=106 open=", "ws=105 open=")
        current = self.slot(1265)
        self.verify([boundary, current, *self.published()])
        with self.assertRaisesRegex(ValueError, "旧帧"):
            self.verify([boundary.replace("copy=1265", "copy=1266"), current, *self.published()])
        with self.assertRaisesRegex(ValueError, "会话发生切换"):
            self.verify([boundary, current.replace("ws=106 open=", "ws=105 open="), *self.published()])

    def test_last_session_change_sets_the_frame_floor(self):
        for previous in (self.desktop.replace("chooser=0", "chooser=301"),
                         self.desktop.replace("finder=1801", "finder=1550"),
                         self.desktop.replace("dock=1802", "dock=0")):
            with self.subTest(previous=previous), self.assertRaisesRegex(ValueError, "旧帧"):
                self.verify([self.slot(1264, self.setup), self.slot(1265), self.slot(1266, previous),
                             self.slot(1266), *self.published()])

    def test_missing_session_or_copy_evidence(self):
        boundary = self.slot(1265, self.setup)
        for prefix in ([], [boundary.replace("setup=699", "")], [boundary.replace("copy=1265", "")],
                       [boundary.replace("copy=1265", "copy=-1")], [self.slot(1265).replace("setup=0", "setup=00")],
                       [boundary, self.slot(1265).replace("dock=1802", "")]):
            with self.subTest(prefix=prefix), self.assertRaises(ValueError):
                self.verify([*prefix, self.slot(1266), *self.published()])

    def test_copy_bounds_and_regressions(self):
        rows = [self.slot(1263, self.setup), self.slot(1264), self.slot(1265), *self.published(1268)]
        for index, count in ((1, 1262), (2, 1267), (3, 1265), (4, 1267), (5, "bad")):
            bad = rows.copy()
            bad[index] = self.slot(count, shot=self.shot) if index >= 3 else self.slot(count)
            with self.subTest(index=index, count=count), self.assertRaises(ValueError):
                self.verify(bad)
        with self.assertRaisesRegex(ValueError, "回退"):
            self.verify([self.slot(1266, self.setup), *rows])

    def test_published_frame_and_session_must_remain_stable(self):
        rows = [self.slot(1264, self.setup), self.slot(1265), *self.published()]
        for changed in ("1266/568a1b80", "finder=1801", "ws=106", "copy=1266"):
            bad = rows.copy()
            bad[4] = bad[4].replace(changed, "")
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                self.verify(bad)
        with self.assertRaisesRegex(ValueError, "十秒"):
            self.verify(rows[:-1])

    def test_live_session_pids_must_be_distinct(self):
        rows = [self.slot(1264, self.setup), self.slot(1265), *self.published()]
        for original, duplicate in (("dock=1802", "dock=1801"), ("finder=1801", "finder=106"),
                                    ("login=109", "login=106"), ("setup=699", "setup=109")):
            bad = [row.replace(original, duplicate) for row in rows]
            with self.subTest(duplicate=duplicate), self.assertRaisesRegex(ValueError, "PID 重复"):
                self.verify(bad)

    def test_conflicting_observations_and_out_of_range_pids(self):
        rows = [self.slot(1264, self.setup), self.slot(1265), *self.published()]
        for original, replacement in (("dock=1802", "dock=0 dock=1802"), ("dock=1802", "dock=100000"),
                                      ("[q8b-ui]", "[q8b-ui] finder=0\n[q8b-ui]"),
                                      ("[q8b-gop]", "[q8b-gop] fail=1\n[q8b-gop]")):
            with self.subTest(replacement=replacement), self.assertRaises(ValueError):
                self.verify([row.replace(original, replacement) for row in rows])

    def test_continuity_uses_the_capture_clock(self):
        rows = [self.slot(1264, self.setup), self.slot(1265), self.slot(1266), *self.published()]
        records = list(graphics.samples(*capture_slots(*rows)))

        def gap(index, seconds):
            return [(t + (seconds if i >= index else 0), ui, gop) for i, (t, ui, gop) in enumerate(records)]

        # A long RAM trial samples every 4s in the middle and every 2s
        # around publication. BootLog timestamps are in whole seconds.
        graphics._check_desktop(gap(1, 2), 1266, "")
        graphics._check_desktop(gap(5, 1), 1266, "")
        for index, delay in ((1, 60), (3, 60), (4, 2), (6, 60), (8, 60)):
            with self.subTest(index=index, delay=delay), self.assertRaisesRegex(ValueError, "采样中断"):
                graphics._check_desktop(gap(index, delay), 1266, "")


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
        server = stack().replace("STKB", "STKT").replace("p705", "p189")
        pairs = capture(record, server, record + "\n" + server.replace("p189", "p781"),
                        record + "\n" + server.replace("fperr=0", "fperr=2"),
                        record + "\n" + server, record + "\n" + server.split("\nSTKT 17")[0])
        self.assertEqual(graphics.diagnose_setup_trace(*pairs), graphics.SetupTrace(
            valid_samples=5, network_samples=5, network_first_s=0, network_last_s=10,
            network_service_samples=1))
        cache, base = 0x11354000, 0x10474C000
        worker = (f"STKT#3 x2 p-1() 1 2 3 4 5 6 {cache + 0x184BBD594:x} 8 9\n"
                  f"STKT#3+ a b {cache + 0x207E8F8D4:x} {cache + 0x207E9207C:x} {base + 0x105170:x}")
        paired = "\n".join((record, server, worker))
        for bad in (paired.replace("STKT#3+", "STKT#4+"), paired.replace("STKT#3+", "STKU#3+"),
                    paired.replace("p189 cache", "p779 cache"), paired.replace("1 2 3 4 5 6", "1 2 3"),
                    paired.replace(f"{cache + 0x184BBD594:x}", "0"), paired.replace(f"{base + 0x105170:x}", "0"),
                    paired.replace("image=10474c000", "image=104750000")):
            with self.subTest(stack=bad):
                self.assertEqual(graphics.diagnose_setup_trace(*capture(bad)).activation_query_samples, 0)
        verified = graphics.diagnose_setup_trace(*capture(paired))
        self.assertEqual((verified.activation_query_samples, verified.setup_worker_queries), (1, 1))
        background = paired.replace("peer=189", "peer=0")
        self.assertEqual(graphics.diagnose_setup_trace(*capture(background)),
                         graphics.SetupTrace(valid_samples=1, setup_worker_queries=1))
        for invalid in (background.replace("STKB#3 x1", "STKB#1 x1"),
                        background.replace("p705 cache", "p708 cache"), background + "\n" + server,
                        background + "\nSTKB#4 x1 p784(mdmclient) 1 2"):
            self.assertEqual(graphics.diagnose_setup_trace(*capture(invalid)).setup_worker_queries, 0)

        chooser = ("[q8b-ui] chooser=329 setup=0\nSTKU p329 cache+abcd image=1234 fperr=2\n"
                   "STKU#3 x1 p189(mdmclient) 1 2\n")
        groups = capture(chooser + server + "\n" + worker, chooser + server.replace("p189", "p779") + "\n" + worker,
                         chooser.replace("chooser=329", "chooser=0"), chooser + "STKU#4 x1 p191(mdmclient) 1 2")
        self.assertEqual(graphics.diagnose_setup_trace(*groups),
                         graphics.SetupTrace(chooser_peers=2, chooser_queries=1))

    def test_chooser_render_queue_requires_same_slot_query_and_workloop_stack(self):
        # Unslid 26C5035r addresses. The captured round exercises the actual slide.
        chooser = (
            "[q8b-ui] chooser=328 setup=0\n"
            "STKU p328 cache+0 image=102a64000 pc=18054aa70 lr=1855b8b84 fperr=0 peer=-1/e1\n"
            "STKU trap=375 x0=1 x1=2 x2=1 x3=2 x4=1\n"
            "STKU 01 1855b9560 1855a57dc 1855a5328 196d78b84 1855af5a0 1855a5490 18de28098 18e02bfa0\n"
            "STKU 09 1 2 3 4 5 6 7 8\n"
            "STKU 17 1 2 3 4 5 6 7 8\n"
            "STKU kern st=1 hint=16 ev=1\n"
            "STKU#22 x1 p185(mdmclient) 1 2 3 4 5 6 7 8 9")
        service = stack(slide=0, image=0x102DF4000).replace("STKB", "STKT").replace("p705", "p185")
        worker = ("STKT#2 x3 p-1() 1 2 3 4 5 6 184bbd594 8 9\n"
                  "STKT#2+ a b 207e8f8d4 207e9207c 102ef9170")
        paired = "\n".join((service, worker, chooser))
        self.assertEqual(graphics.diagnose_setup_trace(*capture(paired)),
                         graphics.SetupTrace(chooser_peers=1, chooser_queries=1, chooser_render_queue_waits=1))

        for old, new in (
            ("pc=18054aa70", "pc=18054aa74"), ("lr=1855b8b84", "lr=1855b8b80"),
            ("STKU p328 cache+0", "STKU p328 cache+4000"), ("196d78b84", "196d79a5c"),
            ("1855a57dc", "0"), ("1855a5490", "0"), ("STKU 09", "STKT 09"),
            ("STKU 17", "STKU#2 17"), ("trap=375", "trap=3750"), ("STKU trap", "STKT trap"),
            ("st=1", "st=4"), ("hint=16", "hint=14"), ("hint=16", "hint=160"),
            ("STKU kern", "STKT kern"), ("STKU kern", "[other]\nSTKU kern"),
            ("lr=1855b8b84 fperr=0", "lr=1855b8b84 fperr=1"),
        ):
            with self.subTest(old=old, new=new):
                sample = capture(paired.replace(old, new))
                self.assertEqual(graphics.diagnose_setup_trace(*sample),
                                 graphics.SetupTrace(chooser_peers=1, chooser_queries=1))

        for bad in (paired.replace("chooser=328", "chooser=329"), paired.replace("p185(mdmclient)", "p185()"),
                    paired.replace("STKT p185", "STKT p186"), paired.replace("STKT#2+", "STKT#3+"),
                    paired.replace("207e9207c", "0"), paired + "\nSTKU#7 x1 p186(mdmclient) 1 2",
                    paired + "\n" + chooser.split("\n", 1)[1], paired + "\n" + service):
            with self.subTest(record=bad):
                self.assertEqual(graphics.diagnose_setup_trace(*capture(bad)).chooser_render_queue_waits, 0)
        split = capture(chooser, service + "\n" + worker)
        self.assertEqual(graphics.diagnose_setup_trace(*split), graphics.SetupTrace(chooser_peers=1))
        other = MOUNT.replace(b"26C5035r", b"26C5036a")
        for messages in (b"", other, MOUNT + b"\n" + other):
            with self.subTest(messages=messages):
                self.assertEqual(graphics.diagnose_setup_trace(*capture(paired, messages=messages)),
                                 graphics.SetupTrace())

    def test_orderly_shutdown_preserves_the_deadline_sample(self):
        screen = "[q8b-gop] shot=1/42/00000000 fail=0"
        stopped = screen + "\n[reset]\nq8b-psci off=1 reset=1\nautoreset: orderly reboot started"
        launchd = graphics._SHUTDOWN_EVENT + b"\n"
        trial = capture(screen, screen, stopped, stopped, messages=launchd)
        self.assertEqual([s for s, _, _ in graphics.samples(*trial)], [0, 2, 4, 6])
        self.assertEqual([s for s, _, _ in graphics.samples(*trial, autoreset=2)], [0, 2])
        for bad in (capture(screen, screen, stopped), capture(screen, stopped, messages=launchd),
                    capture(screen, screen, stopped, screen, messages=launchd),
                    capture(screen, screen, stopped.replace("1/42", "1/43"), messages=launchd),
                    capture(screen, screen, stopped.replace("fail=0", "fail=1"), messages=launchd)):
            with self.assertRaisesRegex(ValueError, "关机"):
                list(graphics.samples(*bad, autoreset=2))
        gone = stopped + "\n[q8b-ui] ws=0 login=107 setup=705"
        exit_ws = b"exit: pid 106 WindowServer status 0x9 reason 2:9 flags 0\n"
        ordered = capture(screen, screen, gone, messages=launchd + exit_ws)
        self.assertEqual(len(list(graphics.samples(*ordered, autoreset=2))), 2)
        for wrong in (exit_ws + launchd, launchd, launchd + exit_ws.replace(b"106", b"109"),
                      launchd + b"exit: pid 106 WindowServer status 0",
                      launchd + b"exit: pid 106 WindowServer status 0x5\n" + exit_ws,
                      launchd + exit_ws.replace(b"0x9", b"0x5")):
            with self.assertRaisesRegex(ValueError, "WindowServer"):
                list(graphics.samples(*capture(screen, screen, gone, messages=wrong), autoreset=2))
        resurrected = capture(screen, screen, gone, stopped, messages=launchd + exit_ws)
        with self.assertRaisesRegex(ValueError, "WindowServer"):
            list(graphics.samples(*resurrected, autoreset=2))
        unrelated = capture(screen, screen, stopped.replace("[reset]", "[other]"))
        self.assertEqual(len(list(graphics.samples(*unrelated, autoreset=2))), 3)

    def test_native_dock_quit_requires_the_two_exact_exit_stacks(self):
        before = "[q8b-ui] ws=106 login=108 setup=0 finder=722 dock=720 chooser=0\n"
        screen = "[q8b-gop] shot=1/42/00000000 fail=0"
        deadline = before + "[timebase] absolute=48000000 second=24000000\n" + screen
        stopped = ("[q8b-ui] ws=0 login=108 setup=0 finder=722 dock=0 chooser=0 wsstatus=0\n"
                   + screen + "\n[reset]\nq8b-psci off=1 reset=1\nautoreset: orderly reboot started")
        messages = (MOUNT + b"\nexec: pid 106 WindowServer\nexec: pid 720 Dock\n"
                    b"[  2.190000]: System shutdown initiated by kernel - launchd got a SIGTERM\n"
                    + graphics._SHUTDOWN_EVENT + b"\n"
                    b"exit-trace: pid 106 WindowServer status 0 cache+22bc000 frames "
                    b"18280c5dc 18288a9c4 184a321d8 184a32104 184b94428 184a32844 184a327a0 184a33190 184a32fd4\n"
                    b"exit: pid 106 WindowServer status 0\n"
                    b"exit-trace: pid 720 Dock status 1 cache+22bc000 frames "
                    b"18280c5dc 18288a9c4 10030cef8 10030b6f8 1002e6230 182774f90 0 0 0\n"
                    b"exit: pid 720 Dock status 0x100\n"
                    b"[Subsystem: launchd] [Event: shutdown] shutdown DOMAIN_DEACTIVATE -> WRITE_DISABLED\n")

        def verify(log, native=True, **changes):
            blob, header, tag = capture_slots(before + screen, deadline, stopped, messages=log)
            header.update(state=2, write_errors=0, msg_head=len(log))
            header.update(changes)
            return list(graphics.samples(blob, header, tag, autoreset=2, native_desktop=native))

        output = StringIO()
        with redirect_stdout(output):
            self.assertEqual(len(verify(messages)), 2)
        self.assertIn("Dock 退出码 1", output.getvalue())
        for kwargs in (dict(native=False), dict(msg_head=len(messages) + 1), dict(write_errors=1)):
            with self.subTest(kwargs=kwargs), self.assertRaisesRegex(ValueError, "Dock"):
                verify(messages, **kwargs)
        for old, bad in ((b"26C5035r", b"26C5036a"), (b"2.190000", b"1.190000"),
                         (b"10030cef8", b"10030cef4"), (b"1002e6230", b"1002e6234"),
                         (b"184a321d8", b"184a321dc"), (b"status 1 cache+", b"status 0 cache+"),
                         (b"exit-trace: pid 720 ", b"exit-trace: pid 721 "), (b"WRITE_DISABLED", b""),
                         (b"Dock status 0x100\n", b"Dock status 0x100 reason 2:9 flags 0\n"),
                         (b"WindowServer status 0\n", b"WindowServer status 0xb\n")):
            with self.subTest(change=old), self.assertRaises(ValueError):
                verify(messages.replace(old, bad))
        for duplicate in (b"exec: pid 720 Dock\n", b"exit: pid 720 Dock status 0x100\n"):
            with self.assertRaises(ValueError):
                verify(messages + duplicate)

    def test_activation_counter_status(self):
        self.assertIsNone(graphics.activation_status({}))
        self.assertIsNone(graphics.activation_status(dict(actruns="1", actexits="1", actstatus="?")))
        ui = dict(actruns="1", actexits="0", actstatus="0")
        self.assertEqual(graphics.activation_status(ui), "[mobileactivationd] 启动=1 退出=0")
        ui.update(actexits="1", actstatus="134")
        self.assertIn("最近状态=0x86 信号=6", graphics.activation_status(ui))
        ui.update(actruns="2", actexits="2", actstatus=str(78 << 8))
        self.assertIn("最近状态=0x4e00 退出码=78", graphics.activation_status(ui))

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
        trial = dict(tag=tag, display=True, profile="data-resume")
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
                                               first_s=336, last_s=540, chooser_peers=101,
                                               chooser_image_waits=86, chooser_render_waits=9), "NO_OWNERS_ALERT"),
            ("m3b-fb7c0550", graphics.SetupTrace(valid_samples=244, network_samples=111,
                                               network_first_s=620, network_last_s=840,
                                               chooser_peers=183, chooser_image_waits=165,
                                               chooser_render_waits=12), "仍在初始设置"),
            ("m3b-d4c5ced0", graphics.SetupTrace(valid_samples=300, network_samples=249,
                                               network_first_s=482, network_last_s=1440,
                                               chooser_peers=99, chooser_queries=99,
                                               chooser_image_waits=89, chooser_render_waits=8,
                                               network_service_samples=249, activation_query_samples=249,
                                               setup_worker_queries=296), "仍在初始设置"),
            ("m3b-4bb9319e", graphics.SetupTrace(chooser_peers=48, chooser_image_waits=36,
                                               chooser_render_waits=8), "仍在初始设置"),
            ("m3b-9d40675a", graphics.SetupTrace(chooser_peers=49, chooser_queries=49,
                                               chooser_image_waits=33, chooser_render_waits=13), "仍在初始设置"),
            ("m3b-ef0ba252", graphics.SetupTrace(chooser_peers=72, chooser_queries=72,
                                               chooser_render_queue_waits=68), "GOP 画面接近纯色，缺少可见界面内容$"),
            ("m3b-b369d6ac", graphics.SetupTrace(valid_samples=288, network_samples=184,
                                               network_first_s=354, network_last_s=720,
                                               network_service_samples=184, activation_query_samples=184,
                                               setup_worker_queries=283, chooser_peers=55, chooser_queries=55,
                                               chooser_render_waits=8), "仍在初始设置"),
            ("m3b-87cba020", graphics.SetupTrace(valid_samples=234, setup_worker_queries=228,
                                               chooser_peers=113, chooser_queries=113,
                                               chooser_render_waits=9), "仍在初始设置"),
            ("m3b-b84e3612", graphics.SetupTrace(valid_samples=222, setup_worker_queries=217,
                                               chooser_peers=61, chooser_queries=61,
                                               chooser_render_waits=8, chooser_render_queue_waits=1), "仍在初始设置"),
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
                if expected.chooser_peers:
                    self.assertIn(f"同槽对端等待 getUCRTDEPEnrollmentState={expected.chooser_queries} "
                                  f"其中主线程 RenderBox 同步排队={expected.chooser_render_queue_waits}", output.getvalue())
                    self.assertIn(f"MPSImage={expected.chooser_image_waits} RenderBox={expected.chooser_render_waits}",
                                  output.getvalue())
                if expected.setup_worker_queries:
                    self.assertIn(f"工作线程与同槽注册查询配对={expected.setup_worker_queries} "
                                  f"主线程等待网络页查询={expected.network_samples}", output.getvalue())
                if expected.hits:
                    self.assertIn("NO_OWNERS_ALERT 首次=336s 末次=540s", output.getvalue())
                    self.assertIn("完整命中=103 疑似截断=1 有效样本=176", output.getvalue())
                elif expected.network_samples:
                    self.assertIn(f"mdmclient 回复设备注册查询，命中={expected.network_samples} "
                                  f"首次={expected.network_first_s}s 末次={expected.network_last_s}s", output.getvalue())
                    self.assertNotIn("NO_OWNERS_ALERT", output.getvalue())
                    if tag == "m3b-d4c5ced0":
                        self.assertIn("有序关机前最后一次采样 t=1440s，关机阶段快照=1", output.getvalue())
                        self.assertIn("启动=18 退出=18 最近状态=0x5 信号=5", output.getvalue())
                        self.assertIn("getUCRTDEPEnrollmentState=249", output.getvalue())
                elif not expected.valid_samples:
                    self.assertNotIn("[Setup", output.getvalue())


if __name__ == "__main__":
    unittest.main()
