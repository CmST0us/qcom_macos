"""The GPU trial must prove more than device discovery or a visible GOP frame."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from adreno_gpu_log import capture_gpu_stop, check_gpu, check_gpu_stop  # noqa: E402


ARGS = "q8b-ram=1 q8b-uart=1 data-persist=0 q8b-metal=2 q8b-gpu=4"
ROW = ("[q8b-gpu] mode=4 stage=92 rc=0 irq=0 fsr=0/400/400 "
       "id=4c017e09/30000007/5511 va=48 routes=1/2 ack=5 gx=1 zap=6 cp=89 "
       "fence=2/2 scratch=690c002 rb=40/40 fault=0 open=2/1 jobs=30/28 err=0/0/0 "
       "test=52/1/0 probe=52/2/2 ws=66/26")


def verify(row=ROW, *, first=ROW, args=ARGS, mode=4, render="0", **flags):
    trial = {"gpu_mode": mode, "ram_trial": "setup", "boot_args": args, **flags}
    slots = [(t, {"ws": "66", "render": render}, {}, record) for t, record in ((100, first), (105, row))]
    with redirect_stdout(StringIO()):
        return check_gpu(trial, slots, 105)


class AdrenoEvidence(unittest.TestCase):
    def test_native(self):
        verify()
        check_gpu({"boot_args": "q8b-metal=1"}, [], 0)

    def test_shader_pipeline_needs_four_retirements_and_no_renderer(self):
        row = ROW.replace("52/2/2", "52/4/4").replace("30/28", "35/34") + " apps=4"
        self.assertEqual(verify(row, metal_shader_test=True, metal_device_check=True), 35)
        with self.assertRaises(ValueError):
            verify(row, metal_device_check=True)
        for bad in (ROW, row.replace("4/4", "4/3"), row.replace("apps=4", "apps=5"),
                    row.replace("open=2/1", "open=1/1"), row.replace("err=0/0/0", "err=1/11/e00002bc")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                verify(bad, metal_shader_test=True)
        for flags in (dict(render="200"), dict(metal_shader_test=False), dict(metal_shader_test=1)):
            with self.subTest(flags=flags), self.assertRaises(ValueError):
                verify(row, **flags)
        with self.assertRaises(ValueError):
            verify(row, first=ROW.replace("err=0/0/0", "err=1/8/1"))

    def test_shutdown_requires_tagged_idle_and_gx_off(self):
        trial = dict(tag="q8b-1234abcd", gpu_mode=4, gpu_drain_report=True)
        line = (b"Q8B q8b-1234abcd [q8b-gpu] mode=4 stage=55 stop=0/0/0/0 ack=1 irq=1 "
                b"reply=510321/600321 power=0/30000000/12 rsc=0/1/1010006 reset=1 "
                b"gxstop=100 retain=0 drained=41/41 errors=0\n")
        with TemporaryDirectory() as tmp, redirect_stdout(StringIO()):
            root = Path(tmp)
            boot = root / "boot.log"
            check_gpu_stop({}, root, None)
            with self.assertRaises(ValueError):
                check_gpu_stop(trial, root, 40)
            boot.write_bytes(b"unrelated\n" + line.replace(b"1234abcd", b"f00dcafe") + line * 2)
            capture_gpu_stop(trial, boot, root)
            report = root / "gpu-stop.log"
            self.assertEqual(report.read_bytes(), line)
            check_gpu_stop(trial, root, 40)
            # The console may be suspended before the last packet, while
            # SHLOG001 still records a complete, committed terminal slot.
            native = dict(trial, ram_trial="setup", boot_args=ARGS)
            row = ROW + " apps=0"
            slots = [(t, {"ws": "66", "render": "0"}, {}, row) for t in (100, 105)]
            end = line.decode().partition("[q8b-gpu] ")[2].strip()
            slots.append((107, {}, {}, "[q8b-gpu] " + end))
            check_gpu(native, slots, 105, directory=root)
            report.write_bytes(line.replace(b"41/41", b"43/43"))
            with self.assertRaises(ValueError):
                check_gpu(native, slots, 105, directory=root)
            report.write_bytes(b"\n")
            check_gpu(native, slots, 105, directory=root)
            with self.assertRaises(ValueError):
                check_gpu(native, slots[:-1], 105, directory=root)
            for old, bad in ((b"1234abcd", b"f00dcafe"), (b"55", b"59"), (b"41/41", b"39/39"),
                             (b"41/41", b"41/40"), (b"ack=1", b"ack=0"), (b"reset=1", b"reset=0"),
                             (b"errors=0", b"errors=1"), (b"10006", b"00006"), (b"retain=0", b"retain=1"),
                             (b"gxstop=100", b"gxstop=80000100"), (b"mode=4", b"mode=3")):
                with self.subTest(old=old, bad=bad), self.assertRaises(ValueError):
                    report.write_bytes(line.replace(old, bad))
                    check_gpu_stop(trial, root, 40)
            boot.write_bytes(line + line.replace(b"41/41", b"42/42"))
            capture_gpu_stop(trial, boot, root)
            with self.assertRaises(ValueError):
                check_gpu_stop(trial, root, 40)

    def test_cp_only(self):
        row = ROW.replace("mode=4 stage=92", "mode=2 stage=89").split(" open=")[0]
        args = ARGS.replace("q8b-metal=2 q8b-gpu=4", "q8b-metal=1 q8b-gpu=2")
        verify(row, first=row, args=args, mode=2)

    def test_reject_incomplete_boot_and_software(self):
        for bad in (ARGS.replace("metal=2", "metal=1"), ARGS + " q8b-gpu=4", "", ARGS.replace("ram=1", "ram=0")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                verify(args=bad)
        for bad in ("", ROW + "\n" + ROW, ROW + " rc=0", ROW.replace("stage=92", "stage=90")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                verify(bad)

    def test_reject_missing_hardware_and_wrong_owner(self):
        for key, wrong in (("ack", "4"), ("gx", "0"), ("zap", "5"), ("routes", "0/2"), ("irq", "712"),
                           ("fsr", "0/0/5"), ("fence", "2/1"), ("rb", "39/40"), ("scratch", "690c001"),
                           ("test", "52/1/256"), ("test", "52/0/0"), ("probe", "51/2/2"),
                           ("probe", "52/0/0"), ("probe", "52/2/1"), ("ws", "65/26"), ("ws", "66/0"),
                           ("jobs", "29/28"), ("jobs", "32/27"), ("mode", "3")):
            fields = [key + "=" + wrong if word.startswith(key + "=") else word for word in ROW.split()]
            with self.subTest(key=key, wrong=wrong), self.assertRaises(ValueError):
                verify(" ".join(fields))


if __name__ == "__main__":
    unittest.main()
