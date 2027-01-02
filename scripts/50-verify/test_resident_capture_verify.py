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

spec = importlib.util.spec_from_file_location("resident_capture_verify", Path(__file__).with_name("verify-resident-capture.py"))
capture_verify = importlib.util.module_from_spec(spec)
spec.loader.exec_module(capture_verify)
from apfs_seed_layout import fletcher64
from legacy_ufs import FULL
from nvme_layout import NvmeLayout
from storage_geometry import ufs_layout_from_probe

ARGS = ("-v native-ufs-root=1 native-ufs-coherent=0 data-init-empty=1 data-persist=2 "
        "data-fua=1 log-reserve=1024 log=1 log-display=1 q8b-usb=1 q8b-dpu=3")
V2_ARGS = ARGS.replace("log-reserve=1024", "log-reserve=32")
NATIVE_ARGS = V2_ARGS.replace("data-init-empty=1", "q8b-apfs=1")
RTC_ROW = b"Q8B RTC: utc=1798675200 counter=14 zone=2047\r\n"
RTC_ARG = b" q8b-rtc=0x6b359b000000000e"
UNAVAILABLE = b"Q8B RTC: unavailable\r\n"
PAGE = 4096
SIZE = 10 << 30
V2_PAGES = 26_806_988
V2_SIZE = 109_801_422_848
NATIVE_PAGES = FULL.data_pages
PRIVATE = "sensitive-fixture-never-echo"


def seed(size):
    return struct.pack("<8sIIQQQQ", b"DBRDISK1", 1, PAGE, size, 1, PAGE, PAGE) + b"A" * PAGE


SEED = seed(SIZE)
V2_SEED = seed(V2_SIZE)


def counter(attempt, digit=b"1"):
    raw = bytearray(struct.pack("<c2sBIQ", digit, b"B1", 15, 0, attempt))
    struct.pack_into("<I", raw, 4, zlib.crc32(raw))
    return bytes(raw)


def esp(attempt, args=ARGS, accepted=False, image=SEED):
    lines = ["BOOT_XNU.FLAG consumed: NO", "AUTO_BOOT.FLAG present: YES", "ENTER_FASTBOOT.FLAG consumed: NO"]
    if accepted:
        lines.append("BootHealth: accepted")
    lines.extend(["BOOT_FAIL.CNT: 0", "BootMode: STANDALONE_AUTO", r"KernelPath: \EFI\Q8B\kernel.macho",
                  f"Ramdisk: {len(image)} bytes", "ArgsSource: BOOT_ARGS.TXT",
                  f"BootArgs: {args} q8b-boot=0x{attempt:016x}", "Calling Loader->Boot()..."])
    return {"AUTO_BOOT.FLAG": b"1", "BOOT_FAIL.CNT": counter(attempt),
            "BOOT_ARGS.TXT": (args + "\r\n").encode(), "scratch-data.img": image,
            "XNU_PREBOOT.LOG": ("\r\n".join(lines) + "\r\n").encode()}


def store(bits=5, generation=1, identity=None, *, pages=SIZE // PAGE):
    if identity is None:
        identity = hashlib.sha256(b"SHNGSEED2" + struct.pack("<QQ", pages * PAGE, 1) + b"A" * PAGE).digest()
    bitmap_bytes = ((pages + 32767) // 32768) * PAGE
    data = bytearray(PAGE + bitmap_bytes)
    struct.pack_into("<8sIIQ32sI", data, 0, b"SHNGDATA", 1, 64, pages, identity, generation)
    struct.pack_into("<I", data, 60, zlib.crc32(data[:60]))
    data[PAGE:] = bits.to_bytes(bitmap_bytes, "little")
    return data


def superblock(xid=10, identity=1, pages=NATIVE_PAGES):
    data = bytearray(PAGE)
    struct.pack_into("<QQII4sIQ", data, 8, 1, xid, 0x80000001, 0, b"NXSB", PAGE, pages)
    data[72:88] = identity.to_bytes(16, "big")
    data[:8] = fletcher64(data[8:])
    return data


def seal(window):
    struct.pack_into("<I", window, 284, zlib.crc32(window[:284]))


def log(attempt=41, state=3, boot_id=100, detail="", message=b"startup", required=15, observed=15, *,
        v2=False, log_first=FULL.log_first):
    # Only materialize the prefix through the last committed sample.
    raw = bytearray((1025 + 4 * 16) * PAGE)
    struct.pack_into("<8sIIQQ8I6I", raw, 0, b"SHLOG001", 5, 168, boot_id, log_first,
                     8192, 1, 1024, len(message), 1025, 16, 447, 4, 6, 4, 0, 0, 0, 2)
    if not v2:
        struct.pack_into("<5I", raw, 120, 0, 65536, 0, 0, 65536)
    struct.pack_into("<4I", raw, 148, 1, 0, len(message), 0)
    struct.pack_into("<4sIQIII", raw, 256, b"QBH1", required, attempt, 3, state, observed)
    seal(raw)
    raw[PAGE:PAGE + len(message)] = message
    for index in range(4):
        start = (1025 + index * 16) * PAGE
        row = (f"#slot {index} t={2 * index}s tag=\n" + detail + "\0[panic] stale\n").encode()
        raw[start:start + len(row)] = row
    return raw


def ufs_geometry(layout):
    return (f"[  1.240001]: Q8B UFS layout v3: lun0={layout.total} "
            f"data={layout.data_pages} log={layout.log_first}\n").encode()


def early(message, tail=b""):
    blocks, pos = divmod(len(message), PAGE)
    header = f"Q8BLOG01\ncur_lba={17 + blocks}\nsec_pos={pos}\ntotal_bytes={len(message)}\nerrs=0\n"
    return header.encode().ljust(PAGE, b"\0") + message + tail


EARLY_PREFIX = b"A" * 364 + b"\n"
EARLY_PANIC = f"panic(cpu 0 caller 0x1234): kmem_range_init: {PRIVATE} @vm_kern.c:3241\n".encode()


DETAIL = ("[q8b-gop] stage=10 ws=14 copy=0 direct=7 fail=0\n"
          "[q8b-ui] ws=14 login=15 setup=0 chooser=0 finder=17 dock=18\n"
          "[data]\nD st=3 hdr=1 gpt=0/0 lba=1b0c6af pres=2 ld=1 wr=22 cm=8 er=0 pages=2621440\n")
V2_DETAIL = DETAIL.replace("lba=1b0c6af", "lba=439900").replace("pages=2621440", "pages=26806988")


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

    def full_capture(self, name="first", *, bits=5, detailed=False):
        resume = name == "next"
        attempt = 42 if resume else 41
        args = V2_ARGS + (" log-sys=1" if detailed else "")
        detail = V2_DETAIL.replace("st=3 hdr=1", "st=2 hdr=0") if resume else V2_DETAIL
        self.fat[name] = esp(attempt, args, accepted=resume, image=V2_SEED)
        self.inputs[name] = {"store.bin": store(bits, pages=V2_PAGES),
                             "logwin.bin": log(attempt, 2 if resume else 3, 101 if resume else 100,
                                               detail=detail if detailed else "", v2=True)}

    def metadata(self, path):
        if path.name in self.inputs:
            return SimpleNamespace(st_mode=stat.S_IFDIR)
        if path.name != "esp.img" and path.name not in self.inputs[path.parent.name]:
            raise FileNotFoundError
        sizes = {"esp.img": 512 << 20, "early.bin": 240 * PAGE, "logwin.bin": 8192 * PAGE,
                 "store.bin": len(self.inputs[path.parent.name]["store.bin"])}
        return SimpleNamespace(st_mode=stat.S_IFREG, st_size=sizes[path.name], st_dev=1,
                               st_ino=2, st_mtime_ns=3, st_ctime_ns=4)

    def native_capture(self, name="first", detailed=False, *, layout=FULL, message=b"startup"):
        resume = name == "next"
        attempt = 42 if resume else 41
        args = NATIVE_ARGS + (" log-sys=1" if detailed else "")
        files = esp(attempt, args, accepted=resume, image=b"")
        del files["scratch-data.img"]
        files["XNU_PREBOOT.LOG"] = files["XNU_PREBOOT.LOG"].replace(b"Ramdisk: 0 bytes", b"Ramdisk: none")
        self.fat[name] = files
        detail = V2_DETAIL.replace("st=3 hdr=1", "st=2 hdr=0").replace("pres=2", "pres=0")
        detail = detail.replace("26806988", str(layout.data_pages))
        self.inputs[name] = {"store.bin": superblock(xid=attempt, pages=layout.data_pages),
                             "logwin.bin": log(attempt, 2, attempt + 100, detail=detail if detailed else "",
                                               message=message, v2=True, log_first=layout.log_first)}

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
                patch.object(capture_verify, "run_mtools", self.mtools), redirect_stdout(out), redirect_stderr(err):
            code = capture_verify.main(list(args))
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

    def test_legacy_reserved_export_window_and_capacity(self):
        raw = self.inputs["first"]["logwin.bin"]
        result = self.cli("--capture", "first")
        self.assertEqual((result["layout_version"], result["pages"], result["data_bytes"], result["data_gib"]),
                         (1, 2_621_440, SIZE, 10))
        self.assertEqual((result["store_lba"], result["metadata_blocks"], result["log_reserve_mib"]),
                         (28_362_415, 81, 1024))
        with patch.dict(self.inputs["first"], {"logwin.bin": log(v2=True)}):
            self.cli("--capture", "first", passed=False)
        struct.pack_into("<7I", raw, 120, 0, 65536, PAGE, 1, 65536, 32768, PAGE)
        seal(raw)
        self.cli("--capture", "first")
        struct.pack_into("<I", raw, 140, 0)
        seal(raw)
        self.cli("--capture", "first", passed=False)
        struct.pack_into("<2I", raw, 136, 0, 32768)
        seal(raw)
        self.cli("--capture", "first", passed=False)

    def test_native_pair_tracks_apfs_identity_across_checkpoints(self):
        self.native_capture()
        self.native_capture("next", detailed=True)
        args = ("--capture", "next", "--previous", "first", "--expect", "resume")
        result = self.cli(*args)
        self.assertEqual((result["layout_version"], result["data_mode"], result["metadata_blocks"]),
                         (3, "native-apfs", 0))
        self.assertEqual((result["geometry_source"], result["sector_count"]), ("legacy-ufs", FULL.total))
        self.assertEqual((result["page_first_lba"], result["pages"], result["xid"]), (4430080, NATIVE_PAGES, 42))
        self.assertEqual(result["data_counters"], {"wr": 22, "cm": 8})
        self.assertNotIn("added_pages", result)
        self.assertIsNone(result["present"])
        self.assertTrue(result["paired"])
        for bad in (superblock(xid=40), superblock(xid=42, identity=2), superblock(identity=0),
                    superblock(pages=V2_PAGES), store(pages=V2_PAGES), bytes(PAGE)):
            with patch.dict(self.inputs["next"], {"store.bin": bad}):
                self.cli(*args, passed=False)

    def test_native_ufs_pair_binds_unrounded_capacity_and_data_samples(self):
        count = (64 << 30) // PAGE + 13
        layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=PAGE, total_blocks=count)
        for name in ("first", "next"):
            self.native_capture(name, detailed=True, layout=layout, message=ufs_geometry(layout))
        args = ("--capture", "next", "--previous", "first")
        result = self.cli(*args)
        self.assertTrue(result["paired"])
        self.assertEqual((result["geometry_source"], result["sector_size"], result["sector_count"]),
                         ("boot-log", PAGE, count))
        self.assertEqual((result["pages"], result["data_bytes"], result["log_lba"]),
                         (layout.data_pages, layout.data_bytes, layout.log_first))
        self.assertEqual(result["store_lba"] + result["pages"], result["log_lba"])
        self.assertEqual(result["data_counters"], {"wr": 22, "cm": 8})
        # The same log offset, APFS UUID and block count do not bind the physical tail.
        other = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=PAGE, total_blocks=count + 1)
        self.assertEqual(other.log_first, layout.log_first)
        self.native_capture("next", layout=other, message=ufs_geometry(other))
        self.assertIn("LUN 0", self.cli(*args, passed=False)["error"])

    def test_native_ufs_geometry_must_match_receipt_nxsb_and_committed_rows(self):
        layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=PAGE, total_blocks=(256 << 30) // PAGE)
        self.native_capture(detailed=True, layout=layout, message=ufs_geometry(layout))
        self.cli("--capture", "first")
        inputs = self.inputs["first"]
        with patch.dict(inputs, {"store.bin": superblock()}):
            self.assertIn("NXSB", self.cli("--capture", "first", passed=False)["error"])
        wrong_log = bytearray(inputs["logwin.bin"])
        struct.pack_into("<Q", wrong_log, 24, FULL.log_first)
        seal(wrong_log)
        with patch.dict(inputs, {"logwin.bin": wrong_log}):
            self.assertIn("SHLOG001", self.cli("--capture", "first", passed=False)["error"])
        for before, after in ((f"pages={layout.data_pages}", f"pages={FULL.data_pages}"), ("pres=0", "pres=1")):
            damaged = inputs["logwin.bin"].replace(before.encode(), after.encode(), 1)
            with self.subTest(field=before), patch.dict(inputs, {"logwin.bin": damaged}):
                self.assertIn("Data", self.cli("--capture", "first", passed=False)["error"])
        self.native_capture(layout=layout)
        self.cli("--capture", "first", passed=False)

    def test_native_ufs_historical_fallback_never_masks_bad_geometry(self):
        report = ufs_geometry(FULL)
        count = f"lun0={FULL.total} ".encode()
        historical = report.replace(count, b"")
        self.native_capture(message=historical)
        self.assertEqual(self.cli("--capture", "first")["geometry_source"], "legacy-ufs")
        for bad in (report.replace(count, b"lun0=0 "), report.replace(count, b"lun0=4294967297 "),
                    report.replace(b"lun0=", b"lun1="), report.replace(count, PRIVATE.encode()),
                    report.replace(b"data=", b"data=1"), report.replace(b"log=", b"log=1"),
                    historical.replace(b"data=", b"data=1"), report + report.replace(count, f"lun0={FULL.total + 1} ".encode()),
                    historical.replace(b"Q8B UFS", b"Q8B NVMe")):
            with self.subTest(message=bad):
                self.native_capture(message=bad)
                self.cli("--capture", "first", passed=False)

    def test_native_ufs_uses_only_current_ring_bytes_across_wrap(self):
        layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=PAGE, total_blocks=FULL.total + 269)
        row = ufs_geometry(layout)
        self.native_capture()
        raw = self.inputs["first"]["logwin.bin"]
        raw[PAGE + 100:PAGE + 100 + len(row)] = row  # Stale message past the committed end.
        self.assertEqual(self.cli("--capture", "first")["geometry_source"], "legacy-ufs")
        self.native_capture(layout=layout)
        raw = self.inputs["first"]["logwin.bin"]
        cap = 1024 * PAGE
        split = row.index(b" data=")
        raw[PAGE + cap - split:PAGE + cap] = row[:split]
        raw[PAGE:PAGE + len(row) - split] = row[split:]
        struct.pack_into("<I", raw, 44, cap)
        struct.pack_into("<IIQ", raw, 148, 1, 0, cap + len(row) - split)
        seal(raw)
        result = self.cli("--capture", "first")
        self.assertEqual((result["geometry_source"], result["sector_count"]), ("boot-log", layout.total))

    def test_auto_fixed_disk_capture_uses_installed_args_and_rejects_transport_leaks(self):
        self.native_capture()
        files = self.fat["first"]
        files["BOOT_ARGS.TXT"] = (NATIVE_ARGS + " q8b-disk=auto\n").encode()
        files["XNU_PREBOOT.LOG"] = b"[Q8BStart] storage=auto\r\n" + files["XNU_PREBOOT.LOG"]
        self.assertEqual(self.cli("--capture", "first")["mode"], "resume")
        report = files["XNU_PREBOOT.LOG"]
        for extra in (b"q8b-disk=auto", b"q8b-nvme=1", b"q8b-nsid=1", b"q8b-rtc=1"):
            with self.subTest(extra=extra):
                with patch.dict(files, {"BOOT_ARGS.TXT": files["BOOT_ARGS.TXT"].rstrip() + b" " + extra}):
                    self.cli("--capture", "first", passed=False)
                leaked = report.replace(b" q8b-boot=", b" " + extra + b" q8b-boot=")
                with patch.dict(files, {"XNU_PREBOOT.LOG": leaked}):
                    self.cli("--capture", "first", passed=False)
        legacy = esp(41)
        legacy["BOOT_ARGS.TXT"] = (ARGS + " q8b-disk=auto").encode()
        legacy["XNU_PREBOOT.LOG"] = b"[Q8BStart] storage=auto\r\n" + legacy["XNU_PREBOOT.LOG"]
        with self.assertRaises(capture_verify.Invalid):
            capture_verify.preboot(legacy, capture_verify.LEGACY)

    def test_ufs_clock_is_reconstructed_from_a_single_independent_sample(self):
        self.native_capture()
        files = self.fat["first"]
        files["BOOT_ARGS.TXT"] = (NATIVE_ARGS + " q8b-disk=auto\n").encode()
        original = b"[Q8BStart] storage=auto\r\n" + files["XNU_PREBOOT.LOG"]
        timed = (RTC_ROW + original).replace(b" q8b-boot=", RTC_ARG + b" q8b-boot=")
        for report in (timed, UNAVAILABLE + original, original):
            with patch.dict(files, {"XNU_PREBOOT.LOG": report}):
                self.assertEqual(self.cli("--capture", "first")["attempt"], "0x0000000000000029")
        for bad in (RTC_ROW + original, RTC_ROW + timed, UNAVAILABLE + timed,
                    timed.replace(RTC_ROW, b""), timed.replace(RTC_ROW, UNAVAILABLE),
                    timed.replace(b"counter=14", b"counter=15"), timed.replace(b"zone=2047", b"zone=1"),
                    timed.replace(b" q8b-boot=", b" q8b-nsid=0x00000007 q8b-boot="),
                    b"[Q8BStart] NVMe nsid=7\r\n" + timed):
            with self.subTest(report=bad[:48]), patch.dict(files, {"XNU_PREBOOT.LOG": bad}):
                self.cli("--capture", "first", passed=False)

    def test_legacy_ufs_clock_and_static_injection(self):
        files = self.fat["first"]
        original = files["XNU_PREBOOT.LOG"]
        files["XNU_PREBOOT.LOG"] = (RTC_ROW + original).replace(b" q8b-boot=", RTC_ARG + b" q8b-boot=")
        self.assertEqual(self.cli("--capture", "first")["mode"], "fresh")
        files["BOOT_ARGS.TXT"] = files["BOOT_ARGS.TXT"].rstrip() + RTC_ARG
        files["XNU_PREBOOT.LOG"] = files["XNU_PREBOOT.LOG"].replace(RTC_ROW, b"")
        self.cli("--capture", "first", passed=False)

    def test_auto_nvme_capture_uses_probed_namespace_and_independent_clock(self):
        self.native_capture()
        files = self.fat["first"]
        files["BOOT_ARGS.TXT"] = NATIVE_ARGS.replace(" log=1", " q8b-disk=auto log=1").encode()
        report = files["XNU_PREBOOT.LOG"].replace(b" log=1", b" q8b-nvme=1 log=1")
        report = report.replace(b" q8b-boot=", RTC_ARG + b" q8b-nsid=0x00000007 q8b-boot=")
        files["XNU_PREBOOT.LOG"] = b"[Q8BStart] storage=auto\r\n" + RTC_ROW + report
        layout = NvmeLayout(512, (256 << 30) // 512 + 13)
        result = capture_verify.preboot(files, layout, nsid=7)
        self.assertEqual(result[:2], (41, False))
        with self.assertRaises(capture_verify.Invalid):
            capture_verify.preboot(files, FULL, nsid=7)
        for nsid in (None, 0, 1, 0xffffffff):
            with self.subTest(nsid=nsid), self.assertRaises(capture_verify.Invalid):
                capture_verify.preboot(files, layout, nsid=nsid)
        for before, after in ((b"counter=14", b"counter=15"), (b"q8b-nvme=1", b"q8b-disk=auto"),
                              (b" q8b-nvme=1", b""), (b"q8b-nsid=0x00000007", b"q8b-nsid=0x00000006")):
            invalid = files["XNU_PREBOOT.LOG"].replace(before, after)
            with self.subTest(before=before), patch.dict(files, {"XNU_PREBOOT.LOG": invalid}), \
                    self.assertRaises(capture_verify.Invalid):
                capture_verify.preboot(files, layout, nsid=7)

    def test_native_rejects_overlay_and_bad_header(self):
        self.native_capture()
        data, files = self.inputs["first"], self.fat["first"]
        for extra in ({"scratch-data.img": V2_SEED}, {"BOOT_ARGS.TXT": V2_ARGS.encode()},
                      {"BOOT_ARGS.TXT": (NATIVE_ARGS + " data-init-empty=1").encode()},
                      {"XNU_PREBOOT.LOG": files["XNU_PREBOOT.LOG"].replace(b"none", b"0 bytes")}):
            with patch.dict(files, extra):
                self.cli("--capture", "first", passed=False)
        with patch.dict(data, {"logwin.bin": log(state=3, v2=True)}):
            self.cli("--capture", "first", passed=False)
        data["store.bin"][200] ^= 1
        self.cli("--capture", "first", passed=False)

    def test_v2_resident_geometry_and_last_page(self):
        self.full_capture(bits=(1 << (V2_PAGES - 1)) | 5)
        result = self.cli("--capture", "first", "--expect", "fresh")
        self.assertEqual((result["layout_version"], result["block_bytes"], result["pages"], result["present"]),
                         (2, PAGE, V2_PAGES, 3))
        self.assertEqual((result["data_bytes"], result["data_gb"], result["data_gib"]),
                         (V2_SIZE, 109.801422848, 102.26054382324219))
        self.assertEqual((result["store_lba"], result["metadata_blocks"], result["page_first_lba"]),
                         (4_430_080, 820, 4_430_900))
        self.assertEqual((result["log_lba"], result["log_blocks"], result["log_reserve_mib"]),
                         (31_237_888, 8192, 32))
        self.assertEqual(result["page_first_lba"] + result["pages"], result["log_lba"])
        self.assertFalse(result["log_sys"] or result["login_verified"])
        self.assertIsNone(result["data_counters"])
        self.inputs["first"]["store.bin"] = store((1 << V2_PAGES) - 1, pages=V2_PAGES)
        self.assertEqual(self.cli("--capture", "first")["present"], V2_PAGES)

    def test_v2_detailed_pair_requires_high_page_and_same_layout(self):
        args = ("--capture", "next", "--previous", "first", "--expect", "resume")
        high = 1 << (V2_PAGES - 1)
        self.full_capture("next", bits=high | 13, detailed=True)
        self.assertIn("布局", self.cli(*args, passed=False)["error"])
        self.full_capture(bits=high | 5, detailed=True)
        result = self.cli(*args)
        self.assertEqual((result["previous_present"], result["present"], result["added_pages"]), (3, 4, 1))
        self.assertEqual(result["data_counters"], {"wr": 22, "cm": 8})
        self.assertTrue(result["paired"] and result["desktop_observed"])
        self.inputs["next"]["store.bin"] = store(15, pages=V2_PAGES)
        self.cli(*args, passed=False)

    def test_v2_metadata_length_and_bitmap_padding(self):
        self.full_capture()
        data = self.inputs["first"]
        valid = data["store.bin"]
        self.assertEqual(len(valid), 820 * PAGE)
        for size in (81 * PAGE, 819 * PAGE, len(valid) - 1, len(valid) + 1, 821 * PAGE):
            with self.subTest(size=size), patch.dict(data, {"store.bin": valid[:size].ljust(size, b"\0")}):
                self.cli("--capture", "first", passed=False)
        for bit in (V2_PAGES, V2_PAGES + 4, 819 * PAGE * 8 - 1):
            with self.subTest(bit=bit):
                data["store.bin"] = store((1 << bit) | 5, pages=V2_PAGES)
                self.assertIn("尾位", self.cli("--capture", "first", passed=False)["error"])
        data["store.bin"] = store(0, pages=V2_PAGES)
        self.cli("--capture", "first", passed=False)

    def test_v2_seed_capacity_alignment_and_resealed_store_header(self):
        self.full_capture()
        files = self.fat["first"]
        for offset, fmt, value in ((8, "I", 2), (12, "I", 512), (16, "Q", V2_SIZE + 1),
                                   (16, "Q", V2_SIZE - PAGE), (16, "Q", V2_SIZE + PAGE),
                                   (32, "Q", PAGE + 1), (40, "Q", PAGE - 1)):
            image = bytearray(V2_SEED)
            struct.pack_into("<" + fmt, image, offset, value)
            with self.subTest(offset=offset, value=value), patch.dict(files, {"scratch-data.img": image}):
                self.cli("--capture", "first", passed=False)
        for offset, fmt, value in ((8, "I", 2), (12, "I", 128), (16, "Q", 2_621_440),
                                   (16, "Q", V2_PAGES + 1), (24, "32s", bytes(32)), (64, "I", 1)):
            raw = store(pages=V2_PAGES)
            struct.pack_into("<" + fmt, raw, offset, value)
            struct.pack_into("<I", raw, 60, zlib.crc32(raw[:60]))
            with self.subTest(offset=offset, value=value), patch.dict(self.inputs["first"], {"store.bin": raw}):
                self.cli("--capture", "first", passed=False)

    def test_self_consistent_but_unsupported_capacity_is_rejected(self):
        pages = V2_PAGES - 4
        self.fat["first"] = esp(41, V2_ARGS + " log-sys=1", image=seed(pages * PAGE))
        self.inputs["first"] = {"store.bin": store(pages=pages),
                                "logwin.bin": log(detail=V2_DETAIL.replace("26806988", str(pages)), v2=True)}
        self.assertIn("DBRDISK1", self.cli("--capture", "first", passed=False)["error"])

    def test_v2_rejects_mixed_seed_arguments_and_store(self):
        with patch.dict(self.inputs["first"], {"store.bin": store(pages=V2_PAGES)}):
            self.cli("--capture", "first", passed=False)
        self.full_capture()
        with patch.dict(self.inputs["first"], {"store.bin": store()}):
            self.cli("--capture", "first", passed=False)
        for args, image in ((ARGS, V2_SEED), (V2_ARGS, SEED), (V2_ARGS + " log-reserve=1024", V2_SEED),
                            (V2_ARGS.replace("log-reserve=32", "log-reserve=31"), V2_SEED),
                            (V2_ARGS.replace("log-reserve=32", ""), V2_SEED)):
            with self.subTest(args=args), patch.dict(self.fat, first=esp(41, args, image=image)):
                self.cli("--capture", "first", passed=False)
        for key in ("diag", "diag-export", "gpu-trace", "q8b-shot", "phase1-obs"):
            with self.subTest(key=key), patch.dict(self.fat, first=esp(41, V2_ARGS + f" {key}=1", image=V2_SEED)):
                self.cli("--capture", "first", passed=False)

    def test_v2_rejects_shifted_log_and_all_export_fields_even_with_valid_crc(self):
        self.full_capture()
        for offset, value in ((8, 4), (24, 31_237_887), (32, 8191), (36, 2), (48, 1024),
                              (120, 1), (124, 65536), (128, 1), (132, 1), (136, 65536), (140, 1), (144, 1)):
            raw = log(v2=True)
            struct.pack_into("<I", raw, offset, value)
            seal(raw)
            with self.subTest(offset=offset), patch.dict(self.inputs["first"], {"logwin.bin": raw}):
                self.cli("--capture", "first", passed=False)
        self.inputs["first"]["logwin.bin"] = log()
        self.cli("--capture", "first", passed=False)

    def test_v2_checks_data_rows_even_when_optional(self):
        self.full_capture()
        for before, after in (("lba=439900", "lba=1b0c6af"), ("lba=439900", "lba=439901"),
                              ("pages=26806988", "pages=2621440"), ("pages=26806988", "pages=26806989"),
                              ("pres=2", "pres=3"), ("st=3", "st=0"), ("hdr=1", "hdr=0"),
                              ("er=0", "er=1"), ("gpt=0/0", "gpt=1/0"), ("[data]", "[data]\n[data]")):
            detail = V2_DETAIL.replace(before, after)
            self.inputs["first"]["logwin.bin"] = log(detail=detail, v2=True)
            with self.subTest(before=before, after=after):
                self.cli("--capture", "first", passed=False)
        self.full_capture(detailed=True)
        self.inputs["first"]["logwin.bin"] = log(detail=V2_DETAIL.partition("[data]")[0], v2=True)
        self.cli("--capture", "first", passed=False)

    def test_v2_checks_earlier_slots_while_store_attaches(self):
        self.full_capture(detailed=True)
        raw = self.inputs["first"]["logwin.bin"]
        start = 1025 * PAGE
        for lba, pages, passed in (("0", 0, True), ("439900", V2_PAGES, True),
                                   ("1b0c6af", V2_PAGES, False), ("0", 2_621_440, False)):
            row = ("#slot 0 t=0s tag=\n[data]\nD st=0 hdr=9 gpt=ff/ff "
                   f"lba={lba} pres=0 ld=0 wr=0 cm=0 er=0 pages={pages}\n\0").encode()
            raw[start:start + len(row)] = row
            with self.subTest(lba=lba, pages=pages):
                self.cli("--capture", "first", passed=passed)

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
        for field, value in (("st_size", 80 * PAGE), ("st_size", 820 * PAGE),
                             ("st_mode", stat.S_IFLNK), ("st_ino", 12)):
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
