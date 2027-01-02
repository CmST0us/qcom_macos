"""Exercise the shipped board reader and recovery paths with synthetic data."""
from contextlib import redirect_stdout
import hashlib
from io import BytesIO, StringIO
import json
import os
from pathlib import Path
import runpy
import shlex
import struct
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
import zlib


ROOT = Path(__file__).resolve().parents[2]
with patch.object(sys, "path", sys.path.copy()), patch.dict(sys.modules, power=object()):
    with patch.object(os, "environ", {}):
        DEVICE = runpy.run_path(str(ROOT / "scripts/40-deploy/dualboot-trial-device.py"))
    from display_log_decoder import LARGE_TRIAL_ARGS

EXECUTE = DEVICE["execute"]
BLOCK = DEVICE["BLOCK"]
SAVE, RESTORE = "q8b-12345678", "q8b-aabbccdd"
ORIGINAL, LAB, STORE = "a" * 64, "b" * 64, "c" * 64
EXTENTS = [[27957504, 28123392], [28133632, 28362240], [30999040, 31031552]]
SMALL = [(1, 3), (5, 7), (10, 13)]


class SyntheticBoard(unittest.TestCase):
    def setUp(self):
        self.area = bytearray(7 * BLOCK)
        self.short_at = None
        self.checks = []

    def commit(self, seed=ORIGINAL, tag=SAVE, length=4 * BLOCK + 57):
        payload = struct.pack("<II", 123, length - 8) + b"x" * (length - 8)
        digest = hashlib.sha256(payload).digest()
        header = struct.pack("<8sIIQQ32s32s16s", b"Q8BSNAP1", 1, 1, 10 << 30, length,
                             bytes.fromhex(seed), digest, tag.encode())
        self.area[:] = (header.ljust(BLOCK, b"\0") + payload).ljust(len(self.area), b"\0")
        return dict(source_tag=tag, seed=seed, payload_sha256=digest.hex(), records=1, payload_bytes=length)

    def scan(self, command, timeout):
        # Check the production LBAs, then substitute a tiny sda3 with dirty gaps.
        python, flag, program, check, layout = shlex.split(command)
        self.assertEqual((python, flag), ("python3", "-c"))
        self.assertEqual(json.loads(layout), EXTENTS)
        self.checks.append(check)
        stream = BytesIO(b"!" * (14 * BLOCK))
        cursor = 0
        for start, end in SMALL:
            stream.seek(start * BLOCK)
            size = (end - start) * BLOCK
            stream.write(self.area[cursor:cursor + size])
            cursor += size
        read = stream.read

        def part(size):
            return read(size - 1 if stream.tell() == self.short_at else size)

        stream.read = part
        device_open = Mock(return_value=stream)
        regions = [(DEVICE["USER_FIRST"] + start, DEVICE["USER_FIRST"] + end) for start, end in SMALL]
        self.output = StringIO()
        with patch.object(sys, "argv", [flag, check, json.dumps(regions)]), redirect_stdout(self.output):
            exec(program, {"open": device_open})
        device_open.assert_called_once_with("/dev/sda3", "rb", buffering=0)
        self.assertTrue(stream.closed)
        return self.output.getvalue().strip()


class SnapshotReaderTests(SyntheticBoard):
    def read(self):
        trial = dict(snapshot="save", snapshot_before="empty", tag=SAVE, seed_identity=ORIGINAL)
        return DEVICE["snapshot_after"](self.scan, trial)

    def empty(self):
        return DEVICE["snapshot_before"](self.scan, {"snapshot": "save"}, None)

    def test_layout_and_both_extent_transitions(self):
        self.assertEqual(sum(end - start for start, end in EXTENTS), 427008)
        self.assertEqual(EXTENTS[0][0] - DEVICE["USER_FIRST"] - 4297728, 1024)
        self.assertLessEqual(EXTENTS[1][1], DEVICE["STORE"])
        self.assertGreaterEqual(EXTENTS[2][0], DEVICE["STORE_LIMIT"])
        self.assertLessEqual(EXTENTS[2][1], DEVICE["EXPORT_FIRST"])
        for length in (9, BLOCK, BLOCK + 1, 3 * BLOCK, 4 * BLOCK + 1, 6 * BLOCK):
            with self.subTest(length=length):
                expected = self.commit(length=length)
                self.assertEqual(self.read(), expected)
                self.assertEqual(self.output.getvalue().split(), [
                    SAVE, ORIGINAL, expected["payload_sha256"], "1", str(length),
                    hashlib.sha256(self.area).hexdigest()])

    def test_blank_requires_every_extent_even_without_a_header(self):
        self.assertEqual(self.empty(), "empty")
        for offset in (0, BLOCK, 2 * BLOCK, 4 * BLOCK, -1):
            self.area[offset] = 1
            with self.subTest(offset=offset), self.assertRaisesRegex(SystemExit, "Nonzero"):
                self.empty()
            self.area[offset] = 0
        with self.assertRaisesRegex(SystemExit, "header"):
            self.read()

    def test_missing_commit_or_invalid_header(self):
        for offset, value in ((0, b"?"), (8, b"\2"), (12, bytes(4)), (12, struct.pack("<I", 163841)),
                              (16, b"\1"), (24, bytes(8)), (24, struct.pack("<Q", 6 * BLOCK + 1)),
                              (100, b"/"), (108, b"x"), (112, b"x"), (BLOCK - 1, b"x")):
            self.commit()
            self.area[offset:offset + len(value)] = value
            with self.subTest(offset=offset), self.assertRaisesRegex(SystemExit, "header"):
                self.read()
            self.assertEqual(self.output.getvalue(), "")

    def test_payload_hash_padding_and_unused_blocks(self):
        for offset in (64, BLOCK, 3 * BLOCK, 5 * BLOCK + 56, 5 * BLOCK + 57, -1):
            self.commit()
            self.area[offset] ^= 1
            with self.subTest(offset=offset), self.assertRaisesRegex(SystemExit, "digest|tail"):
                self.read()
        self.commit(LAB)
        with self.assertRaisesRegex(ValueError, "RAM seed"):
            self.read()

    def test_short_nonempty_read_is_fatal_at_header_and_each_extent(self):
        self.commit()
        for block in (1, 2, 5, 10):
            self.short_at = block * BLOCK
            with self.subTest(block=block), self.assertRaisesRegex(SystemExit, "Short"):
                self.read()
            self.assertEqual(self.output.getvalue(), "")
        self.area[:] = bytes(len(self.area))
        with self.assertRaisesRegex(SystemExit, "Short"):
            self.empty()

    def test_extra_output_and_non_tags_are_never_used_as_metadata(self):
        self.commit()
        self.read()
        reply = self.output.getvalue()
        for value in (reply + "extra", reply.replace(SAVE, "../trial.json"), "empty"):
            with self.assertRaisesRegex(ValueError, "response"):
                DEVICE["snapshot_after"](Mock(return_value=value), {})
        with self.assertRaisesRegex(ValueError, "confirmation"):
            DEVICE["snapshot_before"](Mock(return_value="empty\nextra"), {"snapshot": "save"}, None)


class SnapshotDeviceTests(SyntheticBoard):
    def setUp(self):
        super().setUp()
        self.enterContext(redirect_stdout(StringIO()))
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="qcom-macos-snapshot-test-")))
        self.captures = self.root / "out/hardware-captures"
        self.armed = self.root / "armed.json"
        self.boot = 1
        self.loader = self.root / "loader"
        self.loader.write_bytes(b"loader")
        self.fixed = {}
        for name, location in DEVICE["FIXED"].items():
            data = struct.pack("<8sIIQ", b"SHNGROOT", 2, 1, 4297728 * BLOCK) if name == "root" else b"GPT"
            (self.root / (name + ".bin")).write_bytes(data)
            self.fixed[location] = data
        header = bytearray((1 + DEVICE["BITMAP"]) * BLOCK)
        struct.pack_into("<8sIIQ32sI", header, 0, b"SHNGDATA", 1, 64, DEVICE["PAGES"], bytes.fromhex(ORIGINAL), 1)
        struct.pack_into("<I", header, 60, zlib.crc32(header[:60]))
        header[BLOCK] = 1
        self.fixed[DEVICE["STORE"], 1 + DEVICE["BITMAP"]] = header
        self.fixed[16, 240] = b"early evidence"
        self.fixed[DEVICE["USER_LIMIT"] - DEVICE["LOG_BLOCKS"], DEVICE["LOG_BLOCKS"]] = b"log evidence"
        self.publish = Mock()
        self.data = Mock(return_value=STORE)
        self.enterContext(patch.dict(
            EXECUTE.__globals__, TOP=self.root, TRIAL=self.root, INITIAL=self.root, START=self.loader,
            os=Mock(), subprocess=Mock(), inspect_board=Mock(return_value="boot"), shell=self.shell,
            read_blocks=lambda first, count: self.fixed[first, count], backup_display=Mock(),
            esp_backup=Mock(return_value="esp"), esp_files=self.esp_files, publish=self.publish,
            prepare_power=Mock(return_value=()), cold_boot=self.reboot, capture_display=Mock(),
            store_digest=self.data))

    def shell(self, command, timeout=None):
        if command.startswith("awk "):
            return "16000000"
        if command == "cat /proc/sys/kernel/random/boot_id":
            return str(self.boot)
        return self.scan(command, timeout)

    def esp_files(self, sha, out=None):
        if out:
            (out / "XNU_PREBOOT.LOG").write_text(
                f"QFB2 id=0x{self.info['tag'][4:]}\nVerified QFB2 crc32=0x12345678\n"
                f"QFD3 restored kernel blocks=1\nQ8B RTC: unavailable\nBootArgs: {self.info['boot_args']}\n")
        return {"efi/q8b/q8bstart.efi": hashlib.sha256(b"loader").hexdigest()}

    def reboot(self, trial, **kwargs):
        self.boot += 1
        if trial.get("snapshot") == "save":
            self.expected = self.commit(trial.get("ram_seed_identity", ORIGINAL))

    def pack(self, mode, *, lab=False):
        tag = RESTORE if mode == "restore" else SAVE
        args = (f"build-tag={tag} data-persist=0 log=1 q8b-ram=1 vm_compressor=2 "
                "log-reserve=1024 q8b-login-trace=1 q8b-uart=1 q8b-hid=1 boot-ui-trace=1 "
                "ethernet=1 aks-keybag=1 window-auto=0 autoreset=150 q8b-shot=120 "
                + " ".join(LARGE_TRIAL_ARGS))
        info = dict(tag=tag, profile="data-resume", ram_trial="setup", ram_policy=3, display=True,
                    base_sha256="d" * 64, seed_identity=ORIGINAL, sha256=hashlib.sha256(tag.encode()).hexdigest(),
                    delta_format="QFD3", memory_mib=12256, ram_seed_report=True, ram_io_report=True,
                    login_trace=True, account_check=True, account_policy=True, login_log=True,
                    uart_ethernet=True, crc32="12345678")
        if lab:
            info.update(ram_seed_identity=LAB, ram_seed_sha256="e" * 64, store_seed_sha256="f" * 64)
            args += " lab=1"
        if mode:
            info["snapshot"] = mode
            args += " q8s=1" if mode == "save" else " q8s=2"
        self.info = dict(info, boot_args=args)
        (self.root / "trial.json").write_text(json.dumps(self.info))
        return self.captures / tag / "trial.json"

    def assert_evidence_only(self, manifest):
        self.assertFalse(manifest.exists())
        self.assertEqual((manifest.parent / "early.bin").read_bytes(), b"early evidence")
        self.assertEqual((manifest.parent / "logwin.bin").read_bytes(), b"log evidence")
        self.assertTrue((manifest.parent / "XNU_PREBOOT.LOG").is_file())

    def test_lab_run_then_separate_restore_arm_and_capture(self):
        save = self.pack("save", lab=True)
        binding = EXECUTE("check")
        EXECUTE("run", prefetched=(binding, STORE))
        restore = self.pack("restore", lab=True)
        EXECUTE("check")
        EXECUTE("arm")
        armed = json.loads(self.armed.read_text())
        self.assertEqual(armed["snapshot_before"]["sha256"], hashlib.sha256(self.area).hexdigest())
        self.reboot(armed)
        EXECUTE("capture")
        for path in (save, restore):
            trial = json.loads(path.read_text())
            self.assertEqual(trial["snapshot_result"], self.expected)
            self.assertEqual(trial["snapshot_result"]["seed"], LAB)
            self.assertEqual(trial["store_after"], trial["store_before"])
            self.assertNotIn("snapshot_before", trial)
        self.assertEqual(self.checks, ["empty", "empty", "committed", "committed", "committed", "committed"])

    def test_original_seed_pair_and_default_off(self):
        self.pack("save")
        EXECUTE("run")
        restore = self.pack("restore")
        EXECUTE("run")
        self.assertEqual(json.loads(restore.read_text())["snapshot_result"]["seed"], ORIGINAL)
        self.checks.clear()
        self.pack(None)
        EXECUTE("check")
        self.assertFalse(self.checks)

    def test_guard_and_dirty_save_block_every_publish(self):
        self.pack("save")
        self.area[-1] = 1
        for action in ("check", "arm", "run"):
            with self.subTest(action=action), self.assertRaisesRegex(SystemExit, "Nonzero"):
                EXECUTE(action)
        self.fixed[DEVICE["FIXED"]["root"]] = struct.pack("<8sIIQ", b"SHNGROOT", 2, 1, 4297729 * BLOCK)
        with self.assertRaisesRegex(SystemExit, "guard"):
            EXECUTE("arm")
        self.publish.assert_not_called()
        self.assertFalse(self.armed.exists())

    def test_restore_needs_matching_recovered_save_and_original_store(self):
        source = self.pack("save")
        self.commit()
        self.pack("restore")
        with self.assertRaisesRegex(ValueError, "save capture"):
            EXECUTE("check")
        self.area[:] = bytes(len(self.area))
        self.pack("save")
        EXECUTE("run")
        saved = json.loads(source.read_text())
        self.pack("restore")
        self.publish.reset_mock()
        for changed in (dict(tag=RESTORE), dict(snapshot="restore"), dict(boot_id_after=saved["boot_id"]),
                        dict(store_before="0" * 64), dict(store_after=None), dict(snapshot_result=None),
                        dict(snapshot_result=dict(self.expected, records=True)),
                        dict(snapshot_result=dict(self.expected, records=2))):
            source.write_text(json.dumps(dict(saved, **changed)))
            with self.subTest(changed=changed), self.assertRaises(ValueError):
                EXECUTE("arm")
        source.write_text(json.dumps(saved))
        self.data.return_value = "0" * 64
        with self.assertRaisesRegex(SystemExit, "since snapshot save"):
            EXECUTE("arm")
        self.publish.assert_not_called()

    def test_replacement_with_a_matching_manifest_cannot_reuse_preflight_or_armed_state(self):
        source = self.pack("save")
        EXECUTE("run")
        self.pack("restore")
        binding = EXECUTE("check")
        EXECUTE("arm")
        armed = self.armed.read_bytes()
        saved = json.loads(source.read_text())
        saved["snapshot_result"] = self.commit(length=BLOCK)
        source.write_text(json.dumps(saved))
        self.publish.reset_mock()
        with self.assertRaisesRegex(SystemExit, "during preflight"):
            EXECUTE("run", prefetched=(binding, STORE))
        with self.assertRaisesRegex(SystemExit, "after arming"):
            EXECUTE("arm")
        self.publish.assert_not_called()
        self.assertEqual(self.armed.read_bytes(), armed)

    def test_bad_save_tag_or_digest_never_publishes_a_source(self):
        manifest = self.pack("save")
        EXECUTE("arm")
        self.boot += 1
        self.commit(tag=RESTORE)
        with self.assertRaisesRegex(ValueError, "armed trial"):
            EXECUTE("capture")
        self.assert_evidence_only(manifest)
        self.commit()
        self.area[BLOCK + 1] ^= 1
        with self.assertRaisesRegex(SystemExit, "digest"):
            EXECUTE("capture")
        self.assert_evidence_only(manifest)

    def test_valid_replacement_after_restore_arm_and_changed_store_both_fail(self):
        self.pack("save")
        EXECUTE("run")
        manifest = self.pack("restore")
        EXECUTE("arm")
        self.boot += 1
        self.commit(length=BLOCK)
        with self.assertRaisesRegex(ValueError, "changed during restore"):
            EXECUTE("capture")
        self.assert_evidence_only(manifest)
        self.commit()
        self.data.return_value = "0" * 64
        with self.assertRaisesRegex(SystemExit, "Persistent Data changed"):
            EXECUTE("capture")
        self.assert_evidence_only(manifest)


if __name__ == "__main__":
    unittest.main()
