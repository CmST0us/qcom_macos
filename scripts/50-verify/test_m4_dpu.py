"""Replay synthetic SHLOG001 slots through the normal graphics decoder."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from m4_graphics import BLOCK, _slots  # noqa: E402
from m5_dpu import capture_dpu_stop, check_dpu, check_misr  # noqa: E402
from m5_gpu import check_gpu  # noqa: E402


TAG = "m3b-1234abcd"
ARGS = (f"build-tag={TAG} q8b-ram=1 q8b-uart=1 data-persist=0 q8b-metal=2 q8b-gpu=4 "
        "dpu-scanout=0 gop-hw-vblank=0 vmm-hide=WindowServer autoreset=104")
GPU = ("[q8b-gpu] mode=4 stage=92 rc=0 irq=0 fsr=0/400/400 id=4c017e09/30000007/5511 "
       "va=48 routes=1/2 ack=5 gx=1 zap=6 cp=89 fence=2/2 scratch=690c002 rb=40/40 fault=0 "
       "open=2/1 err=0/0/0 test=52/1/0 probe=52/4/4 apps=3")
STOP = "[q8b-dpu] mode=2 rc=0 stop=1 base=c6200000 flip=14/14 copy=0/0/0 err=0/0/0 pin=14/14"
IDLE = ("[q8b-dpu] mode=2 rc=0 pipe=2/6 base=c6200000 frame=6000 us=100000000 wr=0 err=0/0/0 "
        "ws=0 surf=0/0 addr=0 fmt=0 ref=0 fence=0/0 flip=0/0 copy=0/0/0 pin=0/0")
RESET = "[reset]\nq8b-psci off=1 reset=1\nautoreset: orderly reboot started"


def trial(mode=2):
    return dict(tag=TAG, ram_trial="setup", gpu_mode=4, dpu_mode=mode, gpu_drain_report=True,
                metal_shader_test=True, metal_device_check=True, boot_args=f"{ARGS} q8b-dpu={mode}")


def records(mode=2):
    rows = []
    for i in range(3):
        seconds = 100 + 2 * i
        n, surface = 12 + i, 17 + i
        if mode == 1:
            gop = f"copy={n} cpu={n}/0"
            dpu = (f"[q8b-dpu] mode=1 ver=80000000 start=613 hw={seconds * 60} "
                   f"pitch=7680 offer={n} formats={n}/0/0")
        else:
            gop = f"copy=0 cpu=0/0 direct={n}"
            addr = "10000000" if n % 2 else "10800000"
            dpu = (f"[q8b-dpu] mode=2 rc=0 pipe=2/6 base={addr} frame={seconds * 60} "
                   f"us={seconds * 1000000} wr={2 * n} err=0/0/0 ws=66 surf={surface}/{surface} "
                   f"addr={addr} fmt=42475241 ref={surface} fence={41 + i}/{42 + i} flip={n}/{n} "
                   f"copy=0/0/0 pin={n}/{n - 1}")
        rows.append(f"#slot {i} t={seconds}s tag={TAG}\n"
                    f"[q8b-gop] stage=10 reg=1 open=1/1 ws=66 fail=0 status=0 surface={n} retire={n} {gop}\n"
                    f"{dpu}\n{GPU} jobs={42 + i}/{40 + i} ws=66/{33 + i}\n"
                    f"[q8b-ui] ws=66 render=0\n"
                    f"[timebase] frequency=19200000 physical={seconds * 19200000} virtual=0\n")
    if mode == 2:
        rows.append(f"#slot 3 t=106s tag={TAG}\n{STOP}\n{RESET}\n")
    return rows


def replay(rows, info=None, end=104, *, gpu=False, directory=None):
    info = trial() if info is None else info
    tag = info.get("tag", TAG)
    window = b"".join(row.encode("ascii").ljust(BLOCK, b"\0") for row in rows)
    header = dict(slot_first=0, slot_blocks=1, slots_written=len(rows), slot_count=len(rows))
    with redirect_stdout(StringIO()) as output:
        if gpu:
            check_gpu(info, _slots(window, header, tag), end)
        mode = check_dpu(info, _slots(window, header, tag), end, directory=directory)
    return mode, output.getvalue()


def misr_rows():
    # Round 107. The same physical pages are reused for different pixel contents.
    rows = []
    for generation, addr, fp, fence, frames, crc in (
            (1, "10000000", "956cc297", 4, (2137, 2139, 2141), "00000000"),
            (4, "10800000", "816610d7", 12, (2774, 2776, 2779), "00000000"),
            (16, "10800000", "816610d7", 161, (3005, 3007, 3010), "105f3c8c"),
            (64, "10800000", "816610d7", 306, (3184, 3186, 3189), "ffd71ae1")):
        for start, end in zip(frames, frames[1:]):
            rows.append((f"[Q8B] DPU MISR generation={generation} addr={addr} fp={fp} fence={fence} "
                         f"ok=1 hw={start}/{end} ctl=81000301 crc={crc} restore=1000000/1000000\n").encode())
    return rows


class MisrEvidence(unittest.TestCase):
    def test_export_uses_the_confirmed_generation_and_its_own_pair(self):
        initial = b"".join(misr_rows()).replace(b"\n", b" shot=0\n")
        shot = b"".join(misr_rows()[-2:]).replace(b"\n", b" shot=1\n")
        shot = shot.replace(b"3184", b"8531").replace(b"3186", b"8534").replace(b"3189", b"8536")
        self.assertEqual(check_misr(initial + shot, 64, shot_generation=64)[64], 0xffd71ae1)
        with self.assertRaises(ValueError):
            check_misr(initial + shot.replace(b"306", b"307"), 64, shot_generation=64)

        later = shot.replace(b"generation=64", b"generation=1364").replace(b"306", b"1604")
        later = later.replace(b"ffd71ae1", b"f013abe0")
        self.assertEqual(check_misr(initial + later, 1370, shot_generation=1364)[1364], 0xf013abe0)
        for obs in ((0x816610d7, 1603), (0x816610d8, 1604)):
            with self.subTest(obs=obs), self.assertRaisesRegex(ValueError, "锁存快照"):
                check_misr(initial + later, 1370, shot_generation=1364, observations={1364: obs})
        for missing in (initial, initial + later.replace(b"shot=1", b"shot=0"), initial + later * 2):
            with self.assertRaises(ValueError):
                check_misr(missing, 1370, shot_generation=1364)
        for wrong in (None, True, 0, 64, 1363, 1371):
            with self.subTest(generation=wrong), self.assertRaises(ValueError):
                check_misr(initial + later, 1370, shot_generation=wrong)

    def test_round_107_and_short_trial(self):
        rows = misr_rows()
        rows[0] = b"[   38.528527]: " + rows[0]
        rows[1] = b"unrelated\n[   38.542278]: " + b"x" * 437 + rows[1]
        rows[2] = b"kernel continuation" + rows[2]
        messages = b"".join(rows)
        expected = {1: 0, 4: 0, 16: 0x105f3c8c, 64: 0xffd71ae1}
        self.assertEqual(check_misr(messages, 558), expected)
        self.assertEqual(check_misr(messages), expected)
        short = b"".join(rows[:4]).replace(b"crc=00000000", b"crc=00000001", 2)
        self.assertEqual(check_misr(short, 15), {1: 1, 4: 0})
        # Q8BDpuMisr accepts the minimal control echo, idle zero and uint32 wrap.
        short = short.replace(b"81000301", b"300").replace(b"1000000/1000000", b"0/0")
        short = short.replace(b"2137/2139", b"4294967294/0").replace(b"2139/2141", b"0/2")
        self.assertEqual(check_misr(short), {1: 1, 4: 0})

    def test_pairs_must_start_at_one_and_cover_the_sampling_schedule(self):
        rows = misr_rows()
        for bad in ([], rows[:2], rows[:4], rows[2:], rows[1:], rows[:-1], rows[:2] + rows[4:],
                    rows[:2] + rows, rows + rows[-2:], rows[:4] + rows[6:] + rows[4:6],
                    [rows[0], rows[2], rows[1], *rows[3:]]):
            with self.subTest(rows=len(bad)), self.assertRaises(ValueError):
                check_misr(b"".join(bad))
        static = b"".join(rows).replace(b"00000000", b"105f3c8c").replace(b"ffd71ae1", b"105f3c8c")
        with self.assertRaises(ValueError):
            check_misr(static)
        for last in (64, 15, True, -1, 1 << 32, "16"):
            with self.subTest(last=last), self.assertRaises(ValueError):
                check_misr(b"".join(rows[:6]), last)

    def test_reject_malformed_or_ambiguous_kernel_events(self):
        rows = misr_rows()
        line = rows[-1]
        with self.assertRaises(ValueError):
            check_misr(b"".join(rows).decode())
        for bad in (line[:-1], line[:-4] + b"\n", line[:-1] + b" crc=ffd71ae1\n", line[:-1] + line,
                    b"[Q8B] DPU MISR " + line, b"[ 2.0]: [ 3.0]: " + line, b"[ 2.1234567]: " + line,
                    b"\0" + line, line.replace(b"[Q8B]", b"[other]"), line.replace(b"ok=1", b"ok=0"),
                    line.replace(b"64", b"064"), line.replace(b"ffd71ae1", b"ffd71ae"),
                    line.replace(b"816610d7", b"816610d\xff"), line.replace(b"3189", b"4294967296")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                check_misr(b"".join(rows[:-1]) + bad)
        with self.assertRaises(ValueError):
            check_misr(b"".join(rows) + b"[Q8B] DPU MISR generation=")

    def test_reject_unstable_or_disconnected_samples(self):
        rows = misr_rows()
        for old, new in ((b"10800000", b"10000000"), (b"816610d7", b"816610d8"), (b"306", b"307"),
                         (b"ffd71ae1", b"105f3c8c"), (b"81000301", b"300"), (b"1000000/1000000", b"0/0"),
                         (b"3186/3189", b"3184/3186"), (b"3186/3189", b"3187/3189"),
                         (b"3186/3189", b"3186/3187"), (b"3189", b"3185"), (b"3189", b"4294967295")):
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                check_misr(b"".join(rows[:-1]) + rows[-1].replace(old, new))

    def test_matching_pairs_still_require_valid_hardware_and_new_writes(self):
        messages = b"".join(misr_rows())
        for old, new in ((b"addr=10000000", b"addr=10800000"), (b"10800000", b"c6200000"),
                         (b"956cc297", b"00000000"), (b"fence=4", b"fence=2"), (b"306", b"161"),
                         (b"306", b"4294967296"), (b"3184", b"3008"), (b"2137", b"4294967295"),
                         (b"81000301", b"81000101"), (b"81000301", b"81000201"), (b"81000301", b"81000701"),
                         (b"1000000/1000000", b"1000000/0"), (b"1000000/1000000", b"1/1")):
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                check_misr(messages.replace(old, new))
        for old, new in ((b"81000301", b"300"), (b"1000000/1000000", b"0/0")):
            with self.subTest(old=old, new=new), self.assertRaises(ValueError):
                check_misr(messages.replace(old, new, 2))


class DpuEvidence(unittest.TestCase):
    def reject_changes(self, index, changes, *, mode=2):
        for old, new in changes:
            with self.subTest(old=old, new=new):
                rows = records(mode)
                self.assertIn(old, rows[index])
                rows[index] = rows[index].replace(old, new, 1)
                with self.assertRaises(ValueError):
                    replay(rows, trial(mode))

    def test_probe_and_direct_are_distinct(self):
        for mode in (1, 2):
            with self.subTest(mode=mode):
                result, output = replay(records(mode), trial(mode), gpu=True)
                self.assertEqual(result, mode)
                self.assertIn("60.000 Hz", output)
                self.assertIn("只读探测" if mode == 1 else "BGRA 直扫", output)
        with self.assertRaises(ValueError):
            replay(records(1))
        with self.assertRaises(ValueError):
            replay(records(), trial(1))

    def test_cpu_history_and_uncommitted_tail(self):
        legacy = {"boot_args": "dpu-scanout=0 gop-hw-vblank=0"}
        rows = [f"#slot 0 t=100s tag={TAG}\n[q8b-gop] copy=15 cpu=0/15\n\0{STOP}"]
        self.assertEqual(replay(rows, legacy), (None, ""))
        with self.assertRaises(ValueError):
            replay(rows, trial(1), 100)
        with self.assertRaises(ValueError):
            replay(records(), legacy)
        rows = records()
        rows[-1] = rows[-1].replace(STOP, "\0" + STOP)
        with self.assertRaises(ValueError):
            replay(rows)

    def test_trial_selectors_and_types(self):
        for key, values in (("dpu_mode", (0, 1, 3, True, 2.0, "2", None)),
                            ("gpu_mode", (3, 4.0, "4", None)), ("tag", ("m3b-7654abcd", None))):
            for value in values:
                with self.subTest(key=key, value=value), self.assertRaises(ValueError):
                    replay(records(), dict(trial(), **{key: value}))
        args = trial()["boot_args"]
        for word in ("q8b-dpu=2", "q8b-gpu=4", "q8b-metal=2", "dpu-scanout=0",
                     "gop-hw-vblank=0", "vmm-hide=WindowServer", f"build-tag={TAG}"):
            for bad in (args.replace(word, ""), args + " " + word, args.replace(word, word.split("=")[0] + "=9")):
                with self.subTest(args=bad), self.assertRaises(ValueError):
                    replay(records(), dict(trial(), boot_args=bad))
        with self.assertRaises(ValueError):
            replay(records(), dict(trial(), boot_args=args + " fb-gpu=1"))
        missing = trial()
        del missing["dpu_mode"]
        with self.assertRaises(ValueError):
            replay(records(), missing)

    def test_reject_duplicate_malformed_or_foreign_slots(self):
        line = records()[1].splitlines()[2]
        self.reject_changes(1, ((line, line + "\n" + line), (line, ""), (line, "old " + line),
                                (line, line + " rc=0"), (line, line + " " * 401), ("mode=2", "mode=1"),
                                ("err=0/0/0", "err=0/0"), ("wr=26", "wr=4294967296"),
                                ("wr=26", "wr=+26"), ("rc=0", "rc=1"), ("#slot 1", "#slot 0"),
                                (TAG, "m3b-01020304"), (TAG, TAG + " tag=m3b-99999999"),
                                ("t=102s", "t=100s"), (line, "#slot 1\n" + line)))
        with self.assertRaises(ValueError):
            replay(records(), end=103)

    def test_probe_uses_live_hardware_and_physical_time(self):
        self.reject_changes(1, (("ver=80000000", "ver=0"), ("start=613", "start=614"),
                                ("hw=6120", "hw=6000"), ("hw=6120", "hw=4294967295"),
                                ("pitch=7680", "pitch=3840"), ("offer=13", "offer=1"),
                                ("formats=13/0/0", "formats=1/0/0"),
                                ("frequency=19200000", "frequency=0"), ("physical=", "physical=1 physical="),
                                ("physical=1958400000", "physical=1920000000"), ("[timebase]", "[old]")), mode=1)

    def test_probe_without_offers_is_only_a_running_display_clock(self):
        # Round 102 had a live 60 Hz counter and completed GPU jobs, but
        # WindowServer had not offered an IOSurface to the display path.
        rows = records(1)
        for i, row in enumerate(rows):
            n = 12 + i
            rows[i] = row.replace(f"pitch=7680 offer={n} formats={n}/0/0", "pitch=0 offer=0 formats=0/0/0")
        with self.assertRaisesRegex(ValueError, "IOSurface"):
            replay(rows, trial(1), gpu=True)

    def test_surface_selection_and_writer_fence(self):
        self.reject_changes(1, (("surf=18/18", "surf=18/17"), ("ref=18", "ref=17"),
                                ("fmt=42475241", "fmt=52476841"), ("addr=10000000", "addr=10800000"),
                                ("fence=42/43", "fence=2/2"), ("fence=42/43", "fence=42/41"),
                                ("fence=42/43", "fence=42/44"), ("ws=66/34", "ws=77/34"),
                                ("ws=66/34", "ws=66/0"), ("ws=66 surf", "ws=77 surf"),
                                ("render=0", "render=1"), ("surface=13", "surface=0"),
                                ("retire=13", "retire=0"), ("stage=92", "stage=89"),
                                ("fault=0", "fault=1"), ("err=0/0/0 test", "err=1/0/0 test")))
        for address in ("0", "c6200000", "10001000", "10800001", "11000000", "ffffffff"):
            rows = records()
            rows[1] = rows[1].replace("10000000", address)
            with self.subTest(address=address), self.assertRaises(ValueError):
                replay(rows)

    def test_initial_gop_and_static_scanout_are_not_new_presentations(self):
        rows = records()
        idle = (f"#slot 0 t=100s tag={TAG}\n"
                f"[q8b-gop] copy=0 cpu=0/0 direct=0 fail=0 status=0\n{IDLE}\n")
        rows[0] = idle
        self.assertEqual(replay(rows)[0], 2)
        for bad in ("ref=8", "addr=10000000", "wr=1", "ws=66"):
            before = idle.replace(bad.split("=")[0] + "=0", bad)
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                replay([before, *rows[1:]])

        # A static desktop still refreshes on the same pinned surface.
        rows = records()
        rows[2] = (rows[1].replace("#slot 1 t=102s", "#slot 2 t=104s")
                   .replace("frame=6120", "frame=6240").replace("us=102000000", "us=104000000"))
        self.assertEqual(replay(rows)[0], 2)
        with self.assertRaisesRegex(ValueError, "新的 WindowServer"):
            replay([idle, *rows[1:]])
        rows[2] = rows[2].replace("10000000", "10800000")
        with self.assertRaises(ValueError):
            replay(rows)

    def test_two_slots_can_be_reused_only_after_a_latch(self):
        rows = records()
        rows[1] = rows[1].replace("10000000", "10800000")
        with self.assertRaisesRegex(ValueError, "地址交替"):
            replay(rows)
        # The hardware may have advanced twice between BootLog observations.
        rows = records()
        rows[1] = rows[2].replace("#slot 2", "#slot 1")
        rows[2] = rows[3].replace("#slot 3", "#slot 2")
        self.assertEqual(replay(rows[:3])[0], 2)

    def test_all_running_slots_must_be_zero_copy_and_healthy(self):
        self.reject_changes(0, (("cpu=0/0", "cpu=1/0"), ("cpu=0/0", "cpu=0/1"),
                                ("copy=0 cpu", "copy=1 cpu"), ("fail=0", "fail=1"),
                                ("copy=0/0/0", "copy=0/1/0"), ("copy=0/0/0", "copy=0/0/1"),
                                ("err=0/0/0", "err=1/0/0"), ("err=0/0/0", "err=0/1/0"),
                                ("err=0/0/0", "err=0/0/1")))

    def test_latch_and_refresh_must_advance(self):
        self.reject_changes(1, (("frame=6120", "frame=6000"), ("pipe=2/6", "pipe=2/2"),
                                ("frame=6120", "frame=6060"), ("frame=6120", "frame=6110"),
                                ("direct=13", "direct=14"), ("direct=13", "direct=11"),
                                ("us=102000000", "us=100000000"), ("wr=26", "wr=25"),
                                ("flip=13/13", "flip=13/12"), ("pin=13/12", "pin=13/13"),
                                ("pin=13/12", "pin=13/11")))
        rows = records()
        rows[2] = rows[2].replace("fence=43/44", "fence=42/44")
        with self.assertRaises(ValueError):
            replay(rows)
        rows = records()
        rows[1] = rows[1].replace("direct=13", "direct=12")
        self.assertEqual(replay(rows)[0], 2)

    def test_stop_requires_restore_and_release(self):
        self.reject_changes(-1, ((STOP, ""), (STOP, STOP + "\n" + STOP), ("stop=1", "stop=0"),
                                 ("base=c6200000", "base=10000000"), ("pin=14/14", "pin=14/13"),
                                 ("flip=14/14", "flip=14/13"), ("copy=0/0/0", "copy=1/0/0"),
                                 ("err=0/0/0", "err=0/0/1"), (TAG, "m3b-99999999")))
        with self.assertRaises(ValueError):
            replay(records()[:-1])
        with self.assertRaises(ValueError):
            replay(records(), end=106)
        rows = records()
        rows[-1] = rows[-1].replace("14/14", "13/13")
        with self.assertRaises(ValueError):
            replay(rows)

    def test_shutdown_slots_can_outlive_gpu_and_windowserver(self):
        rows = records()
        pending = rows[2].splitlines()[2]
        rows[-1] = f"#slot 3 t=106s tag={TAG}\n{pending}\n{RESET}\n"
        rows += [f"#slot {i} t={100 + i * 2}s tag={TAG}\n{STOP}\n{RESET}\n" for i in (4, 5)]
        self.assertEqual(replay(rows)[0], 2)
        rows[-1] = rows[-1].replace("14/14", "15/15")
        with self.assertRaises(ValueError):
            replay(rows)
        rows = records()
        rows[-1] += "[q8b-gop] copy=0 cpu=0/0 direct=15 fail=0 status=0\n"
        with self.assertRaises(ValueError):
            replay(rows)

    def test_uart_only_bootlog_only_or_matching_pair(self):
        line = f"Q8B {TAG} {STOP}\n".encode("ascii")
        old = line.replace(b"1234abcd", b"99999999")
        newer = line.replace(b"14/14", b"15/15")
        with TemporaryDirectory() as tmp:
            directory = Path(tmp)
            log = directory / "boot.log"
            report = directory / "dpu-stop.log"
            log.write_bytes(old + line.replace(b"\n", b"\r\n") + b"noise\n" + line)
            capture_dpu_stop(trial(1), log, directory)
            self.assertFalse(report.exists())
            capture_dpu_stop(trial(), log, directory)
            self.assertEqual(report.read_bytes(), line)
            self.assertEqual(replay(records()[:-1], directory=directory)[0], 2)
            self.assertEqual(replay(records(), directory=directory)[0], 2)
            for bad in (old, newer, line * 2, b"x" * 513, line.replace(b"rc=0", b"rc=1"),
                        line.replace(b"stop=1", b"stop=0"), line.replace(b"pin=14/14", b"pin=14/13")):
                report.write_bytes(bad)
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    replay(records(), directory=directory)
            log.write_bytes(line + newer)
            capture_dpu_stop(trial(), log, directory)
            with self.assertRaises(ValueError):
                replay(records()[:-1], directory=directory)
            log.write_bytes(old)
            capture_dpu_stop(trial(), log, directory)
            self.assertEqual(replay(records(), directory=directory)[0], 2)
            with self.assertRaises(ValueError):
                replay(records()[:-1], directory=directory)


if __name__ == "__main__":
    unittest.main()
