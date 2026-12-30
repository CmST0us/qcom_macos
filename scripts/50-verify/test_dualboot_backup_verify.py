"""只使用缩小的双系统 LUN0 夹具，核对离线恢复材料。"""
from contextlib import redirect_stderr, redirect_stdout
import hashlib
import importlib
import io
import json
import os
from pathlib import Path
import struct
import tempfile
import unittest
from unittest.mock import patch
from uuid import UUID
import zlib


rollback = importlib.import_module("verify-dualboot-backup")
BLOCK = 4096
IMAGES = (("first.img", 0, 8), ("efi.img", 8, 32), ("ubuntu.img", 40, 64),
          ("userdata.img", 104, 24), ("last.img", 128, 8))
TOTAL = 136
STORE = 109
PAGES = 9
GUID = UUID("d4657183-92e9-4d23-bc9f-26a86b05ade3")
PRIVATE = "private-fixture-do-not-print"


def sha(data):
    return hashlib.sha256(data).hexdigest()


def gpt(entries, backup=False):
    header = bytearray(BLOCK)
    current, other, table = (TOTAL - 1, 1, TOTAL - 5) if backup else (1, TOTAL - 1, 2)
    struct.pack_into("<8s4I4Q16sQIII", header, 0, b"EFI PART", 0x10000, 92, 0, 0,
                     current, other, 6, TOTAL - 6, GUID.bytes_le, table, 128, 128, zlib.crc32(entries))
    struct.pack_into("<I", header, 16, zlib.crc32(header[:92]))
    if backup:
        return entries + header
    mbr = bytearray(BLOCK)
    struct.pack_into("<B3xII", mbr, 450, 0xEE, 1, TOTAL - 1)
    mbr[510:512] = b"\x55\xaa"
    return mbr + header + entries


def superblock(group):
    data = bytearray(1024)
    struct.pack_into("<I", data, 4, 64)
    struct.pack_into("<I", data, 0x18, 2)
    struct.pack_into("<I", data, 0x20, 32)
    struct.pack_into("<HH", data, 0x38, 0xEF53, int(group == 0))
    struct.pack_into("<HIII", data, 0x5A, group, 4, 0xC0, 0x401)
    data[0x68:0x78] = bytes(range(16))
    data[0x88:0x88 + len(PRIVATE)] = PRIVATE.encode()
    data[0x175] = 1
    struct.pack_into("<I", data, 0x3FC, rollback.crc32c(data[:0x3FC]))
    return data


class BoardLayout(unittest.TestCase):
    def test_original_board_ranges_without_opening_any_images(self):
        self.assertEqual(rollback.BLOCK, 4096)
        self.assertEqual(rollback.TOTAL, 31_246_336)
        self.assertEqual(rollback.IMAGES, (
            ("first.img", 0, 256), ("efi.img", 256, 65_536), ("ubuntu.img", 65_792, 23_592_960),
            ("userdata.img", 23_658_752, 7_587_328), ("last.img", 31_246_080, 256)))
        self.assertEqual((rollback.STORE, rollback.PAGES), (28_362_415, 2_621_440))
        self.assertEqual(rollback.STORE + 81 + rollback.PAGES, 30_983_936)


class Rollback(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="verify-dualboot-backup-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.backup = self.root / "backup"
        self.backup.mkdir()
        layout = patch.multiple(rollback, IMAGES=IMAGES, TOTAL=TOTAL, STORE=STORE, PAGES=PAGES,
                                BUFFER=3 * BLOCK + 79)
        layout.start()
        self.addCleanup(layout.stop)
        self.images = {name: bytearray(count * BLOCK) for name, _, count in IMAGES}
        self.entries = bytearray(4 * BLOCK)
        for index, ((label, kind), (_, first, count)) in enumerate(zip(rollback.PARTITIONS, IMAGES[1:])):
            struct.pack_into("<16s16sQQQ72s", self.entries, 128 * index, kind, UUID(int=index + 1).bytes_le,
                             first, first + count - 1, 0, label.encode("utf-16le"))
        self.images["first.img"][:6 * BLOCK] = gpt(self.entries)
        self.images["last.img"][-5 * BLOCK:] = gpt(self.entries, True)
        efi = self.images["efi.img"]
        struct.pack_into("<HBHBHH", efi, 11, 512, 1, 32, 2, 0, 0)
        struct.pack_into("<IIHHI", efi, 32, len(efi) // 512, 2, 0, 0, 2)
        efi[82:90] = b"FAT32   "
        efi[510:512] = b"\x55\xaa"
        for sector in (32, 34):
            struct.pack_into("<I", efi, sector * 512 + 8, 0x0FFFFFFF)
        ubuntu = self.images["ubuntu.img"]
        ubuntu[1024:2048] = superblock(0)
        ubuntu[32 * BLOCK:32 * BLOCK + 1024] = superblock(1)
        self.data = memoryview(self.images["userdata.img"])[5 * BLOCK:16 * BLOCK]
        struct.pack_into("<8sIIQ32sI", self.data, 0, b"SHNGDATA", 1, 64, PAGES, b"x" * 32, 1)
        struct.pack_into("<I", self.data, 60, zlib.crc32(self.data[:60]))
        self.data[BLOCK] = 1
        self.data[-1] = 0xCA
        self.seal_baseline()
        self.seal_images()

    def save(self, name, value):
        (self.backup / name).write_text(json.dumps(value), encoding="utf-8")

    def seal_baseline(self):
        files = {"primary.bin": self.images["first.img"][:6 * BLOCK],
                 "secondary.bin": self.images["last.img"][-5 * BLOCK:],
                 "store-meta.bin": self.data[:2 * BLOCK], "efi.img": self.images["efi.img"]}
        for name, data in files.items():
            (self.backup / name).write_bytes(data)
        self.before = dict(model="Radxa Dragon Q8B", lun=0, sector=BLOCK, blocks=TOTAL, boot=PRIVATE,
                           diskLayout=f"Disk identifier (GUID): {GUID}\n",
                           sha256={name: sha(data) for name, data in files.items()}, store_sha256=sha(self.data))
        self.save("before.json", self.before)

    def seal_images(self):
        records = []
        for name, first, count in IMAGES:
            data = self.images[name]
            (self.backup / name).write_bytes(data)
            record = dict(name=name, first=first, count=count, sha256=sha(data))
            if name in ("ubuntu.img", "userdata.img"):
                record["chunks"] = [dict(lba=first + start, count=end - start, sha256=sha(data[start * BLOCK:end * BLOCK]))
                                    for start, end in ((0, 7), (7, 13), (13, count))]
            records.append(record)
        self.disk = dict(lun=0, block_size=BLOCK, total_blocks=TOTAL,
                         sha256=sha(b"".join(self.images.values())), images=records)
        self.save("lun0.json", self.disk)

    def run_cli(self, success, directory=None):
        output = io.StringIO()
        with redirect_stdout(output), redirect_stderr(output):
            code = rollback.main(["--backup", str(directory or self.backup)])
        text = output.getvalue()
        self.assertNotIn(PRIVATE, text)
        self.assertNotIn(str(GUID), text)
        self.assertEqual(code, 0 if success else 1, text)
        self.assertEqual("PASS" in text, success, text)
        return text

    def test_cli_is_read_only_and_reports_both_independent_digests(self):
        def contents():
            return {p.name: (p.stat().st_mtime_ns, p.read_bytes()) for p in self.backup.iterdir()}

        before = contents()
        output = self.run_cli(True)
        self.assertIn(self.disk["sha256"], output)
        self.assertIn(self.before["store_sha256"], output)
        self.assertEqual(contents(), before)
        for record in self.disk["images"]:
            record.pop("chunks", None)
        self.save("lun0.json", self.disk)
        self.run_cli(True)

    def test_fixed_geometry_and_strict_types(self):
        for name, document, record, key, value in (
                ("before.json", self.before, self.before, "sector", 512),
                ("before.json", self.before, self.before, "lun", False),
                ("before.json", self.before, self.before, "blocks", TOTAL - 1),
                ("before.json", self.before, self.before, "model", PRIVATE),
                ("lun0.json", self.disk, self.disk, "lun", 1),
                ("lun0.json", self.disk, self.disk, "block_size", 4096.0),
                ("lun0.json", self.disk, self.disk, "total_blocks", TOTAL + 1),
                ("lun0.json", self.disk, self.disk, "images", self.disk["images"][:-1]),
                ("lun0.json", self.disk, self.disk, "images", self.disk["images"][::-1]),
                ("lun0.json", self.disk, self.disk["images"][0], "name", "../" + PRIVATE),
                ("lun0.json", self.disk, self.disk["images"][0], "first", False),
                ("lun0.json", self.disk, self.disk["images"][2], "count", 63)):
            with self.subTest(name=name, key=key), patch.dict(record, {key: value}):
                self.save(name, document)
                self.run_cli(False)
            self.save(name, document)

    def test_json_errors_and_private_strings_are_redacted(self):
        for raw in (b"{", b"\xff", b"[]", b'{"lun":0,"lun":0}', b'{"images":null}',
                    ('{"' + PRIVATE + '": 1, "' + PRIVATE + '": 2}').encode()):
            (self.backup / "lun0.json").write_bytes(raw)
            self.run_cli(False)

    def test_absolute_chunk_ranges_and_digests(self):
        image = self.disk["images"][3]
        chunks = image["chunks"]
        for record, key, value in (
                (image, "chunks", []), (image, "chunks", None), (image, "chunks", chunks[:-1]),
                (image, "chunks", chunks[::-1]), (chunks[0], "lba", 0), (chunks[1], "lba", 112),
                (chunks[0], "count", -1), (chunks[0], "count", 0), (chunks[1], "count", True),
                (chunks[2], "count", 12), (chunks[2], "sha256", "a" * 64),
                (image, "sha256", "0" * 64), (self.disk, "sha256", "f" * 64),
                (self.disk, "sha256", PRIVATE), (self.disk, "sha256", None)):
            with self.subTest(key=key), patch.dict(record, {key: value}):
                self.save("lun0.json", self.disk)
                self.run_cli(False)

    def test_changed_payload_even_when_resealed(self):
        self.images["userdata.img"][-1] = 1
        self.seal_images()
        self.run_cli(True)
        self.data[-1] ^= 0x80
        self.seal_images()
        self.assertIn("SHNGDATA 全区", self.run_cli(False))
        self.data[BLOCK] ^= 2
        self.seal_images()
        self.assertIn("store-meta.bin", self.run_cli(False))
        self.data[60] ^= 1
        self.seal_baseline()
        self.seal_images()
        self.assertIn("CRC32", self.run_cli(False))

    def test_cross_check_baseline_and_subregions(self):
        for name, offset in (("first.img", 0), ("last.img", -1), ("efi.img", -1)):
            with self.subTest(name=name):
                self.images[name][offset] ^= 1
                self.seal_images()
                self.run_cli(False)
                self.images[name][offset] ^= 1
        self.seal_images()
        for name in self.before["sha256"]:
            with self.subTest(name=name), patch.dict(self.before["sha256"], {name: "f" * 64}):
                self.save("before.json", self.before)
                self.run_cli(False)

    def test_gpt_either_crc_and_protective_mbr(self):
        for name, offset, error in (("first.img", 510, "MBR"), ("first.img", BLOCK + 16, "头 CRC"),
                                    ("first.img", 2 * BLOCK, "条目 CRC"), ("last.img", -BLOCK + 16, "头 CRC"),
                                    ("last.img", -5 * BLOCK + 48, "条目 CRC")):
            with self.subTest(name=name, offset=offset):
                self.images[name][offset] ^= 1
                self.seal_baseline()
                self.seal_images()
                self.assertIn(error, self.run_cli(False))
                self.images[name][offset] ^= 1

    def test_gpt_recomputed_crcs_and_changed_layout(self):
        with patch.dict(self.before, diskLayout=f"Disk identifier (GUID): {UUID(int=5)}\n"):
            self.save("before.json", self.before)
            self.assertIn("GUID", self.run_cli(False))
        for offset in (0, 128 + 32, 256 + 40, 128 + 56, 384):
            with self.subTest(offset=offset):
                entries = self.entries.copy()
                entries[offset] ^= 1
                self.images["first.img"][:6 * BLOCK] = gpt(entries)
                self.images["last.img"][-5 * BLOCK:] = gpt(entries, True)
                self.seal_baseline()
                self.seal_images()
                self.assertIn("GPT", self.run_cli(False))
        self.images["first.img"][:6 * BLOCK] = gpt(self.entries)
        self.entries[16] ^= 0x10
        self.images["last.img"][-5 * BLOCK:] = gpt(self.entries, True)
        self.seal_baseline()
        self.seal_images()
        self.assertIn("主备 GPT", self.run_cli(False))

    def test_fat32_and_ext4_structure_survive_manifest_resealing(self):
        self.assertEqual(rollback.crc32c(b"123456789"), 0x1CF96D7C)
        for name, offset, message in (
                ("efi.img", 11, "FAT32"), ("efi.img", 13, "FAT32"), ("efi.img", 32, "FAT32"),
                ("efi.img", 44, "FAT32"), ("efi.img", 82, "FAT32"), ("efi.img", 510, "FAT32"),
                ("ubuntu.img", 1024 + 4, "容量"), ("ubuntu.img", 1024 + 0x150, "容量"),
                ("ubuntu.img", 1024 + 0x38, "超级块"), ("ubuntu.img", 1024 + 0x3A, "卸载"),
                ("ubuntu.img", 1024 + 0x3FC, "CRC32C"), ("ubuntu.img", 32 * BLOCK + 0x68, "UUID")):
            with self.subTest(name=name, offset=offset):
                self.images[name][offset] ^= 1
                self.seal_baseline()
                self.seal_images()
                self.assertIn(message, self.run_cli(False))
                self.images[name][offset] ^= 1

    def test_small_fat32_total_sector_fields_are_exclusive(self):
        efi = self.images["efi.img"]
        struct.pack_into("<H", efi, 19, len(efi) // 512)
        self.seal_baseline()
        self.seal_images()
        self.assertIn("FAT32", self.run_cli(False))
        struct.pack_into("<I", efi, 32, 0)
        self.seal_baseline()
        self.seal_images()
        self.run_cli(True)

    def test_ext4_recovery_and_sparse_super2(self):
        ubuntu = self.images["ubuntu.img"]
        for incompatible, message in ((0xC4, "日志恢复"), (0x80, "身份")):
            data = superblock(0)
            struct.pack_into("<I", data, 0x60, incompatible)
            struct.pack_into("<I", data, 0x3FC, rollback.crc32c(data[:0x3FC]))
            ubuntu[1024:2048] = data
            self.seal_images()
            self.assertIn(message, self.run_cli(False))
        data = superblock(0)
        struct.pack_into("<I", data, 0x5C, 0x204)
        struct.pack_into("<I", data, 0x20, 16)
        struct.pack_into("<II", data, 0x24C, 1, 3)
        struct.pack_into("<I", data, 0x3FC, rollback.crc32c(data[:0x3FC]))
        ubuntu[1024:2048] = data
        for group in (1, 3):
            start = group * 16 * BLOCK
            copy = data.copy()
            struct.pack_into("<H", copy, 0x5A, group)
            struct.pack_into("<I", copy, 0x3FC, rollback.crc32c(copy[:0x3FC]))
            ubuntu[start:start + 1024] = copy
        self.seal_images()
        self.run_cli(True)
        ubuntu[48 * BLOCK + 0x3FC] ^= 1
        self.seal_images()
        self.assertIn("CRC32C", self.run_cli(False))

    def test_links_special_files_and_bad_sizes(self):
        link = self.root / "linked"
        link.symlink_to("backup")
        self.run_cli(False, link)
        parent = self.root / "parent"
        parent.symlink_to(".")
        self.run_cli(False, parent / "backup")
        for name in ("before.json", "lun0.json", "primary.bin", "store-meta.bin", *self.images):
            with self.subTest(name=name):
                path = self.backup / name
                saved = path.rename(self.backup / "regular")
                path.symlink_to(saved.name)
                self.run_cli(False)
                path.unlink()
                saved.rename(path)
        target = self.backup / "last.img"
        target.unlink()
        self.run_cli(False)
        os.mkfifo(target)
        self.run_cli(False)
        target.unlink()
        for difference in (-1, 1):
            target.write_bytes(bytes(len(self.images["last.img"]) + difference))
            self.assertIn("长度", self.run_cli(False))

    def test_short_read_and_replacement_during_hashing(self):
        pread = os.pread

        def short(fd, size, offset):
            data = pread(fd, size, offset)
            return data[:-1] if size == rollback.BUFFER else data

        with patch.object(os, "pread", side_effect=short):
            self.assertIn("短读", self.run_cli(False))
        original = rollback.hash_images

        def replace(*args):
            result = original(*args)
            path = self.backup / "first.img"
            path.rename(self.backup / "original")
            path.write_bytes(self.images["first.img"])
            return result

        with patch.object(rollback, "hash_images", side_effect=replace):
            self.assertIn("变化", self.run_cli(False))


if __name__ == "__main__":
    unittest.main()
