"""Separate firmware, transport and pixel evidence must all be present."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import sys
import unittest
from unittest.mock import patch

with patch.object(sys, "path", sys.path.copy()):
    video = runpy.run_path(str(Path(__file__).with_name("m7-video.py")))

RESULT = ("width=640 height=480 frames=12 enc_hw=1 dec_hw=1 encoded=12 decoded=12 "
          "verified=12 bytes=5921 stage=done status=0 rc=0")
LOG = f"""[  20.100000]: exec: pid 129 q8b-video
[  36.000000]: [q8b-vt] pid=129 [q8b-video] codec=h264 {RESULT}
[  37.000000]: [q8b-vt] pid=129 [q8b-video] codec=hevc {RESULT}
[  37.000002]: [q8b-vt] pid=129 [q8b-video] done=1 passed=2 total=2 rc=0
[  37.100000]: exit: pid 129 q8b-video status 0
"""
SLOT = """[video] 6 0 24000102 92 92 1 0 0 1 1 0 0 0/0 7 0 512 0 video-firmware.2.4.2
[video hfi] enc=12/12 dec=12/12
[video vt] 2 3 182 0 | 4 48 48 0 0 0/0
[video media] 4 4 2 0 0 0 0 8 28001e0 48 64 48 0 0
"""


class VideoTests(unittest.TestCase):
    def test_uhd_requires_both_timers_all_frames_and_pixels(self):
        probe = LOG.replace("640 height=480", "3840 height=2160").replace("=12 ", "=600 ")
        probe = probe.replace("stage=done status=0 rc=0", "stage=done status=0 rc=0 fps=60 enc_ns=10000000000 dec_ns=7000000000")
        slot = SLOT.replace("12/12", "600/600").replace("48", "2400")
        slot += ("[video timing] khz=560000/840000/1680000 idle_error=0 "
                 "enc_ns=9983333333/9970000000 dec_ns=6800000000/6900000000\n")
        rows = video["check_probe"](probe, uhd=True)
        video["check_hardware"](slot, uhd=True)
        with redirect_stdout(StringIO()) as output:
            video["check_rates"](rows, slot)
        self.assertIn("VT=60.000 FPS", output.getvalue())
        for before, after in (("verified=600", "verified=599"), ("fps=60", "fps=30"),
                              ("enc_ns=10000000000", "enc_ns=0"), ("height=2160", "height=2176")):
            with self.subTest(field=before), self.assertRaises(ValueError):
                video["check_probe"](probe.replace(before, after, 1), uhd=True)
        for before, after in (("600/600", "599/600"), ("600/600", "601/600"), ("2400 2400", "2399 2399")):
            with self.assertRaises(ValueError):
                video["check_hardware"](slot.replace(before, after, 1), uhd=True)
        slow = video["check_probe"](probe.replace("10000000000", "10000000001", 1), uhd=True)
        for samples, evidence in ((slow, slot), (rows, slot.replace("9983333333", "9983333334")),
                                  (rows, slot.replace("6900000000", "7000000001")),
                                  (rows, slot.replace("560000/840000/1680000", "240000/360000/720000")),
                                  (rows, slot.replace("idle_error=0", "idle_error=1"))):
            with redirect_stdout(StringIO()), self.assertRaises(ValueError):
                video["check_rates"](samples, evidence)

    def test_both_codecs_and_valid_picture_counts(self):
        self.assertEqual([x[0] for x in video["check_probe"](LOG)], ["h264", "hevc"])
        self.assertIn("enc=12/12", video["check_hardware"](SLOT)[1])

    def test_resume_requires_a_wake_and_return_to_idle(self):
        idle = SLOT.replace("92 92 1 0 0 1 1", "92 92 2 0 0 2 1")
        self.assertEqual(video["check_hardware"](idle, resume=True)[-2:], (2, 1))
        for bad in (SLOT, idle.replace("2 1 0 0 0/0", "2 0 0 0 0/0"),
                    idle + "[video fw error] 1 Unsupported port settings type\n"):
            with self.assertRaises(ValueError):
                video["check_hardware"](bad, resume=True)

    def test_missing_hardware_or_wrong_process(self):
        for field in ("enc_hw=1", "dec_hw=1", "pid=129", "verified=12", "bytes=5921", "status=0"):
            with self.subTest(field=field), self.assertRaises(ValueError):
                video["check_probe"](LOG.replace(field, field.split("=")[0] + "=0" if field != "status=0" else "status=1", 1))
        with self.assertRaises(ValueError):
            video["check_probe"](LOG + LOG)

    def test_software_or_partial_firmware_completion(self):
        for before, after in (("enc=12/12", "enc=12/0"), ("dec=12/12", "dec=11/12"),
                              ("48 48", "48 47"), ("48 0 0 0/0", "48 1 0 0/0"),
                              ("92 92", "0 0"), ("0/0 7", "0/1 7"), ("6 0 24", "5 0 24"),
                              ("512 0", "512 1"), ("4 4 2", "4 3 2"), ("48 48", "49 48")):
            with self.subTest(field=before), self.assertRaises(ValueError):
                video["check_hardware"](SLOT.replace(before, after))
