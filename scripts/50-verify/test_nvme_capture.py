"""Offline J3 readback with native-sector requests and a sparse FAT32 ESP."""
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from uuid import UUID

HERE = Path(__file__).resolve().parent
with patch.object(sys, "path", [str(HERE.parent / "lib"), str(HERE), *sys.path]):
    import nvme_capture as capture
    import test_resident_capture_verify as fixture
    from mk_esp_image import run_mtools
    from nvme_layout import NvmeLayout
    from storage_firehose import Namespace
    from storage_geometry import ufs_layout_from_probe
    from ufs_layout import ALIGN, BLOCK


SERIAL = "private-disk-serial"
CONTAINER = UUID("ad084550-310f-4171-aae6-76d245c827eb")
ARGS = fixture.NATIVE_ARGS + " q8b-nvme=1"


class Disk:
    """Expose only the J3 read interface. Unknown LBAs or file reuse fail the test."""

    def __init__(self, sector=512, *, extra=0, serial=SERIAL):
        layout = NvmeLayout(sector, 1_000_204_886_016 // sector + extra)
        self.namespace = Namespace(layout, serial)
        self.scale = BLOCK // sector
        main, backup = layout.gpt()
        self.tail = layout.sector_count - len(backup) // sector
        self.data = layout.store_first * self.scale
        self.log = layout.log_first * self.scale
        self.esp = ALIGN * self.scale
        self.blocks = {0: main, self.tail: backup}
        self.calls = []
        self.boot()

    def boot(self, attempt=41, boot_id=100, *, accepted=False, xid=10, uuid=CONTAINER, nsid=1, args=ARGS):
        layout = self.namespace.layout
        self.blocks[self.data] = fixture.superblock(xid=xid, identity=uuid.int, pages=layout.data_pages)
        self.files = fixture.esp(attempt, args, accepted=accepted, image=b"")
        del self.files["scratch-data.img"]
        media = (f"[Q8BStart] NVMe nsid={nsid} bps={layout.sector_size} last={layout.sector_count - 1} "
                 f"log4k={layout.log_first} args={len(args)} stage=log status=0x0000000000000000 "
                 f"ack={int(accepted)}\r\n").encode()
        report = self.files["XNU_PREBOOT.LOG"].replace(b"Ramdisk: 0 bytes", b"Ramdisk: none")
        report = report.replace(b" q8b-boot=", f" q8b-nsid=0x{nsid:08x} q8b-boot=".encode())
        report = report.replace(b"BOOT_FAIL.CNT:", media + b"BOOT_FAIL.CNT:")
        self.files["XNU_PREBOOT.LOG"] = fixture.PRIVATE.encode() + b"\r\n" + report
        block = capture.BOOT["health_block"](attempt, layout=layout)
        struct.pack_into("<Q", block, 16, boot_id)
        struct.pack_into("<I", block, 44, 17)  # Committed SHLOG001 linear message bytes.
        struct.pack_into("<32s", block, 88, fixture.PRIVATE.encode())
        fixture.seal(block)
        self.blocks[self.log] = block

    def read(self, lba, sectors, dest):
        self.calls.append((lba, sectors))
        with dest.open("xb") as out:
            if lba != self.esp:
                out.write(self.blocks[lba])
                return
            out.truncate(sectors * self.namespace.layout.sector_size)
        # Exercise the actual FAT reader, including long filenames and binary counter.
        image = str(dest)
        run_mtools(["mformat", "-F", "-i", image, "::"])
        run_mtools(["mmd", "-i", image, "::/EFI", "::/EFI/Q8B"])
        for name, data in self.files.items():
            run_mtools(["mcopy", "-i", image, "-", "::/EFI/Q8B/" + name], data)


class NvmeCaptureTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.base = Path(directory.name)
        self.work = self.base / "work"
        self.work.mkdir()
        self.first = self.base / "first"
        self.second = self.base / "second"
        self.disk = Disk()

    def collect(self, output, previous=None):
        try:
            return capture.capture(self.disk, self.disk.namespace.layout, self.work, output, previous)
        finally:
            self.assertEqual(list(self.work.iterdir()), [])

    def refused(self, previous=None):
        with self.assertRaises(ValueError) as error:
            self.collect(self.second, previous)
        self.assertNotIn(fixture.PRIVATE, str(error.exception))
        self.assertNotIn(SERIAL, str(error.exception))
        self.assertFalse(os.path.lexists(self.second))

    def test_native_offsets_private_receipts_and_consecutive_attempts(self):
        for sector, attempt, xid in ((512, 41, 11), (4096, (1 << 64) - 1, 10)):
            with self.subTest(sector=sector):
                disk = self.disk = Disk(sector, extra=13)
                layout = disk.namespace.layout
                disk.boot(attempt, nsid=7)
                first, second = self.base / str(sector) / "a", self.base / str(sector) / "b"
                result = self.collect(first)
                self.assertFalse(result["paired"] or result["previous_accepted"])
                self.assertEqual(capture.verify(first), result)
                main, backup = layout.gpt()
                self.assertEqual(disk.calls, [
                    (0, len(main) // sector), (layout.sector_count - len(backup) // sector, len(backup) // sector),
                    (layout.store_first * BLOCK // sector, BLOCK // sector),
                    ((1 << 20) // sector, (512 << 20) // sector), (layout.log_first * BLOCK // sector, BLOCK // sector)])
                next_id = 42 if attempt == 41 else 1
                disk.boot(next_id, 99, accepted=True, xid=xid, nsid=7)
                pair = self.collect(second, first)
                self.assertEqual(pair, capture.verify(second, first))
                self.assertTrue(pair["paired"] and pair["previous_accepted"])
                self.assertEqual(pair["previous_attempt"], result["attempt"])
                self.assertEqual((pair["attempt"], pair["xid"], pair["ready_round"], pair["rounds"]),
                                 (f"0x{next_id:016x}", xid, 3, 4))
                self.assertEqual((pair["sector_size"], pair["sector_count"], pair["log_lba"], pair["data_bytes"]),
                                 (sector, layout.sector_count, layout.log_first, layout.data_bytes))
                for folder in (first, second):
                    path, = folder.iterdir()
                    self.assertEqual(path.name, "capture.json")
                    self.assertEqual(path.stat().st_mode & 0o077, 0)
                    self.assertLess(path.stat().st_size, 1024)
                    evidence = path.read_text() + json.dumps(pair)
                    for secret in (SERIAL, str(CONTAINER), CONTAINER.hex, fixture.PRIVATE,
                                   fixture.PRIVATE.encode().hex(), "BootArgs", "SHLOG001"):
                        self.assertNotIn(secret, evidence)

    def test_namespace_binding_and_short_reads(self):
        layout = self.disk.namespace.layout
        with self.assertRaises(ValueError):
            capture.capture(self.disk, NvmeLayout(4096, layout.sector_count), self.work, self.first)
        self.assertFalse(self.disk.calls)
        self.disk = Disk(serial=None)
        self.refused()
        self.assertFalse(self.disk.calls)
        for key in (0, self.disk.tail, self.disk.data, self.disk.log):
            with self.subTest(lba=key):
                self.disk = Disk()
                self.disk.blocks[key] = self.disk.blocks[key][:-1]
                self.refused()

    def test_ufs_namespace_with_the_same_sector_geometry_is_not_j3(self):
        self.disk = Disk(BLOCK)
        layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=BLOCK,
                                       total_blocks=self.disk.namespace.layout.sector_count)
        self.disk.namespace = Namespace(layout, SERIAL)
        self.refused()
        self.assertFalse(self.disk.calls)

    def test_both_gpts_and_live_nxsb(self):
        disk = self.disk
        for key in (0, disk.tail, disk.data):
            block = bytearray(disk.blocks[key])
            block[-1] ^= 1
            with self.subTest(lba=key), patch.dict(disk.blocks, {key: block}):
                self.refused()
        pages = disk.namespace.layout.data_pages
        for kwargs in (dict(pages=pages + 1), dict(pages=pages, identity=0), dict(pages=pages, xid=0)):
            with self.subTest(kwargs=kwargs), patch.dict(disk.blocks, {disk.data: fixture.superblock(**kwargs)}):
                self.refused()
        self.assertNotIn(disk.esp, [lba for lba, _ in disk.calls])

    def test_efi_time_sample_and_kernel_argument_must_match(self):
        files = self.disk.files
        old = files["XNU_PREBOOT.LOG"]
        row = b"Q8B RTC: utc=1798675200 counter=14 zone=2047\r\n"
        stamp = b" q8b-rtc=0x6b359b000000000e"
        timed = (row + old).replace(b" q8b-nsid=", stamp + b" q8b-nsid=")
        with patch.dict(files, {"XNU_PREBOOT.LOG": timed}):
            self.collect(self.first)
        for bad in (row + old, row + timed, timed.replace(b"counter=14", b"counter=15"),
                    timed.replace(b"zone=2047", b"zone=60"), timed.replace(row, b"")):
            with self.subTest(report=bad[:32]), patch.dict(files, {"XNU_PREBOOT.LOG": bad}):
                self.refused()

    def test_preboot_namespace_and_efi_attempt_must_match(self):
        disk = self.disk
        report = disk.files["XNU_PREBOOT.LOG"]
        media = next(line for line in report.splitlines() if line.startswith(b"[Q8BStart]"))
        for before, after in ((media, b""), (media, media + b"\r\n" + media), (b"nsid=1", b"nsid=0"),
                              (b"nsid=1", b"nsid=4294967295"), (b"bps=512", b"bps=4096"),
                              (b"q8b-nsid=0x00000001", b"q8b-nsid=0x00000002"),
                              (b"last=", b"last=1"), (b"log4k=", b"log4k=1"), (b"args=", b"args=1"),
                              (b"stage=log", b"stage=backup"), (b"status=0x0", b"status=0x8"),
                              (b"ack=0", b"ack=1"), (b"0029", b"002a"), (b"BOOT_FAIL.CNT: 0", b"BOOT_FAIL.CNT: 1")):
            with self.subTest(value=after), patch.dict(disk.files, {"XNU_PREBOOT.LOG": report.replace(before, after)}):
                self.refused()
        for raw in (fixture.counter(42), fixture.counter(41, b"2"), fixture.counter(41)[:-1] + b"x"):
            with self.subTest(raw=raw), patch.dict(disk.files, {"BOOT_FAIL.CNT": raw}):
                self.refused()
        disk.boot(args=fixture.NATIVE_ARGS)
        self.refused()
        disk.boot(args=ARGS + " q8b-nvme=0")
        self.refused()

    def test_qbh1_crc_and_resealed_invalid_health(self):
        disk = self.disk
        for offset, kind, value in ((16, "Q", 0), (24, "Q", disk.namespace.layout.log_first + 1), (60, "I", 3),
                                    (72, "I", 1), (76, "I", 1), (80, "I", 1), (84, "I", 5),
                                    (260, "I", 7), (264, "Q", 40), (272, "I", 2), (272, "I", 5),
                                    (276, "I", 3), (280, "I", 7), (284, "I", 0)):
            block = bytearray(disk.blocks[disk.log])
            struct.pack_into("<" + kind, block, offset, value)
            if offset != 284:
                fixture.seal(block)
            with self.subTest(offset=offset, value=value), patch.dict(disk.blocks, {disk.log: block}):
                self.refused()

    def test_replay_disk_swap_container_change_and_xid_regression(self):
        self.collect(self.first)
        saved = (self.first / capture.RECEIPT).read_bytes()
        self.refused(self.first)
        for changes in (dict(accepted=False), dict(boot_id=100), dict(attempt=43), dict(xid=9),
                        dict(nsid=2), dict(uuid=UUID(int=92))):
            with self.subTest(changes=changes):
                options = dict(attempt=42, boot_id=101, accepted=True)
                self.disk.boot(**{**options, **changes})
                self.refused(self.first)
        for changes in (dict(serial="different"), dict(extra=1), dict(sector=4096)):
            with self.subTest(changes=changes):
                self.disk = Disk(**changes)
                self.disk.boot(42, 101, accepted=True)
                self.refused(self.first)
        self.assertEqual((self.first / capture.RECEIPT).read_bytes(), saved)

    def test_capture_directories_and_interrupted_reads(self):
        self.collect(self.first)
        self.disk.calls.clear()
        alias = self.base / "alias"
        alias.symlink_to(self.first, target_is_directory=True)
        for output in (self.first, alias, alias / "next"):
            with self.subTest(output=output), self.assertRaises(ValueError):
                self.collect(output, self.first)
        with self.assertRaises(ValueError):
            capture.capture(self.disk, self.disk.namespace.layout, alias, self.second, self.first)
        self.refused(alias)
        self.assertFalse(self.disk.calls)
        with patch.object(self.disk, "read", side_effect=OSError("transport interrupted")), self.assertRaises(OSError):
            self.collect(self.second, self.first)
        self.assertFalse(self.second.exists())
        self.disk.boot(42, 101, accepted=True)
        with patch.object(os, "link", side_effect=OSError("publication interrupted")), self.assertRaises(OSError):
            self.collect(self.second, self.first)
        self.assertFalse(self.second.exists())
        self.collect(self.second, self.first)

    def test_namespace_and_previous_receipt_must_stay_bound_during_readback(self):
        self.collect(self.first)
        path = self.first / capture.RECEIPT
        prior = path.read_bytes()
        disk = self.disk
        disk.boot(42, 101, accepted=True)
        read = disk.read
        original = disk.namespace

        def swap_disk(lba, sectors, dest):
            read(lba, sectors, dest)
            if lba == disk.log:
                disk.namespace = Namespace(original.layout, "another-disk")

        with patch.object(disk, "read", swap_disk):
            self.refused(self.first)
        self.assertEqual(path.read_bytes(), prior)
        disk.namespace = original

        def replace_previous(lba, sectors, dest):
            read(lba, sectors, dest)
            if lba == disk.log:
                record = json.loads(prior)
                record.pop("sha256")
                path.write_bytes(capture._encode(dict(record, xid=9)))

        with patch.object(disk, "read", replace_previous):
            self.refused(self.first)
        self.assertEqual(capture.verify(self.first)["xid"], 9)

    def test_offline_integrity_and_receipt_replay(self):
        self.collect(self.first)
        path = self.first / capture.RECEIPT
        raw = path.read_bytes()
        record = json.loads(raw)
        record.pop("sha256")
        for data in (raw[:-1], raw.replace(b'"xid": 10', b'"xid": 11'), b"{}",
                     capture._encode(dict(record, rounds=True)), capture._encode(dict(record, log_crc32=0)),
                     capture._encode(dict(record, counter=fixture.counter(42).hex()))):
            path.write_bytes(data)
            with self.assertRaises(ValueError):
                capture.verify(self.first)
        path.write_bytes(raw)
        with self.assertRaises(ValueError):
            capture.verify(self.first, self.first)
        saved = path.rename(self.base / "saved")
        path.symlink_to(saved)
        self.refused(self.first)


if __name__ == "__main__":
    unittest.main()
