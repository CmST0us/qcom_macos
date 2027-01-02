"""Read a shared FAT fixture and check synthetic Q8BStart reports without starting QEMU."""
from contextlib import redirect_stdout
import importlib
import io
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

with patch.object(sys, "path", [str(Path(__file__).resolve().parent), *sys.path]):
    health = importlib.import_module("verify-qemu-boot-health")
    nvme = importlib.import_module("verify-qemu-nvme")
    slots = importlib.import_module("verify-qemu-slots")
    from mk_esp_image import ADRENO_PAYLOAD, NVME_LICENSE, run_mtools
    from resident_package_policy import graphics_args
    from test_resident_capture_verify import counter
    from test_resident_release_verify import efi_fixture


BASE = ("vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
        "smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 aks-data-identity=2 log=1 apfs-boot-shim=1 "
        "q8b-apfs=1 data-persist=2 log-reserve=32 q8b-usb=1 q8v=1 " + graphics_args(4, 3))
AUTO = BASE.replace(" log-reserve", " q8b-disk=auto log-reserve")
NVME = BASE.replace(" log-reserve", " q8b-nvme=1 log-reserve")
RTC = "Q8B RTC: utc=1798675200 counter=14 zone=2047"
UNAVAILABLE = "Q8B RTC: unavailable"
MARKER = "[Q8BStart] storage=auto\n"
STAMP = " q8b-rtc=0x6b359b000000000e"
NSID = " q8b-nsid=0x00000001"
BOOT = " q8b-boot=0x0000000000000029"
LAYOUT = nvme.NvmeLayout(512, 4_000_787_030_016 // 512)


class SharedEspTests(unittest.TestCase):
    def setUp(self):
        self.disk = tempfile.NamedTemporaryFile()
        self.addCleanup(self.disk.close)
        self.disk.truncate(health.ESP_OFFSET + (40 << 20))
        self.image = f"{self.disk.name}@@{health.ESP_OFFSET}"
        run_mtools(["mformat", "-F", "-i", self.image, "::"])
        run_mtools(["mmd", "-i", self.image, "::/EFI", "::/EFI/Q8B", "::/EFI/BOOT"])
        for name in ADRENO_PAYLOAD:
            self.write(name, b"1")
        self.write("BOOT_ARGS.TXT", (AUTO + "\r\n").encode())
        self.write("NVME-LICENSE.TXT", NVME_LICENSE.read_bytes())
        self.loader(b"[Q8BStart] storage=auto")

    def write(self, name, data):
        run_mtools(["mcopy", "-o", "-i", self.image, "-", health.Q8B + name], data)

    def loader(self, marker):
        start = efi_fixture("[Q8BStart]".encode("utf-16le") + marker)
        self.write("Q8BStart.efi", start)
        run_mtools(["mcopy", "-o", "-i", self.image, "-", "::/EFI/BOOT/BOOTAA64.EFI"], start)

    def test_both_readers_accept_same_esp_and_bind_legacy_selectors(self):
        self.assertEqual(health.boot_args(self.disk), AUTO)
        self.assertEqual(nvme.boot_args(self.disk), AUTO)
        self.assertEqual(health.read_file(self.disk, "BOOT_ARGS.TXT"), (AUTO + "\r\n").encode())
        self.loader(b"[Q8BStart] NVMe nsid=")
        for reader in (health.boot_args, nvme.boot_args):
            with self.assertRaisesRegex(ValueError, "storage=auto"):
                reader(self.disk)
        for static, reader, other in ((BASE, health.boot_args, nvme.boot_args),
                                      (NVME, nvme.boot_args, health.boot_args)):
            self.write("BOOT_ARGS.TXT", static.encode())
            self.assertEqual(reader(self.disk), static)
            with self.assertRaises(SystemExit):
                other(self.disk)

    def test_reject_conflicting_inputs_before_boot(self):
        for extra in ("q8b-disk=auto", "q8b-disk=ufs", "q8b-nvme=1", "q8b-nsid=1", "q8b-rtc=0",
                      "q8b-boot=0", "data-reset=1"):
            self.write("BOOT_ARGS.TXT", f"{AUTO} {extra}".encode())
            for reader in (health.boot_args, nvme.boot_args):
                with self.subTest(extra=extra, reader=reader), self.assertRaises(SystemExit):
                    reader(self.disk)
        self.write("BOOT_ARGS.TXT", AUTO.encode())
        self.write("BOOT_FAIL.CNT", counter(41))
        for reader in (health.boot_args, nvme.boot_args):
            with self.assertRaisesRegex(ValueError, "BOOT_FAIL.CNT"):
                reader(self.disk)


class HandoffTests(unittest.TestCase):
    def boot(self, report, *, layout=None, args=AUTO, installed=None, after=None, attempts=None,
             count=0, accepted=True):
        name = health.USB if count == 3 else health.PREBOOT
        digit = str(min(count + 1, 3)).encode()
        files = {"BOOT_ARGS.TXT": (installed or args).encode(), "BOOT_FAIL.CNT": counter(41, digit),
                 name: report.encode()}
        previous = [] if attempts is None else attempts

        def run_qemu(disk, edk2, failsafe, *, nvme, peer):
            if after is not None:
                files["BOOT_ARGS.TXT"] = after.encode()

        with patch.object(health, "run_qemu", run_qemu), redirect_stdout(io.StringIO()), \
                patch.object(health, "reports", side_effect=[set(), set(), {name}]), \
                patch.object(health, "read_file", lambda disk, name: files[name]):
            return health.boot(None, None, args, previous, count, accepted=accepted, nvme=layout)

    def report(self, selected, *, media="", auto=True):
        marker = MARKER if auto else ""
        return (marker + "BootHealth: accepted\n" + media + "BOOT_FAIL.CNT: 0\nBootMode: STANDALONE_AUTO\n"
                "ArgsSource: BOOT_ARGS.TXT\nRamdisk: none\n"
                f"BootArgs: {selected}{BOOT}\n")

    def media(self, args):
        return (f"[Q8BStart] NVMe nsid=1 bps=512 last={LAYOUT.sector_count - 1} log4k={LAYOUT.log_first} "
                f"args={len(args)} stage=log status=0x0000000000000000 ack=1\n")

    def test_fixed_disk_removes_one_separator_and_preserves_other_arguments(self):
        self.assertEqual(self.boot(self.report(BASE)), 41)
        self.assertEqual(self.boot(self.report(BASE, auto=False), args=BASE), 41)
        for args in (f"q8b-disk=auto {BASE}", f"{BASE} q8b-disk=auto"):
            self.assertEqual(self.boot(self.report(BASE), args=args), 41)
        spaced = AUTO.replace(" q8b-disk=auto ", "  q8b-disk=auto  ")
        self.assertEqual(self.boot(self.report(BASE.replace(" log-reserve", "   log-reserve")), args=spaced), 41)
        for wrong in (self.report(BASE, auto=False), MARKER + self.report(BASE),
                      self.report(AUTO), self.report(NVME), self.report(BASE + NSID),
                      self.report(BASE, media=self.media(AUTO)), self.report(BASE, media=RTC + "\n")):
            with self.assertRaises(ValueError):
                self.boot(wrong)

    def test_ufs_binds_optional_rtc_to_the_report_and_attempt(self):
        for args in (BASE, AUTO):
            auto = args == AUTO
            timed = self.report(BASE + STAMP, media=RTC + "\n", auto=auto)
            self.assertEqual(self.boot(timed, args=args), 41)
            self.assertEqual(self.boot(self.report(BASE, media=UNAVAILABLE + "\n", auto=auto), args=args), 41)
            for before, after in ((RTC + "\n", ""), (RTC, UNAVAILABLE), (RTC, RTC + "\n" + RTC),
                                  (RTC, RTC + "\n" + UNAVAILABLE), ("counter=14", "counter=15"),
                                  ("zone=2047", "zone=60"), (STAMP, STAMP + NSID), (STAMP, STAMP * 2),
                                  (STAMP + BOOT, BOOT + STAMP), (RTC, self.media(args) + RTC)):
                with self.subTest(auto=auto, after=after), self.assertRaises(ValueError):
                    self.boot(timed.replace(before, after), args=args)

    def test_ufs_capacity_reserves_the_clock_only_for_auto_or_a_real_sample(self):
        limit = 1023 - len(STAMP + BOOT)
        fixed = (BASE + " padding=").ljust(limit, "x")
        automatic = fixed + " q8b-disk=auto"
        for rows, stamp in (([RTC], STAMP), ([UNAVAILABLE], ""), ([], "")):
            lines = [MARKER.rstrip(), *rows]
            with self.subTest(rows=rows):
                self.assertEqual(health.handoff_args(automatic, lines), fixed + stamp)
                with self.assertRaises(ValueError):
                    health.handoff_args("x" + automatic, lines)
        self.assertEqual(health.handoff_args(fixed, [RTC]), fixed + STAMP)
        with self.assertRaises(ValueError):
            health.handoff_args(fixed + "x", [RTC])
        full = fixed.ljust(990, "x")
        self.assertEqual(health.handoff_args(full, []), full)
        with self.assertRaises(ValueError):
            health.handoff_args(full + "x", [])

    def test_nvme_binds_static_length_rtc_namespace_and_attempt(self):
        media = self.media(AUTO)
        timed = self.report(NVME + STAMP + NSID, media=media + RTC + "\n")
        self.assertEqual(self.boot(timed, layout=LAYOUT), 41)
        unavailable = self.report(NVME + NSID, media=media + UNAVAILABLE + "\n")
        self.assertEqual(self.boot(unavailable, layout=LAYOUT), 41)
        legacy = self.report(NVME + NSID, media=self.media(NVME), auto=False)
        self.assertEqual(self.boot(legacy, layout=LAYOUT, args=NVME), 41)
        for before, after in ((media, self.media(NVME)), (media, media * 2), ("ack=1", "ack=0"),
                              ("bps=512", "bps=4096"), ("nsid=1", "nsid=7"), ("log4k=", "log4k=1"),
                              ("BootHealth: accepted", ""), (RTC, RTC + "\n" + RTC), ("counter=14", "counter=15"),
                              (NVME, AUTO), (NVME, BASE), (NVME, BASE + " q8b-nvme=1"), (NSID, ""),
                              (NSID, " q8b-nsid=0x00000002"), (STAMP + NSID, NSID + STAMP), ("0029", "002a")):
            with self.subTest(before=before[:30]), self.assertRaises(ValueError):
                self.boot(timed.replace(before, after), layout=LAYOUT)
        with self.assertRaises(ValueError):
            self.boot(self.report(NVME + NSID, media=media), layout=LAYOUT)
        with self.assertRaisesRegex(ValueError, "Reused attempt"):
            self.boot(timed, layout=LAYOUT, attempts=[41])
        with self.assertRaisesRegex(ValueError, "before boot"):
            self.boot(timed, layout=LAYOUT, installed=NVME)
        for after in (NVME, AUTO + "\n"):
            with self.assertRaisesRegex(ValueError, "changed BOOT_ARGS"):
                self.boot(timed, layout=LAYOUT, after=after)

    def test_failsafe_keeps_pending_attempt_without_handoff(self):
        report = MARKER + "BOOT_FAIL.CNT: 3\nUSB Fastboot: FASTBOOT_FAILSAFE\n"
        self.assertIsNone(self.boot(report, attempts=[41], count=3, accepted=False))
        for extra in ("BootArgs: " + BASE, "BootHealth: accepted", self.media(AUTO), RTC, UNAVAILABLE):
            with self.subTest(extra=extra[:20]), self.assertRaises(ValueError):
                self.boot(report + extra, attempts=[41], count=3, accepted=False)
        with self.assertRaisesRegex(ValueError, "pending attempt"):
            self.boot(report, attempts=[40], count=3, accepted=False)

    def test_replayed_receipt_increments_counter_without_acknowledgement(self):
        media = self.media(AUTO).replace("ack=1", "ack=0") + "Q8B RTC: unavailable\n"
        for layout, report in ((None, self.report(BASE)), (LAYOUT, self.report(NVME + NSID, media=media))):
            stale = report.replace("BootHealth: accepted\n", "").replace("BOOT_FAIL.CNT: 0", "BOOT_FAIL.CNT: 1")
            self.assertEqual(self.boot(stale, layout=layout, attempts=[40], count=1, accepted=False), 41)
            with self.assertRaises(ValueError):
                self.boot("BootHealth: accepted\n" + stale, layout=layout, count=1, accepted=False)

    def test_legacy_nvme_without_rtc_reserves_only_the_actual_suffix(self):
        limit = 1023 - len(NSID + BOOT)
        static = (NVME + " test=").ljust(limit, "x")
        self.assertEqual(health.nvme_handoff_args(static, [], 1), static + NSID)
        with self.assertRaises(ValueError):
            health.nvme_handoff_args(static + "x", [], 1)
        with self.assertRaises(ValueError):
            health.nvme_handoff_args(static, [RTC], 1)
        with self.assertRaises(ValueError):
            health.nvme_handoff_args(static.replace("q8b-nvme=1", "q8b-disk=auto"), ["Q8B RTC: unavailable"], 1)


class SlotHandoffTests(unittest.TestCase):
    def test_slot_clock_is_optional_and_namespace_is_bound_to_the_disk(self):
        for nsid, selected, namespace in ((None, BASE, ""), (1, NVME, NSID)):
            for stamp in ("", STAMP):
                args = selected + stamp + namespace + BOOT
                slots.check_slot_args(AUTO, args, nsid=nsid, attempt=41)
                slots.check_slot_args(AUTO, args, nsid=nsid, attempt=0)
                with self.assertRaises(ValueError):
                    slots.check_slot_args(AUTO, args, nsid=1 if nsid is None else None, attempt=41)
            for stamp in (STAMP * 2, STAMP[:-1], STAMP.replace("6b359b00", "00000000"),
                          STAMP.replace("6b359b00", f"{4102444800:08x}")):
                with self.subTest(nsid=nsid, stamp=stamp), self.assertRaises(ValueError):
                    slots.check_slot_args(AUTO, selected + stamp + namespace + BOOT, nsid=nsid, attempt=41)
        for suffix in (STAMP + BOOT, NSID + STAMP + BOOT, STAMP + NSID.replace("01", "02") + BOOT,
                       NSID + BOOT.replace("29", "00"), NSID + BOOT.replace("29", "2a")):
            with self.subTest(suffix=suffix), self.assertRaises(ValueError):
                slots.check_slot_args(AUTO, NVME + suffix, nsid=1, attempt=41)


if __name__ == "__main__":
    unittest.main()
