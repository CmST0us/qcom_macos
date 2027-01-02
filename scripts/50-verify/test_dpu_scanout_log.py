"""Replay synthetic SHLOG001 slots through the normal graphics decoder."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from display_log_decoder import BLOCK, _slots  # noqa: E402
from dpu_scanout_log import capture_dpu_stop, check_dpu, check_misr  # noqa: E402
from adreno_gpu_log import check_gpu  # noqa: E402


TAG = "q8b-1234abcd"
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
    args = f"{ARGS} q8b-dpu={mode}"
    if mode == 3:
        args = args.replace("gop-hw-vblank=0", "gop-hw-vblank=1 vsync=60")
    return dict(tag=TAG, ram_trial="setup", gpu_mode=4, dpu_mode=mode, gpu_drain_report=True,
                metal_shader_test=True, metal_device_check=True, boot_args=args)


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


def replay(rows, info=None, end=104, *, gpu=False, directory=None, messages=None, export_generation=None):
    info = trial() if info is None else info
    tag = info.get("tag", TAG)
    window = b"".join(row.encode("ascii").ljust(BLOCK, b"\0") for row in rows)
    header = dict(slot_first=0, slot_blocks=1, slots_written=len(rows), slot_count=len(rows))
    with redirect_stdout(StringIO()) as output:
        if gpu:
            check_gpu(info, _slots(window, header, tag), end)
        mode = check_dpu(info, _slots(window, header, tag), end, directory=directory,
                         messages=messages, export_generation=export_generation)
    return mode, output.getvalue()


def vblank_slot(index, seconds, n, *, queued=False, run=1, longest=1, last=None, gaps=0, dup=0, repeat=0):
    """A new GPU ticket per generation, one optional in flight, coalesced IRQ work."""
    frame = seconds * 60
    issued = n + int(queued)
    addr = "10000000" if n % 2 else "10800000"
    front = (f"ws=66 surf={n + 5}/{n + 5} addr={addr} fmt=42475241 ref={n + 5} fence={n + 29}/{n + 30}"
             if n else "ws=0 surf=0/0 addr=0 fmt=0 ref=0 fence=0/0")
    next_addr = 0x10800000 if n % 2 else 0x10000000
    pending = f"{next_addr}/{n + 6}/{n + 30}/{n + 31}" if queued else "0/0/0/0"
    if not n:
        run = longest = last = 0
    if last is None:
        last = frame
    return (f"#slot {index} t={seconds}s tag={TAG}\n"
            f"[q8b-gop] stage=10 reg=1 open=1/1 ws=66 fail=0 status=0 surface={issued} retire={n} "
            f"copy=0 cpu=0/0 direct={n}\n"
            f"[q8b-dpu] mode=3 rc=0 pipe=2/6 base={addr if n else 'c6200000'} frame={frame} "
            f"us={seconds * 1000000} wr={2 * issued} err=0/0/0 {front} flip={issued}/{n} "
            f"copy=0/0/0 pin={issued}/{max(0, n - 1)} pending={pending}\n"
            f"[q8b-vb] irq={frame - 5000 - gaps + dup} hw={frame} us={seconds * 1000000 - 10000} "
            f"work={n} done={n} repeat={repeat} gaps={gaps} dup={dup} err=0/0/0/0 "
            f"run={run}/{longest} last={last}\n"
            f"{GPU} jobs={issued + 30}/{issued + 28} ws=66/{issued + 21}\n[q8b-ui] ws=66 render=0\n")


def vblank_stop(index, seconds, n, repeat=0):
    return (f"#slot {index} t={seconds}s tag={TAG}\n"
            f"[q8b-dpu] mode=3 rc=0 stop=1 base=c6200000 flip={n}/{n} copy=0/0/0 err=0/0/0 pin={n}/{n} "
            f"vb={seconds * 60 - 5000}/{n}/{repeat}/0/1\n{RESET}\n")


def vblank_records():
    return [vblank_slot(0, 100, 12, queued=True), vblank_slot(1, 102, 13, repeat=1),
            vblank_slot(2, 104, 14, queued=True, repeat=2), vblank_stop(3, 106, 15, repeat=2)]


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
        # RadxaQ8BDpuMisr accepts the minimal control echo, idle zero and uint32 wrap.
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
        failed = line.replace(b"ok=1", b"ok=0").rstrip() + b" shot=1\n"
        with self.assertRaisesRegex(ValueError, "第 64 代截图采样失败.*3186→3189"):
            check_misr(b"".join(rows[:-1]) + failed)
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
                            ("gpu_mode", (3, 4.0, "4", None)), ("tag", ("q8b-7654abcd", None))):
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
                                (TAG, "q8b-01020304"), (TAG, TAG + " tag=q8b-99999999"),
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
                                 ("err=0/0/0", "err=0/0/1"), (TAG, "q8b-99999999")))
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


class VBlankEvidence(unittest.TestCase):
    def reject_changes(self, index, changes, *, original=None):
        for old, new in changes:
            with self.subTest(index=index, old=old, new=new):
                rows = (original or vblank_records()).copy()
                self.assertIn(old, rows[index])
                rows[index] = rows[index].replace(old, new, 1)
                with self.assertRaises(ValueError):
                    replay(rows, trial(3))

    def test_hardware_boot_arguments_and_slot_binding(self):
        rows = vblank_records()
        result, output = replay(rows, trial(3), gpu=True)
        self.assertEqual(result, 3)
        self.assertIn("实测 IRQ=60.000 Hz", output)
        self.assertIn("运行末槽=14，终态锁存=15", output)
        self.assertIn("不足 10 秒", output)
        self.assertNotIn("FPS", output)
        args = trial(3)["boot_args"]
        for word in ("vsync=60", "q8b-dpu=3", "gop-hw-vblank=1", "dpu-scanout=0", "vmm-hide=WindowServer"):
            for bad in (args.replace(word, ""), args + " " + word, args.replace(word, word[:-1] + "9")):
                with self.subTest(args=bad), self.assertRaises(ValueError):
                    replay(rows, dict(trial(3), boot_args=bad))
        for args in (args + " offline-legacy-transfer=1", args.replace("gop-hw-vblank=1", "gop-hw-vblank=0")):
            with self.assertRaises(ValueError):
                replay(rows, dict(trial(3), boot_args=args))
        vb = rows[1].splitlines()[3]
        self.reject_changes(1, ((vb, ""), (vb, vb + "\n" + vb), (vb, "x" + vb), (vb, "\n" + vb),
                                (vb, vb + " done=13"), (vb, vb + " old=1"), ("mode=3", "mode=2"),
                                (" pending=0/0/0/0", ""), ("irq=1120", "irq=01120"), ("hw=6120", "hw=+6120"),
                                ("us=101990000", "us=18446744073709551616"), ("work=13", "work=4294967296"),
                                ("run=1/1", "run=1/1/1"), ("last=6120", "last=0x17e8"), (TAG, "q8b-00000000")))
        for legacy in (1, 2):
            bad = records(legacy)
            bad[1] += vb + "\n"
            with self.assertRaises(ValueError):
                replay(bad, trial(legacy))
        with self.assertRaises(ValueError):
            replay([f"#slot 0 t=100s tag={TAG}\n{vb}\n"], {})

    def test_first_latch_and_shadow_base(self):
        for queued, base in ((False, "c6200000"), (True, "c6200000"), (True, "10000000")):
            rows = [vblank_slot(0, 100, 0, queued=queued).replace("base=c6200000", f"base={base}"),
                    vblank_slot(1, 102, 1), vblank_slot(2, 104, 2), vblank_stop(3, 106, 2)]
            with self.subTest(queued=queued, base=base):
                self.assertEqual(replay(rows, trial(3), gpu=True)[0], 3)
        self.reject_changes(0, (("ws=0 surf", "ws=66 surf"), ("addr=0", "addr=10000000"),
                                ("base=10000000", "base=10800000"), ("run=0/0", "run=1/1"),
                                ("last=0", "last=6000"), ("268435456/6/30/31", "268435456/7/30/31")),
                            original=rows)
        rows = vblank_records()
        rows[0] = rows[0].replace("base=10800000", "base=10000000")
        self.assertEqual(replay(rows, trial(3))[0], 3)

    def test_pending_is_a_new_completed_gpu_ticket_until_promoted(self):
        pending = "268435456/18/42/43"
        self.reject_changes(0, ((pending, "0/0/0/0"), (pending, "0/18/42/43"), (pending, "276824064/18/42/43"),
                                (pending, "10000000/18/42/43"), (pending, "268435456/0/42/43"),
                                (pending, "268435456/18/41/43"), (pending, "268435456/18/42/41"),
                                (pending, "268435456/18/42/44"), (pending, "268435456/18/42"),
                                (pending, "268435456/18/42/43/0"), (pending, "268435456/19/42/43"),
                                ("flip=13/12", "flip=12/12"), ("flip=13/12", "flip=14/12"),
                                ("pin=13/11", "pin=12/11"), ("pin=13/11", "pin=13/12"),
                                ("wr=26", "wr=25"), ("wr=26", "wr=27"), ("direct=12", "direct=13"),
                                ("addr=10800000", "addr=10000000"), ("base=10800000", "base=c6200000"),
                                ("ws=66/34", "ws=77/34"), ("ws=66/34", "ws=66/12"),
                                ("fence=41/42", "fence=3/42"), ("copy=0 cpu", "copy=1 cpu")))
        self.reject_changes(1, (("pending=0/0/0/0", "pending=0/0/0/1"), ("fence=42/43", "fence=42/42")))

    def test_export_misr_matches_a_pending_generation_skipped_by_bootlog(self):
        # Generation 13 was pending in slot 0 and had already retired by slot 1.
        rows = [vblank_slot(0, 100, 12, queued=True), vblank_slot(1, 102, 14),
                vblank_slot(2, 104, 15), vblank_stop(3, 106, 15)]
        info = dict(trial(3), dpu_export_misr=True)
        initial = b"".join(misr_rows()[:4]).replace(b"\n", b" shot=0\n")
        shot = b"".join(
            (f"[Q8B] DPU MISR generation=13 addr=10000000 fp=00000012 fence=42 ok=1 hw={hw}/{hw + 2} "
             "ctl=81000301 crc=f013abe0 restore=1000000/1000000 shot=1\n").encode()
            for hw in (6004, 6006))
        output = replay(rows, info, messages=initial + shot, export_generation=13)[1]
        self.assertIn("截图帧=13", output)
        for bad in (shot.replace(b"fp=00000012", b"fp=00000013"), shot.replace(b"fence=42", b"fence=43")):
            with self.assertRaisesRegex(ValueError, "锁存快照"):
                replay(rows, info, messages=initial + bad, export_generation=13)
        with self.assertRaisesRegex(ValueError, "截图帧号"):
            replay(rows, info, messages=initial + shot)

    def test_hardware_counter_errors_and_work_coalescing(self):
        self.reject_changes(1, (("irq=1120", "irq=1119"), ("irq=1120", "irq=1000"),
                                ("us=101990000", "us=99990000"), ("us=101990000", "us=102990000"),
                                ("hw=6120", "hw=6000"), ("work=13", "work=1121"), ("work=13", "work=0"),
                                ("done=13", "done=12"), ("repeat=1", "repeat=3"), ("gaps=0", "gaps=1"),
                                ("dup=0", "dup=1"), ("run=1/1", "run=2/1"), ("run=1/1", "run=1/14"),
                                ("run=1/1", "run=2/2"), ("last=6120", "last=6121"), ("last=6120", "last=6000")))
        for error in ("1/0/0/0", "0/1/0/0", "0/0/1/0", "0/0/0/1"):
            self.reject_changes(1, (("err=0/0/0/0", "err=" + error),))
        rows = vblank_records()
        rows[1] = vblank_slot(1, 102, 13, gaps=2, dup=1)
        rows[2] = vblank_slot(2, 104, 14, gaps=2, dup=1)
        _, output = replay(rows, trial(3))
        self.assertIn("实测 IRQ=59.750 Hz", output)
        self.assertIn("实测刷新率=60.000 Hz", output)
        self.assertIn("gaps=2 dup=1", output)

    def test_edge_to_worker_skew_allows_one_queued_completion(self):
        # The IRQ is already visible in slot 0, its work runs just after it.
        rows = [vblank_slot(0, 100, 12, queued=True, last=5999).replace("frame=6000", "frame=6001"),
                vblank_slot(1, 102, 13, last=6000, run=2, longest=2),
                vblank_slot(2, 104, 14, longest=2), vblank_stop(3, 106, 14)]
        self.assertEqual(replay(rows, trial(3))[0], 3)
        rows[0] = vblank_slot(0, 100, 12, last=5999)
        with self.assertRaisesRegex(ValueError, "VBlank"):
            replay(rows, trial(3))
        rows = [vblank_slot(0, 100, 12), vblank_slot(1, 102, 14, gaps=119),
                vblank_slot(2, 104, 15, gaps=119), vblank_stop(3, 106, 15)]
        with self.assertRaisesRegex(ValueError, "VBlank"):
            replay(rows, trial(3))

    def test_streak_is_stable_on_a_static_desktop(self):
        rows = [vblank_slot(0, 100, 12), vblank_slot(1, 102, 132, run=121, longest=121),
                vblank_slot(2, 104, 132, run=121, longest=121, last=6120, repeat=5),
                vblank_stop(3, 106, 132, repeat=5)]
        self.assertIn("最长连续锁存=121 帧", replay(rows, trial(3))[1])
        self.reject_changes(1, (("run=121/121", "run=120/121"),), original=rows)
        self.reject_changes(2, (("last=6120", "last=6240"), ("run=121/121", "run=1/121"),
                                ("run=121/121", "run=121/122")), original=rows)

    def test_best_sustained_interval_uses_latches_and_microseconds(self):
        # Four seconds at 60 FPS, embedded in a ten-second 42 FPS interval.
        rows = [vblank_slot(0, 100, 12), vblank_slot(1, 102, 13), vblank_slot(2, 106, 133),
                vblank_slot(3, 110, 373, run=241, longest=241),
                vblank_slot(4, 112, 433, longest=241, queued=True),
                vblank_slot(5, 114, 434, longest=241), vblank_stop(6, 116, 434)]
        _, output = replay(rows, trial(3), end=114, gpu=True)
        self.assertIn("42.000 FPS", output)
        self.assertIn("102.000000–112.000000 秒，新增锁存=420 帧", output)
        self.assertIn("最长连续锁存=241 帧", output)
        rows[4] = rows[4].replace("us=112000000", "us=111999999")
        self.assertIn("36.100 FPS", replay(rows, trial(3), end=114)[1])

    def test_full_rate_requires_a_new_latch_on_each_physical_frame(self):
        rows = [vblank_slot(0, 100, 12), vblank_slot(1, 104, 252, run=241, longest=241),
                vblank_slot(2, 110, 612, run=601, longest=601), vblank_stop(3, 112, 612)]
        rows[2] = rows[2].replace("us=110000000", "us=110001000")
        _, output = replay(rows, trial(3), end=110, gpu=True)
        self.assertIn("快照估算）=59.994 FPS", output)
        self.assertIn("新增锁存/物理帧=600/600，实测锁存=60.000 FPS", output)
        self.assertIn("新增锁存=600 帧", output)
        self.assertIn("最长连续锁存=601 帧", output)
        rows[1] = rows[1].replace("fence=281/282", "fence=280/282")
        with self.assertRaisesRegex(ValueError, "GPU 写入记录"):
            replay(rows, trial(3), end=110)

    def test_shutdown_uses_the_same_trial_and_drains_pending(self):
        rows = vblank_records()
        stop = rows[-1].splitlines()[1]
        vb = rows[2].splitlines()[3]
        self.reject_changes(-1, ((stop, ""), (stop, stop + "\n" + vb), ("mode=3", "mode=2"),
                                 ("vb=1360", "vb=1239"), ("vb=1360/15", "vb=1360/14"),
                                 ("/2/0/1", "/1/0/1"), ("/2/0/1", "/2/1/1"), ("/2/0/1", "/2/0/0"),
                                 ("pin=15/15", "pin=15/14"), (" vb=1360/15/2/0/1", "")))
        with self.assertRaises(ValueError):
            replay([*rows[:-1], vblank_stop(3, 106, 14, repeat=2)], trial(3))
        tail = vblank_slot(3, 106, 15, repeat=2).splitlines()
        shutdown = "\n".join([tail[0], tail[2], tail[3], RESET]) + "\n"
        after = [*rows[:-1], shutdown, vblank_stop(4, 108, 15, repeat=2)]
        self.assertEqual(replay(after, trial(3))[0], 3)
        self.reject_changes(3, (("done=15", "done=14"), ("repeat=2", "repeat=3"),
                                ("err=0/0/0/0", "err=0/1/0/0")), original=after)
        line = f"Q8B {TAG} {stop}\r\n".encode()
        with TemporaryDirectory() as tmp:
            directory = Path(tmp)
            log = directory / "boot.log"
            old = line.replace(TAG.encode(), b"q8b-00000000")
            log.write_bytes(old + line + line)
            capture_dpu_stop(trial(3), log, directory)
            for captures in (rows, rows[:-1]):
                self.assertEqual(replay(captures, trial(3), directory=directory)[0], 3)
            for bad in (old, line.replace(b"1360", b"1361"), line.replace(b"mode=3", b"mode=2")):
                (directory / "dpu-stop.log").write_bytes(bad)
                with self.subTest(bad=bad), self.assertRaises(ValueError):
                    replay(rows, trial(3), directory=directory)


if __name__ == "__main__":
    unittest.main()
