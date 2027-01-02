"""Exercise both V2 EDL entry points with private files and synthetic Firehose receipts."""
from contextlib import ExitStack
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
with patch.object(sys, "path", [str(HERE.parent / "lib"), str(HERE), *sys.path]):
    import cable_edl
    from nvme_layout import NvmeLayout
    import qcom_macos_edl
    import recovery_content
    import recovery_usb
    import storage_edl
    import storage_firehose
    from storage_geometry import ufs_layout_from_probe
    import storage_plan
    from test_nvme_install import MemorySession
    from test_ufs_sparse_installer import superblock
    from ufs_layout import ALIGN, BLOCK


SLICE = 6 * BLOCK
BATCH = 64 * SLICE
MEDIA = (("ufs", BLOCK), ("nvme", 512), ("nvme", BLOCK))


class StorageEdlTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        base = Path(stack.enter_context(tempfile.TemporaryDirectory())).resolve()
        self.work = base / "work"
        self.work.mkdir()
        self.esp = base / "esp.img"
        boot = bytearray(SLICE)
        boot[11:13] = (512).to_bytes(2, "little")
        boot[32:36] = (BATCH // 512).to_bytes(4, "little")
        boot[510:512] = b"\x55\xaa"
        self.efi = bytes(boot) + bytes(BATCH - SLICE)
        self.esp.write_bytes(self.efi)
        # Two system transfers, combining WRITE and ZERO with a short final record.
        self.root = b"S" * SLICE + bytes(BATCH) + b"T" * (SLICE // 2)
        source = base / "system.img"
        source.write_bytes(self.root)
        sha = hashlib.sha256(self.root).hexdigest()
        self.reader = recovery_content.SystemReader(source, size=len(self.root), expected_sha256=sha)
        self.digests = b"".join(hashlib.sha256(self.root[i:i + SLICE]).digest()
                                for i in range(0, len(self.root), SLICE))
        ufs = ufs_layout_from_probe(mem_type="UFS", lun=0, block_size=BLOCK, total_blocks=20_000_013)
        for cls in (type(ufs), NvmeLayout):
            stack.enter_context(patch.multiple(cls, root_blocks=len(self.root) // BLOCK, efi_blocks=BATCH // BLOCK))
        stack.enter_context(patch.object(cable_edl, "EFI_BLOCKS", BATCH // BLOCK))
        stack.enter_context(patch.multiple(storage_plan, CHUNK=SLICE, IMAGE_SHA256=sha))
        stack.enter_context(patch.object(recovery_content, "CHUNK", SLICE))
        stack.enter_context(patch.object(recovery_usb, "SYSTEM_INDEX", hashlib.sha256(self.digests).hexdigest()))
        stack.enter_context(patch.object(storage_edl, "TRANSFER_BYTES", BATCH))
        self.port = 42 if sys.platform == "darwin" else "1-2"
        self.args = dict(esp=self.esp, edl=base / "edl", loader=base / "loader", work=self.work,
                         location=None, progress=None)
        stack.enter_context(patch.object(runpy, "run_path", side_effect=AssertionError("source-tree lookup")))
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.multiple(qcom_macos_edl, _LOCK=base / "lock", _run=self.command,
                                           _usb_devices=lambda: self.devices))

    def select(self, storage, sector, *, count=None):
        self.storage = storage
        self.memory = "UFS" if storage == "ufs" else "Nvme"
        if count is None:
            count = (64 << 20) // sector + 13
        self.info = dict(mem_type=self.memory, block_size=sector, total_blocks=count, serial_num=45)
        if storage == "ufs":
            self.layout = ufs_layout_from_probe(mem_type="UFS", lun=0, block_size=sector, total_blocks=count)
        else:
            self.layout = NvmeLayout(sector, count)
        self.disk = MemorySession(self.layout)
        self.devices = [(0x9008, self.port, 7)]
        self.writes = []
        self.reads = []
        self.after_write = None
        self.resets = 0
        self.reset_reply = b""
        self.scale = BLOCK // sector
        self.efi_lba = ALIGN * self.scale
        self.system = self.layout.system_first * self.scale
        self.store = self.layout.store_first * self.scale
        self.txn = self.store - self.scale
        self.main, self.backup = self.layout.gpt()
        self.tail = count - len(self.backup) // sector
        self.disk.load(self.txn, b"R" * BLOCK)
        self.disk.load(self.store, b"U" * BLOCK)

    def installed(self):
        self.disk.load(0, self.main)
        self.disk.load(self.tail, self.backup)
        self.disk.load(self.system, self.root)
        self.disk.load(self.store, superblock(self.layout.data_pages))

    def installed_for_reset(self, marker=None):
        self.installed()
        self.disk.load(self.txn, bytes(BLOCK))
        # Root and EFI occupy clusters 2 and 3. EFI/Q8B spans clusters 4 and 6.
        esp = bytearray(11 * BLOCK)
        struct.pack_into("<HBHB", esp, 11, 512, 8, 32, 2)
        struct.pack_into("<IIHHI", esp, 32, BATCH // 512, 8, 0, 0, 2)
        esp[82:90] = b"FAT32   "
        esp[510:512] = b"\x55\xaa"
        for table in (4 * BLOCK, 5 * BLOCK):
            struct.pack_into("<5I", esp, table + 8, 0x0fffffff, 0x0fffffff, 6, 0, 0x0fffffff)
        struct.pack_into("<11sB14xH", esp, 6 * BLOCK, b"EFI        ", 0x10, 3)
        struct.pack_into("<11sB14xH", esp, 7 * BLOCK, b"Q8B        ", 0x10, 4)
        esp[8 * BLOCK:9 * BLOCK:32] = b"\xe5" * (BLOCK // 32)
        if marker:
            struct.pack_into("<11sB", esp, 10 * BLOCK, marker, 0x20)
        self.disk.load(self.efi_lba, bytes(esp))

    def command(self, args, timeout, *, pass_fds):
        prefix = [self.args["edl"], "--loader", self.args["loader"], "--memory", self.memory]
        if self.storage == "nvme":
            prefix.extend(["--slot", "0"])
        prefix.extend(["--vid", "05c6", "--pid", "9008"])
        self.assertEqual(args[:len(prefix)], prefix)
        self.assertTrue(pass_fds)
        if args[-1] == "reset":
            self.resets += 1
            self.devices.clear()
            return self.reset_reply
        self.assertEqual(args[-2:], ["--lun", "0"])
        op, start, *params = args[args.index("Debug") + 1:-2]
        lba = int(start)
        sector = self.layout.sector_size
        events = ["Configure command ACKed.", f"Getting Storage Info for LUN 0 (StorageType: {self.memory}, Slot: 0)",
                  "DEVPRG LOG: INFO: " + json.dumps({"storage_info": self.info})]
        if op == "read-sector":
            count, path = params
            count = int(count)
            self.reads.append((lba, count * sector))
            path.write_bytes(self.disk.get(lba, count))
            events.extend([f"ReadToStream: LUN0, Slot: 0, FirstSector: {lba}, LastSector: {lba + count - 1}, "
                           f"SectorSize: {sector}", qcom_macos_edl._READ_RAW, qcom_macos_edl._READ_ACK])
        else:
            self.assertEqual(op, "write-sector")
            self.assertIn(int(params[0].name), pass_fds)
            payload = params[0].read_bytes()
            count = len(payload) // sector
            self.assertEqual(self.reads[-1], (0, sector))
            self.writes.append((lba, len(payload)))
            self.disk.load(lba, payload)
            if self.after_write:
                self.after_write(lba)
            events.extend([f"PROGRAM (from stream): LUN0, Slot: 0, StartSector: {lba}, numSectorsForXml: {count}, "
                           f"TotalBytesToStream: {len(payload)}, SectorSize: {sector}, File: input",
                           qcom_macos_edl._WRITE_RAW, qcom_macos_edl._WRITE_ACK])
        self.assertLessEqual(lba + count, self.layout.sector_count)
        return "".join(f"[DEBUG] {line}\n" for line in events).encode()

    def deploy(self, action, system=None):
        return storage_edl.deploy(self.storage, action, system=system, digests=self.digests, **self.args)

    def check_install(self, result, system_writes):
        expected = system_writes + [(self.txn, BLOCK), (self.efi_lba, BATCH),
                                    (self.tail, len(self.backup)), (0, len(self.main))]
        self.assertEqual(self.writes, expected)
        self.assertEqual(result["written_bytes"], sum(size for _, size in expected))
        self.assertEqual(self.disk.get(self.txn, self.scale), bytes(BLOCK))
        self.assertEqual(self.disk.get(self.store, self.scale), b"U" * BLOCK)
        self.assertFalse(any(self.store <= lba < self.tail for lba, _ in self.reads))
        self.assertEqual(self.disk.get(self.efi_lba, BATCH // self.layout.sector_size), self.efi)
        self.assertEqual(self.resets, 1)
        self.assertFalse(list(self.work.iterdir()))

    def test_install_coalesces_system_and_efi_then_publishes_backup_first(self):
        for storage, sector in MEDIA:
            with self.subTest(storage=storage, sector=sector):
                self.select(storage, sector)
                self.disk.load(self.system + SLICE // sector, b"X" * BLOCK)
                result = self.deploy("install", self.reader)
                self.check_install(result, [(self.system, BATCH),
                                            (self.system + BATCH // sector, len(self.root) - BATCH)])
                self.assertEqual(self.disk.get(self.system, len(self.root) // sector), self.root)
                self.assertEqual(result["sector_count"], self.layout.sector_count)

    def test_source_free_install_needs_every_system_digest_before_first_write(self):
        self.reader.source.unlink()
        for storage, sector in MEDIA:
            with self.subTest(storage=storage, sector=sector):
                self.select(storage, sector)
                self.disk.load(self.system, self.root)
                self.check_install(self.deploy("install"), [])
                self.select(storage, sector)
                self.disk.load(self.system, self.root[:-sector])
                with self.assertRaisesRegex(ValueError, "matching local media"):
                    self.deploy("install")
                self.assertEqual((self.writes, self.resets), ([], 0))

    def test_bootstrap_skips_system_and_needs_only_supplied_tools(self):
        for storage, sector in MEDIA:
            with self.subTest(storage=storage, sector=sector):
                self.select(storage, sector)
                self.check_install(storage_edl.bootstrap(storage, **self.args), [])
                self.assertFalse(any(self.system <= lba < self.txn for lba, _ in self.reads))

    def test_probed_ufs_tail_and_install_without_archive_module(self):
        count = (1 << 32) - 13
        self.select("ufs", BLOCK, count=count)
        with patch.dict(sys.modules, {"legacy_ufs": None}):
            with storage_firehose.UfsFirehose(self.args["edl"], self.args["loader"], location=self.port) as session:
                self.assertEqual(session.probe(self.work).layout.sector_count, count)
                with self.assertRaises(ValueError):
                    session.read(count - 1, 2, self.work / "outside")
                with self.assertRaises(ValueError):
                    session.write(count, self.esp)
            self.disk.load(self.system, self.root)
            self.check_install(self.deploy("install"), [])
            self.assertEqual(self.tail + len(self.backup) // BLOCK, count)

    def test_reset_failure_is_reported_after_readback(self):
        self.select("ufs", BLOCK)
        self.reset_reply = b"Reset command NACKed"
        with self.assertRaisesRegex(qcom_macos_edl.FirehoseError, "reset failed"):
            storage_edl.bootstrap("ufs", **self.args)
        self.assertEqual(self.resets, 1)
        self.assertFalse(list(self.work.iterdir()))

    def test_update_and_repair_preserve_file_data_and_transaction(self):
        for storage, sector in MEDIA:
            for action in ("update", "repair"):
                with self.subTest(storage=storage, sector=sector, action=action):
                    self.select(storage, sector)
                    self.installed()
                    result = self.deploy(action)
                    self.assertEqual(self.writes, [(self.efi_lba, BATCH)])
                    self.assertEqual(result["written_bytes"], BATCH)
                    self.assertEqual(result["read_bytes"], len(self.root) + BATCH + BLOCK +
                                     2 * (len(self.main) + len(self.backup) + BLOCK))
                    self.assertIn((self.txn, 2 * BLOCK), self.reads)
                    self.assertIn((self.store, BLOCK), self.reads)
                    self.assertEqual(self.disk.get(self.txn, self.scale), b"R" * BLOCK)
                    self.assertEqual(self.resets, 1)

    def test_pending_first_boot_keeps_its_efi_until_recovery_finishes(self):
        for storage, sector in MEDIA:
            for action in ("update", "repair", "reset"):
                with self.subTest(storage=storage, sector=sector, action=action):
                    self.select(storage, sector)
                    self.installed()
                    self.disk.load(self.txn, b"Q8BREC01".ljust(BLOCK, b"\0"))
                    with self.assertRaisesRegex(ValueError, "Recovery pending"):
                        self.deploy(action)
                    self.assertEqual((self.writes, self.resets), ([], 0))

    def test_factory_reset_reuses_system_and_only_publishes_efi(self):
        self.reader.source.unlink()
        for storage, sector in MEDIA:
            with self.subTest(storage=storage, sector=sector):
                self.select(storage, sector)
                self.installed_for_reset()
                before = self.disk.get(self.txn, 2 * self.scale)
                result = self.deploy("reset")
                self.assertEqual((result["action"], result["written_bytes"]), ("reset", BATCH))
                self.assertEqual(self.writes, [(self.efi_lba, BATCH)])
                self.assertEqual(self.disk.get(self.efi_lba, BATCH // sector), self.efi)
                self.assertEqual(self.disk.get(self.txn, 2 * self.scale), before)
                self.assertIn((self.system + BATCH // sector, len(self.root) - BATCH), self.reads)
                self.assertEqual(self.resets, 1)

    def test_factory_reset_requires_single_slot_and_empty_transaction(self):
        for marker in (b"STATE0  BIN", b"STATE1  BIN", b"SLOT0   BIN", b"SLOT1   BIN"):
            with self.subTest(marker=marker):
                self.select("nvme", 512)
                self.installed_for_reset(marker)
                with self.assertRaisesRegex(ValueError, "A/B"):
                    self.deploy("reset")
                self.assertEqual((self.writes, self.resets), ([], 0))
                self.assertFalse(any(lba >= self.efi_lba and lba < self.system and size > BLOCK
                                     for lba, size in self.reads))
        for area in ("main", "tail", "system", "store", "esp", "txn"):
            with self.subTest(area=area):
                self.select("ufs", BLOCK)
                self.installed_for_reset()
                lba = dict(main=0, tail=self.tail, system=self.system + BATCH // BLOCK,
                           store=self.store, esp=self.efi_lba, txn=self.txn)[area]
                self.disk.load(lba, bytes(BLOCK - 1) + b"!")
                with self.assertRaises(ValueError):
                    self.deploy("reset")
                self.assertEqual((self.writes, self.resets), ([], 0))

    def test_factory_reset_rechecks_guard_before_writing_and_before_reboot(self):
        for changed_during in ("system", "efi"):
            with self.subTest(changed_during=changed_during):
                self.select("nvme", BLOCK)
                self.installed_for_reset()
                self.args["progress"] = None
                if changed_during == "system":
                    def interrupt(message):
                        if "System 2/" in message:
                            self.disk.load(self.txn, b"!" * BLOCK)
                    self.args["progress"] = interrupt
                else:
                    self.after_write = lambda _: self.disk.load(self.txn, b"!" * BLOCK)
                with self.assertRaisesRegex(ValueError, "changed during reset"):
                    self.deploy("reset")
                self.assertEqual(self.writes, [] if changed_during == "system" else [(self.efi_lba, BATCH)])
                self.assertEqual(self.resets, 0)

    def test_mismatches_stop_publication_and_reset(self):
        for area in ("main", "tail", "system", "store"):
            with self.subTest(area=area):
                self.select("nvme", 512)
                self.installed()
                lba = 0 if area == "main" else getattr(self, area)
                self.disk.load(lba, bytes(BLOCK))
                with self.assertRaises(ValueError):
                    self.deploy("repair")
                self.assertEqual((self.writes, self.resets), ([], 0))
        for area in ("tail", "store"):
            with self.subTest(changed_after_efi=area):
                self.select("ufs", BLOCK)
                self.installed()
                self.after_write = lambda _: self.disk.load(getattr(self, area), bytes(BLOCK))
                with self.assertRaises(ValueError):
                    self.deploy("update")
                self.assertEqual((self.writes, self.resets), ([(self.efi_lba, BATCH)], 0))
        self.select("nvme", BLOCK)
        self.after_write = lambda lba: self.disk.load(lba, bytes(BLOCK))
        with self.assertRaisesRegex(ValueError, "readback"):
            self.deploy("install", self.reader)
        self.assertEqual((self.writes, self.resets), ([(self.system, BATCH)], 0))

    def test_dynamic_ufs_requires_lun_zero_and_reprobes_identity(self):
        self.select("ufs", BLOCK)
        for changes in (dict(lun=1), dict(block_size=512), dict(serial_num=0), dict(mem_type="NVMe")):
            with self.subTest(changes=changes), patch.dict(self.info, changes), self.assertRaises(qcom_macos_edl.FirehoseError):
                self.deploy("install", self.reader)
        self.installed()

        def swap(message):
            if "Writing" in message:
                self.info["serial_num"] += 1

        self.args["progress"] = swap
        with self.assertRaisesRegex(qcom_macos_edl.FirehoseError, "identity changed"):
            self.deploy("repair")
        self.assertEqual((self.writes, self.resets), ([], 0))
        disk = storage_firehose.Namespace(self.layout, 45)
        self.assertNotIn("serial", repr(disk))
        self.assertNotEqual(disk.fingerprint, storage_firehose.Namespace(self.layout, 46).fingerprint)
        other = NvmeLayout(BLOCK, self.layout.sector_count)
        self.assertNotEqual(disk.fingerprint, storage_firehose.Namespace(other, 45).fingerprint)


if __name__ == "__main__":
    unittest.main()
