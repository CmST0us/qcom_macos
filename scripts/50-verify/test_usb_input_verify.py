"""Regression checks for the USB branch of display-verify."""
from contextlib import redirect_stdout
from io import StringIO
import unittest

from test_setup_assistant_frames import capture_slots, graphics


VIRTUAL = "[q8b-hid] keyboard=1 pointer=1 open=1/1 reports=100 errors=0 status=0"
HOST = ("[q8b-usb] stage=10 dma=0 id=33313130 hcs=6000340 slot=8 cb=100 fsr=0 pm=3 cmd=5 sts=0 "
        "irq=24 ports=10 dev=3 hubs=1 ifs=8 hid=2 kbd=1 mouse=1 open=2 rx=1 pair=1 "
        "clients=2 ke=0 pe=0 drop=0 src=7 storms=0")


class UsbHostTests(unittest.TestCase):
    def check(self, *rows):
        window, header, tag = capture_slots(*rows)
        with redirect_stdout(StringIO()) as stdout:
            graphics.check_usb(window, header, tag, (len(rows) - 1) * 2)
        return stdout.getvalue()

    def test_binding_precedes_physical_activity(self):
        report = self.check(VIRTUAL, HOST, HOST, HOST)
        self.assertIn("键盘事件 0", report)
        self.assertIn("指针事件 0", report)
        direct = HOST.replace("rx=1 pair=1", "rx=0 pair=0")
        self.assertIn("打开接口 2", self.check(direct, direct, direct))

    def test_no_serial_substitution_or_stale_receiver(self):
        for missing in (VIRTUAL, "", HOST.replace("mouse=1", "mouse=0"),
                        HOST.replace("open=2", "open=0"), HOST.replace("pair=1", "pair=0"),
                        HOST.replace("stage=10", "stage=-9"), HOST.replace("sts=0", "sts=1"),
                        HOST.replace("irq=24", "irq=0"), HOST.replace("cb=100", "cb=6"),
                        HOST.replace("open=2", "open=1"), HOST.replace("src=7", "src=1"),
                        HOST.replace("storms=0", "storms=1"), HOST.replace(" ports=10", ""),
                        HOST + " kbd=1", HOST + "\n" + HOST):
            with self.subTest(missing=missing), self.assertRaises(ValueError):
                self.check(HOST, HOST, missing, HOST)

    def test_rejects_transient_dma_fault(self):
        with self.assertRaisesRegex(ValueError, "DMA"):
            self.check(HOST.replace("fsr=0", "fsr=2"), HOST, HOST, HOST)

    def test_physical_login_requires_pre_desktop_keys_and_no_uart_input(self):
        login = {"ws": "8", "login": "9", "finder": "0", "dock": "0"}
        desktop = dict(login, finder="44", dock="45")
        baseline = VIRTUAL.replace("reports=100", "reports=0") + "\n" + HOST
        typed = baseline.replace("ke=0", "ke=4")
        both = typed.replace("pe=0", "pe=17")
        initial = (0, login, {}, baseline)
        final = (4, desktop, {}, both)
        with redirect_stdout(StringIO()):
            graphics.check_usb_input([initial, (2, login, {}, typed), final])
        for invalid in (baseline, typed.replace("reports=0", "reports=2"), typed.replace("clients=2", "clients=0"),
                        typed.replace("drop=0", "drop=1"), typed.replace("kbd=1", "kbd=0"),
                        typed.replace("ke=4", "ke=0"), typed.split("\n")[-1]):
            with self.subTest(invalid=invalid), self.assertRaises(ValueError):
                graphics.check_usb_input([initial, (2, login, {}, invalid), final])
        with self.assertRaisesRegex(ValueError, "指针"):
            graphics.check_usb_input([initial, (2, login, {}, typed), (4, desktop, {}, typed)])
