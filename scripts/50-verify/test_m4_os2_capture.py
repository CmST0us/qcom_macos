"""In-memory resident OS-2 captures. No board, mounted images or saved logs."""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import stat
import struct
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zlib

spec = importlib.util.spec_from_file_location("os2_capture", Path(__file__).with_name("os2-capture.py"))
os2 = importlib.util.module_from_spec(spec)
spec.loader.exec_module(os2)

ARGS = ("-v native-ufs-root=1 native-ufs-coherent=0 data-init-empty=1 data-persist=2 "
        "data-fua=1 log-reserve=1024 log=1 log-display=1 q8b-usb=1 q8b-dpu=3")
PAGE = 4096
SIZE = 10 << 30
SEED = struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, PAGE, SIZE, 1, PAGE, PAGE) + b"A" * PAGE
IDENTITY = hashlib.sha256(b"SHNGSEED2" + struct.pack("<QQ", SIZE, 1) + b"A" * PAGE).digest()
PRIVATE = "sensitive-fixture-never-echo"


def counter(attempt, digit=b"1"):
    raw = bytearray(struct.pack("<c2sBIQ", digit, b"B1", 15, 0, attempt))
    struct.pack_into("<I", raw, 4, zlib.crc32(raw))
    return bytes(raw)


def esp(attempt, args=ARGS, accepted=False):
    lines = ["BOOT_XNU.FLAG consumed: NO", "AUTO_BOOT.FLAG present: YES", "ENTER_FASTBOOT.FLAG consumed: NO"]
    if accepted:
        lines.append("BootHealth: accepted")
    lines.extend(["BOOT_FAIL.CNT: 0", "BootMode: STANDALONE_AUTO", r"KernelPath: \EFI\Q8B\kernel.macho",
                  f"Ramdisk: {len(SEED)} bytes", "ArgsSource: BOOT_ARGS.TXT",
                  f"BootArgs: {args} q8b-boot=0x{attempt:016x}", "Calling Loader->Boot()..."])
    return {"AUTO_BOOT.FLAG": b"1", "BOOT_FAIL.CNT": counter(attempt),
            "BOOT_ARGS.TXT": (args + "\r\n").encode(), "scratch-data.img": SEED,
            "XNU_PREBOOT.LOG": ("\r\n".join(lines) + "\r\n").encode()}


def store(bits=5, generation=1, identity=IDENTITY):
    data = bytearray(81 * PAGE)
    struct.pack_into("<8sIIQ32sI", data, 0, b"SHNGDATA", 1, 64, 2621440, identity, generation)
    struct.pack_into("<I", data, 60, zlib.crc32(data[:60]))
    data[PAGE:] = bits.to_bytes(80 * PAGE, "little")
    return data


def seal(window):
    struct.pack_into("<I", window, 284, zlib.crc32(window[:284]))


def log(attempt=41, state=3, boot_id=100, detail="", message=b"startup", required=15, observed=15):
    # Only materialize the prefix through the last committed sample.
    raw = bytearray((1025 + 4 * 16) * PAGE)
    struct.pack_into("<8sIIQQ8I6I", raw, 0, b"SHLOG001", 5, 168, boot_id, 31237888,
                     8192, 1, 1024, len(message), 1025, 16, 447, 4, 6, 4, 0, 0, 0, 2)
    struct.pack_into("<4I", raw, 148, 1, 0, len(message), 0)
    struct.pack_into("<4sIQIII", raw, 256, b"QBH1", required, attempt, 3, state, observed)
    seal(raw)
    raw[PAGE:PAGE + len(message)] = message
    for index in range(4):
        start = (1025 + index * 16) * PAGE
        row = (f"#slot {index} t={2 * index}s tag=\n" + detail + "\0[panic] stale\n").encode()
        raw[start:start + len(row)] = row
    return raw


def early(message, tail=b""):
    blocks, pos = divmod(len(message), PAGE)
    header = f"Q8BLOG01\ncur_lba={17 + blocks}\nsec_pos={pos}\ntotal_bytes={len(message)}\nerrs=0\n"
    return header.encode().ljust(PAGE, b"\0") + message + tail


EARLY_PREFIX = b"A" * 364 + b"\n"
EARLY_PANIC = f"panic(cpu 0 caller 0x1234): kmem_range_init: {PRIVATE} @vm_kern.c:3241\n".encode()


DETAIL = ("[q8b-gop] stage=10 ws=14 copy=0 direct=7 fail=0\n"
          "[q8b-ui] ws=14 login=15 setup=0 chooser=0 finder=17 dock=18\n"
          "[data]\nD st=3 hdr=1 gpt=0/0 lba=1b0c6af pres=2 ld=1 wr=22 cm=8 er=0 pages=2621440\n")


class CaptureTests(unittest.TestCase):
    def setUp(self):
        self.fat = {"first": esp(41, ARGS + " q8b-commission=1"), "next": esp(42, accepted=True)}
        self.inputs = {"first": {"logwin.bin": log(), "store.bin": store()},
                       "next": {"logwin.bin": log(42, 2, 101), "store.bin": store(13)}}
        self.bpb = bytearray(512)
        self.bpb[510:] = b"\x55\xaa"
        self.bpb[82:90] = b"FAT32   "
        struct.pack_into("<H", self.bpb, 11, 512)
        struct.pack_into("<I", self.bpb, 32, 1 << 20)

    def metadata(self, path):
        if path.name in self.inputs:
            return SimpleNamespace(st_mode=stat.S_IFDIR)
        if path.name != "esp.img" and path.name not in self.inputs[path.parent.name]:
            raise FileNotFoundError
        return SimpleNamespace(st_mode=stat.S_IFREG, st_size=os2.SIZES[path.name], st_dev=1,
                               st_ino=2, st_mtime_ns=3, st_ctime_ns=4)

    def mtools(self, cmd, *, binary=False):
        files = self.fat[Path(cmd[cmd.index("-i") + 1]).parent.name]
        if cmd[0] == "mdir":
            return "\n".join("::/EFI/Q8B/" + name for name in files)
        self.assertEqual((cmd[0], cmd[-1], binary), ("mcopy", "-", True))
        return files[cmd[-2].split("/")[-1]]

    def cli(self, *args, passed=True):
        out, err = io.StringIO(), io.StringIO()

        def read(path, mode):
            self.assertEqual(mode, "rb")
            data = self.bpb if path.name == "esp.img" else self.inputs[path.parent.name][path.name]
            return io.BytesIO(data)

        with patch.object(Path, "lstat", lambda path: self.metadata(path)), patch.object(Path, "open", read), \
                patch.object(os2, "run_mtools", self.mtools), redirect_stdout(out), redirect_stderr(err):
            code = os2.main(list(args))
        self.assertNotIn(PRIVATE, out.getvalue() + err.getvalue())
        self.assertEqual(code, 0 if passed else 1, err.getvalue())
        summary = json.loads(out.getvalue())
        self.assertEqual(summary["status"], "PASS" if passed else "FAIL")
        return summary

    def test_commission_and_original_without_system_or_exec_rows(self):
        self.inputs["first"]["early.bin"] = early(b"q8b-boot=0x0000000000000029\n")
        first = self.cli("--capture", "first", "--expect", "fresh")
        self.assertTrue(first["commission"] and first["early"])
        self.assertFalse(first["previous_accepted"] or first["login_verified"] or first["exec_log"])
        self.assertEqual((first["display"], first["data_counters"], first["desktop_observed"]), ("QBH1", None, None))
        second = self.cli("--capture", "next", "--previous", "first", "--expect", "resume")
        self.assertFalse(second["commission"] or second["log_sys"] or second["login_verified"])
        self.assertTrue(second["paired"] and second["previous_accepted"])
        self.assertEqual((second["previous_mode"], second["present"], second["added_pages"]), ("fresh", 3, 1))
        self.cli("--capture", "first", "--expect", "resume", passed=False)

    def test_preboot_binds_actual_args_and_rejects_fallback_or_duplicates(self):
        files = self.fat["first"]
        report = files["XNU_PREBOOT.LOG"]
        for before, after in ((b"commission=1", b"commission=0"), (b"0029\r\n", b"002a\r\n"),
                              (b"BOOT_FAIL.CNT: 0", b"BOOT_FAIL.CNT: 1"), (b"BOOT_ARGS.TXT", b"QFB2"),
                              (b"STANDALONE_AUTO", b"ONE_SHOT"), (b"Ramdisk:", b"Ramdisk: 2 bytes\r\nRamdisk:"),
                              (b"Calling Loader", b"Loader->Boot FAILED\r\nCalling Loader")):
            with self.subTest(before=before), patch.dict(files, {"XNU_PREBOOT.LOG": report.replace(before, after)}):
                self.cli("--capture", "first", passed=False)
        for suffix in (" data-reset=1", " q8b-ram=1", " q8b-boot=0", " q8b-commission=1 q8b-commission=1"):
            with self.subTest(suffix=suffix), patch.dict(self.fat, first=esp(41, ARGS + suffix)):
                self.cli("--capture", "first", passed=False)

    def test_counter_crc_count_and_private_failures(self):
        bad_crc = bytearray(counter(41))
        bad_crc[4] ^= 1
        for raw in (b"1", counter(41, b"2"), counter(42), bad_crc, PRIVATE.encode(), bytes(16)):
            with self.subTest(length=len(raw)), patch.dict(self.fat["first"], {"BOOT_FAIL.CNT": raw}):
                self.cli("--capture", "first", passed=False)
        with patch.dict(self.fat["first"], {"BOOT_ARGS.TXT": PRIVATE.encode()}):
            self.cli("--capture", "first", passed=False)
        with patch.dict(self.fat["first"], {"FBBOOT.LZ4": b"pending"}):
            self.cli("--capture", "first", passed=False)
        self.bpb[12] = 16
        self.cli("--capture", "first", passed=False)

    def test_reject_short_file_symlink_and_change_during_read(self):
        metadata = self.metadata
        for field, value in (("st_size", 80 * PAGE), ("st_mode", stat.S_IFLNK), ("st_ino", 12)):
            calls = 0

            def changed(path):
                nonlocal calls
                info = metadata(path)
                if path.name == "store.bin":
                    calls += 1
                    if field != "st_ino" or calls == 2:
                        setattr(info, field, value)
                return info

            with self.subTest(field=field), patch.object(self, "metadata", changed):
                self.cli("--capture", "first", passed=False)

    def test_crc_and_resealed_bad_health_layout_gpt_and_writes(self):
        raw = self.inputs["first"]["logwin.bin"]
        raw[284] ^= 1
        self.cli("--capture", "first", passed=False)
        seal(raw)
        for offset, value in ((8, 4), (12, 164), (16, 0), (24, 1), (32, 4096), (48, 1024), (60, 3),
                              (72, 1), (76, 1), (80, 1), (84, 5), (256, 0), (260, 13), (264, 42),
                              (272, 0), (272, 5), (276, 7), (280, 11)):
            with self.subTest(offset=offset, value=value):
                saved = raw[offset:offset + 4]
                struct.pack_into("<I", raw, offset, value)
                seal(raw)
                self.cli("--capture", "first", passed=False)
                raw[offset:offset + 4] = saved
                seal(raw)

    def test_stale_or_uncommitted_text_is_not_evidence(self):
        data = self.inputs["first"]
        data["logwin.bin"] = log(message=b"q8b-boot=0x000000000000002a")
        self.cli("--capture", "first", passed=False)
        data["logwin.bin"] = log(message=PRIVATE.encode())
        self.cli("--capture", "first")
        data["early.bin"] = early(b"panic(cpu 0")
        self.cli("--capture", "first", passed=False)
        del data["early.bin"]
        data["logwin.bin"][(1025 + 3 * 16) * PAGE + 6] = ord("8")
        self.cli("--capture", "first", passed=False)

    def test_early_panic_precedes_empty_store_and_ignores_old_log_body(self):
        data = self.inputs["first"]
        data["store.bin"][:PAGE] = bytes(PAGE)
        data["logwin.bin"][:PAGE] = bytes(PAGE)
        data["logwin.bin"][PAGE:PAGE + len(EARLY_PANIC)] = EARLY_PANIC
        tail = b"B" * 53 + b"\n" + EARLY_PANIC
        data["early.bin"] = early(EARLY_PREFIX, tail)
        result = self.cli("--capture", "first", "--expect", "fresh", passed=False)
        self.assertEqual(result["error"], "Q8BLOG01 早期内核 panic (kmem_range_init)")

        other = f"panic(cpu 1 caller 0x5678): {PRIVATE}\nkmem_range_init:\n".encode()
        data["early.bin"] = early(b"C" * PAGE + EARLY_PREFIX, other)
        self.assertEqual(self.cli("--capture", "first", passed=False)["error"], "Q8BLOG01 早期内核 panic")
        data["early.bin"] = early(EARLY_PREFIX + EARLY_PANIC)
        self.assertEqual(self.cli("--capture", "first", passed=False)["error"],
                         "Q8BLOG01 早期内核 panic (kmem_range_init)")

    def test_early_tail_requires_valid_header_and_contiguous_current_sector(self):
        data = self.inputs["first"]
        data["store.bin"][:PAGE] = bytes(PAGE)
        data["logwin.bin"][:PAGE] = bytes(PAGE)
        valid = early(EARLY_PREFIX, EARLY_PANIC)
        cases = {
            "magic": valid.replace(b"Q8BLOG01", b"Q8BLOG00"),
            "nondecimal": valid.replace(b"total_bytes=365\nerrs=0\n\0", b"total_bytes=3_65\nerrs=0\n"),
            "duplicate": valid.replace(b"errs=0\n" + bytes(7), b"errs=1\nerrs=0\n"),
            "position": valid.replace(b"sec_pos=365", b"sec_pos=364"),
            "lba": valid.replace(b"cur_lba=17", b"cur_lba=18"),
            "errors": valid.replace(b"errs=0", b"errs=1"),
            "other boot": early(b"q8b-boot=0x000000000000002a\n", EARLY_PANIC),
            "other boot in tail": early(EARLY_PREFIX, b"q8b-boot=0x000000000000002a\n" + EARLY_PANIC),
            "after zero": early(EARLY_PREFIX, b"\0\n" + EARLY_PANIC),
            "next sector": early(EARLY_PREFIX, b"X" * (PAGE - 366) + b"\n" + EARLY_PANIC),
            "aligned": early(b"X" * (PAGE - 1) + b"\n", EARLY_PANIC),
            "mid-line": early(EARLY_PREFIX, b"quoted " + EARLY_PANIC),
        }
        for name, raw in cases.items():
            with self.subTest(name=name):
                data["early.bin"] = raw
                self.assertNotIn("panic", self.cli("--capture", "first", passed=False)["error"])

    def test_committed_receipt_ignores_unconfirmed_early_tail(self):
        data = self.inputs["first"]
        data["early.bin"] = early(EARLY_PREFIX, EARLY_PANIC)
        self.cli("--capture", "first", "--expect", "fresh")
        data["store.bin"][:PAGE] = bytes(PAGE)
        self.assertIn("SHNGDATA", self.cli("--capture", "first", passed=False)["error"])

    def test_seed_crc_generation_and_nonempty_bitmap(self):
        bad_crc = store()
        bad_crc[60] ^= 1
        for invalid in (bad_crc, store(0), store(generation=0), store(generation=2), store(identity=b"x" * 32)):
            with patch.dict(self.inputs["first"], {"store.bin": invalid}):
                self.cli("--capture", "first", passed=False)
        with patch.dict(self.fat["first"], {"scratch-data.img": SEED[:-1] + b"X"}):
            self.cli("--capture", "first", passed=False)

    def test_pair_requires_acceptance_adjacent_attempt_and_page_set_inclusion(self):
        args = ("--capture", "next", "--previous", "first")
        for attempt, boot_id, accepted in ((42, 100, True), (43, 101, True), (42, 101, False)):
            with patch.dict(self.fat, next=esp(attempt, accepted=accepted)), \
                    patch.dict(self.inputs["next"], {"logwin.bin": log(attempt, 2, boot_id)}):
                self.cli(*args, passed=False)
        for invalid in (store(11), store(13, generation=2)):
            with patch.dict(self.inputs["next"], {"store.bin": invalid}):
                self.cli(*args, passed=False)
        self.inputs["next"]["store.bin"] = store(5)
        self.assertEqual(self.cli(*args)["added_pages"], 0)
        self.cli("--capture", "next", "--previous", "next", passed=False)

    def test_resume_to_resume_with_wrapped_attempt_and_high_bitmap_bit(self):
        first = (1 << 64) - 1
        bits = 1 << (2621440 - 1)
        self.fat = {"first": esp(first, accepted=True), "next": esp(1, accepted=True)}
        self.inputs["first"] = {"logwin.bin": log(first, 2, 99), "store.bin": store(bits)}
        self.inputs["next"] = {"logwin.bin": log(1, 2, 100), "store.bin": store(bits | 1)}
        result = self.cli("--capture", "next", "--previous", "first")
        self.assertEqual((result["previous_mode"], result["added_pages"]), ("resume", 1))

    def test_detailed_display_and_data_are_checked_without_claiming_login(self):
        self.fat["first"] = esp(41, ARGS + " log-sys=1")
        self.inputs["first"]["logwin.bin"] = log(detail=DETAIL)
        result = self.cli("--capture", "first")
        self.assertEqual(result["data_counters"], {"wr": 22, "cm": 8})
        self.assertTrue(result["desktop_observed"])
        self.assertFalse(result["login_verified"])
        self.inputs["first"]["logwin.bin"] = log(detail=DETAIL.replace("setup=0", "setup=20"))
        self.assertFalse(self.cli("--capture", "first")["desktop_observed"])
        for key, value in (("cm=8", "cm=0"), ("wr=22", "wr=0"), ("er=0", "er=1"), ("st=3", "st=2"),
                           ("lba=1b0c6af", "lba=0"), ("direct=7", "direct=0"), ("fail=0", "fail=1")):
            with self.subTest(key=key):
                self.inputs["first"]["logwin.bin"] = log(detail=DETAIL.replace(key, value))
                self.cli("--capture", "first", passed=False)


if __name__ == "__main__":
    unittest.main()
