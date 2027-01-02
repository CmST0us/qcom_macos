"""A separate RAM volume must never be mistaken for the original UFS store."""
from contextlib import redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import struct
import sys
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from ram_trial_binding import configured_seed  # noqa: E402

VERIFY = runpy.run_path(str(ROOT / "scripts/50-verify/verify-boot-logs.py"))
DEVICE = runpy.run_path(str(ROOT / "scripts/40-deploy/dualboot-trial-device.py"))
READER = runpy.run_path(str(VERIFY["READER"]))
BLOCK = VERIFY["BLOCK"]
TAG = "q8b-12345678"
ORIGINAL = "a" * 64
CONFIGURED = "b" * 64
TRIAL = dict(profile="data-resume", ram_trial="setup", display=True, delta_format="QFD3",
             base_sha256="c" * 64, seed_identity=ORIGINAL, store_seed_sha256="d" * 64,
             ram_seed_identity=CONFIGURED, ram_seed_sha256="e" * 64,
             ram_seed_report=True, login_trace=True,
             boot_args="lab=1 q8b-login-trace=1 q8b-ram=1 data-persist=0 vm_compressor=2")
LEGACY_TRIAL = dict(profile="data-resume", ram_trial="setup", display=True, delta_format="QFD3",
                    base_sha256=TRIAL["base_sha256"], seed_identity=ORIGINAL, login_trace=True,
                    boot_args=TRIAL["boot_args"].removeprefix("lab=1 "))
ORIGINAL_TRIAL = dict(LEGACY_TRIAL, ram_seed_report=True, ram_io_report=True)
CONFIGURED_TRIAL = dict(TRIAL, ram_io_report=True)
LAUNCHD = "[initproc] pid=1 name=launchd\n"
IO_OK = "[q8b-ram-io] sync=7 invalid=0 offline=0\n"
MESSAGES = (b"exec: pid 1 launchd\npid 1 kern.initproc_spawned=1\nexec: pid 2 xpcproxy\n"
            b"[Event: mount-phase-1] Doing boot task\n[Event: mount-phase-2] Doing boot task\n"
            b"[Event: init-with-data-volume] Doing boot task\n"
            b"exit: pid 3 apfs_boot_util status 0\nexit: pid 4 apfs_boot_util status 0\n")


def ram_slot(*identities, io=IO_OK):
    seeds = "".join(f"[q8b-seed] identity={value}\n" for value in identities)
    return (f"{LAUNCHD}[data]\nD st=0 lba=0 pres=0 ld=0 wr=0 cm=0 er=0 pages=0\n"
            f"[q8b-ram] bytes=4096 wr=1 fail=0\n{seeds}{io}")


def verify_window(trial, *samples, slots_written=None, slot_count=None, slot_tags=None):
    """Feed the real SHLOG001 reader, including the commit boundary and ring wrap."""
    written = len(samples) if slots_written is None else slots_written
    count = slot_count or len(samples)
    blocks = READER["LOG_BLOCKS"]
    first = blocks - count - 1  # Leave the last block for the mount checkpoint.
    uptime = 2 * (written - 1)
    header = dict(magic=b"SHLOG001", version=1, header_bytes=READER["HEADER"].size, boot_id=1,
                  first_lba=31246080 - blocks, window_blocks=blocks, msg_first=1, msg_blocks=1,
                  msg_bytes=len(MESSAGES), slot_first=first, slot_blocks=1, slot_count=count,
                  slots_written=written, uptime_s=uptime, rounds=written, write_errors=0,
                  gpt_open=0, gpt_last=0, state=2, tag=TAG.encode())
    blob = bytearray(blocks * BLOCK)
    READER["HEADER"].pack_into(blob, 0, *(header[key] for key in READER["FIELDS"]))
    blob[BLOCK:BLOCK + len(MESSAGES)] = MESSAGES
    for index, sample in enumerate(samples):
        start = (first + index % count) * BLOCK
        tag = (slot_tags or {}).get(index, TAG)
        slot = f"#slot {index} t={2 * index}s tag={tag}\n{sample}".encode()
        blob[start:start + BLOCK] = slot.ljust(BLOCK, b"\0")
    checkpoint = f"SHSTG001\ntag={TAG}\nsequence=1\npid=1\nstage=Data mount returned result=0\n"
    blob[-BLOCK:] = checkpoint.encode().ljust(BLOCK, b"\0")
    manifest = dict(trial, tag=TAG, boot_args=f"{trial['boot_args']} autoreset={uptime}")
    errors = []
    with redirect_stdout(StringIO()) as output:
        VERIFY["window"](blob, manifest, True, errors)
    return errors, output.getvalue()


class RamSeedTests(unittest.TestCase):
    def test_configured_volume_requires_all_bindings(self):
        self.assertIsNone(configured_seed(dict(seed_identity=ORIGINAL)))
        self.assertEqual(configured_seed(TRIAL), CONFIGURED)
        fresh = dict(TRIAL, ram_first_install=True, boot_args=TRIAL["boot_args"].removeprefix("lab=1 "))
        self.assertEqual(configured_seed(fresh), CONFIGURED)
        self.assertEqual(configured_seed(dict(fresh, ram_layout="group")), CONFIGURED)
        for malformed in (dict(TRIAL, ram_first_install=True), dict(fresh, ram_first_install=1),
                          dict(TRIAL, ram_layout="group"), dict(fresh, ram_layout="unknown"),
                          dict(ORIGINAL_TRIAL, ram_first_install=True)):
            with self.assertRaises(ValueError):
                configured_seed(malformed)
        regular = dict(TRIAL, login_trace=False, boot_args="q8b-ram=1 data-persist=0 vm_compressor=2")
        self.assertEqual(configured_seed(regular), CONFIGURED)
        for key in TRIAL:
            with self.subTest(key=key), self.assertRaises(ValueError):
                configured_seed({k: v for k, v in TRIAL.items() if k != key})
        for changed in (dict(ram_seed_identity=ORIGINAL), dict(store_seed_sha256=TRIAL["ram_seed_sha256"]),
                        dict(ram_trial="persistent"), dict(profile="data-init"), dict(delta_format="QFD2")):
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                configured_seed({**TRIAL, **changed})
        for extra in (" lab=1", " data-persist=2", " data-init-empty=1", " data-reset=1"):
            with self.subTest(extra=extra), self.assertRaises(ValueError):
                configured_seed(dict(TRIAL, boot_args=TRIAL["boot_args"] + extra))

    def test_blank_header_with_unexpected_bitmap_never_initializes(self):
        data = bytearray(81 * 4096)
        self.assertEqual(DEVICE["store_state"]({}, data), "data-init")
        with self.assertRaises(SystemExit):
            DEVICE["store_state"]({"persistent_login": True}, data)
        with self.assertRaises(SystemExit):
            DEVICE["store_state"]({}, data[:-1])
        data[-1] = 1
        with self.assertRaises(SystemExit):
            DEVICE["store_state"]({}, data)

    def test_only_original_matches_store_before_and_after(self):
        for identity in (ORIGINAL, CONFIGURED):
            data = bytearray(81 * 4096)
            struct.pack_into("<8sIIQ32sI", data, 0, b"SHNGDATA", 1, 64, 2621440, bytes.fromhex(identity), 1)
            struct.pack_into("<I", data, 60, zlib.crc32(data[:60]))
            data[4096] = 1
            errors = []
            with redirect_stdout(StringIO()):
                VERIFY["store"](data, TRIAL, errors)
                if identity == ORIGINAL:
                    self.assertEqual(DEVICE["store_state"](TRIAL, data), "data-resume")
                    self.assertFalse(errors)
                else:
                    with self.assertRaises(SystemExit):
                        DEVICE["store_state"](TRIAL, data)
                    self.assertTrue(errors)
            data[4096] = 0
            with self.assertRaises(SystemExit):
                DEVICE["store_state"](TRIAL, data)

    def test_bootlog_requires_exactly_one_effective_seed(self):
        header = dict(slots_written=2, slot_first=0, slot_count=2, slot_blocks=1, uptime_s=2)
        for identities in ([], [ORIGINAL], [CONFIGURED], [CONFIGURED, CONFIGURED]):
            window = bytearray()
            for i in range(2):
                slot = f"#slot {i} t={2 * i}s tag=test\n{ram_slot(*identities, io='')}"
                window.extend(slot.encode().ljust(BLOCK, b"\0"))
            errors = []
            with redirect_stdout(StringIO()):
                VERIFY["persistence"](window, header, "test", True, errors, True, ram_identity=CONFIGURED)
            self.assertEqual(not errors, identities == [CONFIGURED])

    def test_prepared_account_cannot_be_classified_as_new(self):
        record = "exec: pid 251 QcomMacosUser\nexit: pid 251 QcomMacosUser status "
        check = VERIFY["account_status"]
        self.assertIn("预置管理员、", check(record + "0x1100\n", configured=True, policy=True))
        self.assertNotIn("核验通过", check(record + "0x1100\n", policy=True))
        self.assertNotIn("新建", check(record + "0\n", configured=True, policy=True))


class RamBootLogTests(unittest.TestCase):
    def assert_seed_rejected(self, errors, output, index):
        self.assertRegex("\n".join(errors), rf"slot {index}\b.*种子身份")
        self.assertNotIn("[RAM Seed] 已核实", output)

    def test_manifest_and_committed_seed_match(self):
        regular = dict(CONFIGURED_TRIAL, login_trace=False, boot_args="q8b-ram=1 data-persist=0 vm_compressor=2")
        for case, trial, identity in (
            ("A/A", ORIGINAL_TRIAL, ORIGINAL),
            ("B/B", CONFIGURED_TRIAL, CONFIGURED),
            ("B/B without lab", regular, CONFIGURED),
        ):
            with self.subTest(case=case):
                slot = ram_slot(identity)
                errors, output = verify_window(trial, slot, slot)
                self.assertEqual(errors, [])
                self.assertIn(f"[RAM Seed] 已核实 2 槽的实际种子身份 {identity}", output.splitlines())

    def test_manifest_and_committed_seed_mismatch(self):
        for case, trial, identity in (("A/B", ORIGINAL_TRIAL, CONFIGURED), ("B/A", CONFIGURED_TRIAL, ORIGINAL)):
            with self.subTest(case=case):
                slot = ram_slot(identity)
                errors, output = verify_window(trial, slot, slot)
                self.assert_seed_rejected(errors, output, 0)

    def test_middle_slot_needs_one_matching_seed_even_after_wrap(self):
        good = ram_slot(CONFIGURED)
        for case, middle in (
            ("missing", ram_slot()),
            ("duplicate", ram_slot(CONFIGURED, CONFIGURED)),
            ("conflicting", ram_slot(CONFIGURED, ORIGINAL)),
            ("changed", ram_slot(ORIGINAL)),
            ("truncated", ram_slot(CONFIGURED[:-1])),
            ("past NUL", ram_slot() + f"\0[q8b-seed] identity={CONFIGURED}\n"),
        ):
            with self.subTest(case=case):
                errors, output = verify_window(CONFIGURED_TRIAL, good, good, middle, good, slot_count=3)
                self.assert_seed_rejected(errors, output, 2)

    def test_tag_prefix_cannot_extend_the_current_boot(self):
        good = ram_slot(ORIGINAL)
        errors, output = verify_window(ORIGINAL_TRIAL, good, good, good, slot_tags={1: TAG + "0"})
        self.assertIn("slot 1 的 PID 1 观测中断", errors)
        self.assertNotIn("[RAM Seed] 已核实", output)

    def test_committed_seed_mismatch_before_first_launchd_sample(self):
        # Slot 0 already reports a RAM write and an identity for this boot.
        good = ram_slot(ORIGINAL)
        first = ram_slot(CONFIGURED).removeprefix(LAUNCHD)
        errors, output = verify_window(ORIGINAL_TRIAL, first, good, good)
        self.assert_seed_rejected(errors, output, 0)

    def test_committed_io_error_before_first_launchd_sample(self):
        good = ram_slot(ORIGINAL)
        first = good.removeprefix(LAUNCHD).replace("invalid=0", "invalid=1")
        errors, output = verify_window(ORIGINAL_TRIAL, first, good, good)
        self.assertIn("slot 0 内存 Data 有无效或离线的块请求", errors)
        self.assertNotIn("[RAM Seed] 已核实", output)

    def test_uncommitted_overwritten_and_nul_tail_evidence_is_ignored(self):
        good = ram_slot(ORIGINAL)
        stale = ram_slot(CONFIGURED, io=IO_OK.replace("offline=0", "offline=1"))
        for case, slots, bounds in (
            ("uncommitted", (good, good, stale), dict(slots_written=2)),
            ("overwritten", (stale, good, good), dict(slot_count=2)),
            ("past NUL", (good, good + "\0" + stale), {}),
        ):
            with self.subTest(case=case):
                errors, output = verify_window(ORIGINAL_TRIAL, *slots, **bounds)
                self.assertEqual(errors, [])
                self.assertIn(f"[RAM Seed] 已核实 2 槽的实际种子身份 {ORIGINAL}", output.splitlines())
                self.assertNotIn("offline=1", output)

    def test_legacy_ram_without_reports_does_not_claim_verification(self):
        slot = ram_slot(io="")
        errors, output = verify_window(LEGACY_TRIAL, slot, slot)
        self.assertEqual(errors, [])
        self.assertNotIn("[RAM Seed] 已核实", output)
        self.assertNotIn("[q8b-ram-io]", output)

    def test_seed_only_manifest_accepts_missing_io_but_checks_present_counters(self):
        slot = ram_slot(CONFIGURED, io="")
        errors, output = verify_window(TRIAL, slot, slot)
        self.assertEqual(errors, [])
        self.assertIn(f"[RAM Seed] 已核实 2 槽的实际种子身份 {CONFIGURED}", output.splitlines())
        self.assertNotIn("[q8b-ram-io]", output)
        failed = IO_OK.replace("offline=0", "offline=1")
        errors, output = verify_window(TRIAL, slot + failed, slot)
        self.assertIn("slot 0 内存 Data 有无效或离线的块请求", errors)
        self.assertNotIn("[RAM Seed] 已核实", output)

    def test_io_only_manifest_requires_counters_without_claiming_seed_identity(self):
        trial = dict(LEGACY_TRIAL, ram_io_report=True)
        errors, output = verify_window(trial, ram_slot(), ram_slot())
        self.assertEqual(errors, [])
        self.assertIn(IO_OK.rstrip(), output.splitlines())
        self.assertNotIn("[RAM Seed] 已核实", output)
        errors, _ = verify_window(trial, ram_slot(io=""), ram_slot())
        self.assertIn("slot 0 内存 Data 请求计数缺失、重复或无效", errors)

    def test_lab_cannot_substitute_for_configured_volume_bindings(self):
        for trial in (LEGACY_TRIAL, ORIGINAL_TRIAL):
            forged = dict(trial, boot_args=TRIAL["boot_args"])
            for identity in (ORIGINAL, CONFIGURED):
                with self.subTest(report=trial.get("ram_seed_report"), identity=identity):
                    with self.assertRaisesRegex(ValueError, "配置卷"):
                        verify_window(forged, ram_slot(identity), ram_slot(identity))

    def test_persistent_data_uses_ufs_counters_without_ram_witnesses(self):
        trial = dict(profile="data-resume", seed_identity=ORIGINAL, boot_args="data-persist=2")
        slot = f"{LAUNCHD}[data]\nD st=2 lba={28362415:x} pages=2621440 wr=1 cm=1 er=0 gpt=0/0\n"
        for manifest in (trial, dict(trial, ram_seed_report=True, ram_io_report=True)):
            with self.subTest(report=manifest.get("ram_seed_report")):
                errors, output = verify_window(manifest, slot, slot)
                self.assertEqual(errors, [])
                self.assertNotIn("[RAM Seed]", output)
                self.assertNotIn("[q8b-ram-io]", output)
        errors, _ = verify_window(trial, slot, slot.replace("cm=1", "cm=0"))
        self.assertIn("native_data 缺少本轮写入和提交证据 (wr>0 cm>0)", errors)

    def test_ram_io_reports_only_last_committed_counters(self):
        first = ram_slot(ORIGINAL, io=IO_OK.replace("sync=7", "sync=0"))
        pending = ram_slot(ORIGINAL, io=IO_OK.replace("sync=7", "sync=8"))
        errors, output = verify_window(ORIGINAL_TRIAL, first, ram_slot(ORIGINAL), pending, slots_written=2)
        self.assertEqual(errors, [])
        rows = [line for line in output.splitlines() if line.startswith("[q8b-ram-io]")]
        self.assertEqual(rows, [IO_OK.rstrip()])

    def test_ram_io_requires_one_complete_record_per_committed_slot(self):
        good = ram_slot(CONFIGURED)
        for case, io in (
            ("missing", ""),
            ("duplicate", IO_OK * 2),
            ("conflicting", IO_OK + IO_OK.replace("invalid=0", "invalid=1")),
            ("truncated", IO_OK.split(" offline=")[0]),
            ("malformed", IO_OK.replace("sync=7", "sync=x")),
            ("past NUL", "\0" + IO_OK),
        ):
            with self.subTest(case=case):
                errors, output = verify_window(CONFIGURED_TRIAL, good, ram_slot(CONFIGURED, io=io), good)
                self.assertIn("slot 1 内存 Data 请求计数缺失、重复或无效", errors)
                self.assertNotIn("[RAM Seed] 已核实", output)

    def test_invalid_or_offline_request_in_any_committed_slot_fails(self):
        for field in ("invalid", "offline"):
            failed = IO_OK.replace(f"{field}=0", f"{field}=1")
            for index in range(3):
                with self.subTest(field=field, index=index):
                    slots = [ram_slot(ORIGINAL)] * 3
                    slots[index] = ram_slot(ORIGINAL, io=failed)
                    errors, output = verify_window(ORIGINAL_TRIAL, *slots)
                    self.assertIn(f"slot {index} 内存 Data 有无效或离线的块请求", errors)
                    self.assertNotIn("[RAM Seed] 已核实", output)
