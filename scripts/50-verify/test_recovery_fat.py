"""仅用普通文件核验 Q8B 安装介质的 GPT、FAT32 和单遍发布。"""
import hashlib
import io
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
from uuid import UUID
import zlib

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import recovery_fat as fat  # noqa: E402


MIB = 1 << 20
GIB = 1 << 30
EFI = "EFI/BOOT/BOOTAA64.EFI"
INDEX = "Q8B/SYSTEM.IDX"


class RecoveryFat(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.disk = self.root / "recovery.img"

    def read(self, offset, size):
        with self.disk.open("rb") as image:
            image.seek(offset)
            return image.read(size)

    def test_gpt_boot_fsinfo_and_fat_copies(self):
        result = fat.write_image(self.disk, {"Q8B/BOOT.IMG": b"A" * 4097, "EMPTY": b""},
                                 minimum_bytes=514 * MIB + 1)
        size = self.disk.stat().st_size
        self.assertEqual((size, result["bytes"], result["esp_offset"], result["esp_bytes"]),
                         (515 * MIB, size, MIB, 513 * MIB))
        last = size // 512 - 1
        mbr = self.read(0, 512)
        self.assertEqual(mbr[510:], b"\x55\xaa")
        self.assertEqual(struct.unpack_from("<B3xII", mbr, 450), (0xee, 1, last))
        entries = self.read(1024, 128 * 128)
        self.assertEqual(UUID(bytes_le=entries[:16]), UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b"))
        self.assertEqual(struct.unpack_from("<QQQ", entries, 32), (2048, last - 2048, 0))
        self.assertFalse(any(entries[128:]))
        for here, other, table in ((1, last, 2), (last, 1, last - 32)):
            header = self.read(here * 512, 512)
            self.assertEqual(struct.unpack_from("<8sII", header), (b"EFI PART", 0x10000, 92))
            crc = zlib.crc32(header[:16] + bytes(4) + header[20:92])
            self.assertEqual(struct.unpack_from("<IIQQ", header, 16), (crc, 0, here, other))
            self.assertEqual(struct.unpack_from("<QIII", header, 72), (table, 128, 128, zlib.crc32(entries)))
            self.assertEqual(self.read(table * 512, len(entries)), entries)

        boot = self.read(MIB, 1536)
        self.assertEqual(boot, self.read(MIB + 6 * 512, 1536))
        for end in (512, 1024, 1536):
            self.assertEqual(boot[end - 2:end], b"\x55\xaa")
        self.assertEqual(struct.unpack_from("<HBHB", boot, 11), (512, 8, 32, 2))
        self.assertEqual(struct.unpack_from("<II", boot, 28), (2048, 513 * 2048))
        self.assertEqual(struct.unpack_from("<IHH", boot, 44), (2, 1, 6))
        self.assertEqual(boot[82:90], b"FAT32   ")
        fat_bytes = struct.unpack_from("<I", boot, 36)[0] * 512
        start = MIB + 32 * 512
        data = start + 2 * fat_bytes
        clusters = (size - MIB - data) // 4096
        self.assertEqual(data % 4096, 0)
        self.assertGreaterEqual(clusters, 65525)
        self.assertGreaterEqual(fat_bytes // 4, clusters + 2)
        self.assertEqual(struct.unpack_from("<I", boot, 512)[0], 0x41615252)
        self.assertEqual(struct.unpack_from("<III", boot, 512 + 484), (0x61417272, clusters - 4, 6))
        table = self.read(start, fat_bytes)
        self.assertEqual(table, self.read(start + fat_bytes, fat_bytes))
        eoc = 0x0fffffff
        self.assertEqual(struct.unpack_from("<7I", table), (0x0ffffff8, eoc, eoc, eoc, 5, eoc, 0))
        self.assertEqual(result["offsets"]["Q8B/BOOT.IMG"], data + 2 * 4096)
        self.assertEqual(struct.unpack_from("<HI", self.read(data + 64, 32), 26), (0, 0))
        directory = self.read(data + 4096, 96)
        self.assertEqual(struct.unpack_from("<H", directory, 26)[0], 3)
        self.assertEqual(struct.unpack_from("<H", directory, 58)[0], 0)
        self.assertEqual(struct.unpack_from("<HI", directory, 90), (4, 4097))

    def test_production_geometry_without_writing_payload(self):
        def unused():
            self.fail("Layout planning consumed a stream")

        files = {f"Q8B/SYSTEM{i:02X}.BIN": fat.StreamFile(GIB if i < 16 else 423624704, unused)
                 for i in range(17)}
        files[INDEX] = fat.StreamFile(2099 * 32, unused)
        files["Q8B/BOOT.IMG"] = fat.StreamFile(512 * MIB, unused)
        directories = fat._directories(files)
        sizes, _ = fat._sources(files, None)
        first, counts, used = fat._allocate(directories, sizes)
        volume = fat._Volume.plan(used, 0)
        self.assertGreater(volume.size, 16 * GIB + 423624704 + 512 * MIB)
        self.assertLess(volume.size, 17 * GIB)
        self.assertGreaterEqual(volume.fat_blocks * 1024, volume.clusters + 2)
        self.assertLessEqual(volume.offset(used + 2), volume.size - MIB)
        self.assertEqual(volume.offset(first["Q8B/SYSTEM10.BIN"]) - volume.offset(first["Q8B/SYSTEM00.BIN"]),
                         16 * GIB)
        directory = fat._directory("Q8B", directories["Q8B"], first, sizes)
        last = directory[18 * 32:19 * 32]
        high, low, size = struct.unpack_from("<H4xHI", last, 20)
        self.assertEqual((high << 16 | low, size), (first["Q8B/SYSTEM10.BIN"], 423624704))
        # 大段跨越 64 KiB FAT 批次，边界处必须继续到下一簇。
        table = b"".join(fat._fat(first, {"Q8B/SYSTEM00.BIN": counts["Q8B/SYSTEM00.BIN"]}))
        self.assertEqual(struct.unpack_from("<I", table, 8 + 16383 * 4)[0], first["Q8B/SYSTEM00.BIN"] + 16384)
        self.assertEqual(struct.unpack_from("<I", table, len(table) - 4)[0], 0x0fffffff)

    def test_streams_are_exhausted_in_order_before_index(self):
        self.disk.write_bytes(b"previous")
        calls = []
        digests = bytearray()
        chunk = b"S" * (8 * MIB)

        def segment(number):
            self.assertEqual(calls, list(range(number)))
            self.assertEqual(self.disk.read_bytes(), b"previous")
            if number == 0:
                digests.extend(hashlib.sha256(chunk).digest())
                yield chunk
            tail = bytes([number]) * (4097 + number)
            digests.extend(hashlib.sha256(tail).digest())
            yield tail[:17]
            yield tail[17:]
            calls.append(number)

        def index():
            self.assertEqual(calls, list(range(17)))
            yield bytes(digests)
            calls.append("index")

        files = {f"Q8B/SYSTEM{i:02X}.BIN": fat.StreamFile(
            (len(chunk) if i == 0 else 0) + 4097 + i, lambda i=i: segment(i)) for i in range(17)}
        files[INDEX] = fat.StreamFile(18 * 32, index)
        files["Q8B/MEDIA.BIN"] = b"last"
        result = fat.write_image(self.disk, files)
        self.assertEqual(result["esp_bytes"], 512 * MIB)
        self.assertEqual(calls, [*range(17), "index"])
        offsets = result["offsets"]
        self.assertEqual(list(offsets), list(files))
        self.assertEqual(list(offsets.values()), sorted(offsets.values()))
        for offset in offsets.values():
            self.assertEqual(offset % 4096, 0)
        self.assertEqual(self.read(offsets["Q8B/SYSTEM00.BIN"], len(chunk)), chunk)
        self.assertEqual(self.read(offsets["Q8B/SYSTEM10.BIN"], 4113), bytes([16]) * 4113)
        self.assertEqual(self.read(offsets[INDEX], len(digests)), digests)
        self.assertEqual(self.read(offsets["Q8B/MEDIA.BIN"], 4), b"last")

    def test_sparse_chunks_preserve_absolute_offsets_and_boundaries(self):
        holes = []
        original_open = Path.open

        class RecordSeeks(io.BufferedRandom):
            def seek(self, offset, whence=os.SEEK_SET):
                if whence == os.SEEK_CUR and offset >= MIB:
                    holes.append((self.tell(), offset))
                return super().seek(offset, whence)

        def record_open(path, mode):
            if mode == "x+b":
                return RecordSeeks(io.FileIO(path, mode))
            return original_open(path, mode)

        source = self.root / "blank"
        with source.open("wb") as stream:
            stream.truncate(8 * MIB)
        parts = (b"head", bytes(MIB + 17), b"tail", bytes(MIB) + b"!")
        files = {"Q8B/BOOT.IMG": source,
                 "Q8B/SYSTEM00.BIN": fat.StreamFile(sum(map(len, parts)), lambda: iter(parts)),
                 INDEX: b"index", "ZERO": bytes(MIB)}
        with patch.object(Path, "open", record_open):
            offsets = fat.write_image(self.disk, files)["offsets"]
        boot = offsets["Q8B/BOOT.IMG"]
        system = offsets["Q8B/SYSTEM00.BIN"]
        self.assertEqual(holes, [(boot, 8 * MIB), (system + 4, MIB + 17), (offsets["ZERO"], MIB)])
        self.assertEqual(system, boot + 8 * MIB)
        self.assertEqual(self.read(boot + 8 * MIB - 4, 8), b"\0" * 4 + b"head")
        self.assertEqual(self.read(system, sum(map(len, parts))), b"".join(parts))
        self.assertEqual(self.read(offsets["ZERO"] + MIB - 4, 4), bytes(4))
        # 模拟 QEMU 夹具按 offsets 定点修改空洞中的字节，后面的索引仍能原位读取。
        with self.disk.open("r+b") as image:
            image.seek(system + 4096)
            image.write(b"X")
        self.assertEqual(self.read(system + 4095, 3), b"\0X\0")
        self.assertEqual(self.read(offsets[INDEX], 5), b"index")

    @unittest.skipUnless(shutil.which("mdir") and shutil.which("mcopy"), "mtools")
    def test_mtools_reads_nested_directories_and_contiguous_files(self):
        source = self.root / "boot.efi"
        source.write_bytes(b"EFI" * 4000)
        files = {EFI: source, "Q8B/MEDIA.BIN": b"metadata", "Q8B/BOOT.IMG": bytes(range(256)) * 55,
                 "Q8B/SYSTEM0A.BIN": fat.StreamFile(6, lambda: [b"sys", b"tem"]), INDEX: b"I" * 67168}
        files.update({f"Q8B/F{i:03d}": b"" for i in range(128)})
        files["Q8B/SYSTEM10.BIN"] = b"tail"
        offsets = fat.write_image(self.disk, files)["offsets"]
        device = f"{self.disk}@@1048576"
        listing = subprocess.check_output(["mdir", "-b", "-i", device, "::/Q8B/"], text=True)
        self.assertIn("SYSTEM10.BIN", listing)
        expected = {EFI: source.read_bytes(), "Q8B/SYSTEM0A.BIN": b"system"}
        for name in (EFI, "Q8B/MEDIA.BIN", "Q8B/BOOT.IMG", INDEX, "Q8B/SYSTEM0A.BIN", "Q8B/F111", "Q8B/SYSTEM10.BIN"):
            with self.subTest(name=name):
                data = expected.get(name, files[name])
                copied = subprocess.check_output(["mcopy", "-i", device, f"::/{name}", "-"])
                self.assertEqual(copied, data)
                self.assertEqual(self.read(offsets[name], len(data)), data)

    def test_invalid_names_collisions_and_limits_precede_streams(self):
        lazy = fat.StreamFile(1, lambda: self.fail("Stream opened before validation"))
        for name in ("", "/ROOT", "A/", "A//B", "A/../B", "./A", "A\\B", "lower", "A.", ".A",
                     "A.B.C", "TOOLONG00", "A.LONG", "É", "A B", "A*B", "A\0", "Q8B"):
            with self.subTest(name=name), self.assertRaises(ValueError):
                fat.write_image(self.disk, {INDEX: lazy, name: b""})
        for size in (-1, True, 0.5, GIB + 1):
            with self.subTest(size=size), self.assertRaises(ValueError):
                fat.write_image(self.disk, {EFI: lazy, INDEX: fat.StreamFile(size, lambda: ())})
        for limit in (-1, False, 1 << 42):
            with self.subTest(limit=limit), self.assertRaises(ValueError):
                fat.write_image(self.disk, {EFI: lazy}, minimum_bytes=limit)
        self.assertEqual(list(self.root.iterdir()), [])

    def test_rejects_devices_links_and_input_aliases(self):
        source = self.root / "source"
        source.write_bytes(b"input")
        os.link(source, self.disk)
        for path in (self.root, self.disk, source):
            with self.subTest(path=path), self.assertRaises(ValueError):
                fat.write_image(path, {EFI: source})
        for mode in (stat.S_IFBLK, stat.S_IFCHR, stat.S_IFIFO):
            with patch.object(Path, "lstat", return_value=os.stat_result((mode,) + (0,) * 9)):
                with self.assertRaises(ValueError):
                    fat.write_image(self.disk, {EFI: b"efi"})
        self.assertEqual(source.read_bytes(), b"input")
        self.assertTrue(self.disk.samefile(source))

    @unittest.skipIf(os.name == "nt", "Symbolic link creation requires Windows privileges")
    def test_dangling_link_and_mid_stream_output_swap(self):
        target = self.root / "target"
        self.disk.symlink_to(target.name)
        with self.assertRaises(ValueError):
            fat.write_image(self.disk, {EFI: b"efi"})
        self.assertTrue(self.disk.is_symlink())
        self.disk.unlink()
        target.write_bytes(b"original")

        def swap():
            self.disk.symlink_to(target.name)
            yield b"efi"

        with self.assertRaises(ValueError):
            fat.write_image(self.disk, {EFI: fat.StreamFile(3, swap)})
        self.assertTrue(self.disk.is_symlink())
        self.assertEqual(target.read_bytes(), b"original")

    def test_input_changed_after_copy(self):
        source = self.root / "source"
        source.write_bytes(b"input")

        def change():
            source.write_bytes(b"changed")
            yield b"I"

        with self.assertRaisesRegex(ValueError, "input changed"):
            fat.write_image(self.disk, {EFI: source, INDEX: fat.StreamFile(1, change)})
        self.assertEqual(list(self.root.iterdir()), [source])

    def test_stream_length_type_and_final_validation_failures_are_atomic(self):
        self.disk.write_bytes(b"previous")

        def late_failure():
            yield b"ok"
            raise RuntimeError("late validation")

        for producer, error in ((lambda: [b"x"], ValueError), (lambda: [b"ok", b"x"], ValueError),
                                (lambda: ["ok"], ValueError), (late_failure, RuntimeError)):
            with self.subTest(producer=producer), self.assertRaises(error):
                fat.write_image(self.disk, {EFI: fat.StreamFile(2, producer), INDEX: b"unused"})
            self.assertEqual(self.disk.read_bytes(), b"previous")
            self.assertEqual(list(self.root.iterdir()), [self.disk])

    def test_corruption_after_flush_prevents_publication(self):
        payload = b"P" * (256 << 10)
        result = fat.write_image(self.disk, {EFI: payload})
        self.disk.write_bytes(b"previous")
        first = result["offsets"][EFI]
        for offset in (512, result["bytes"] - 512, MIB + 6 * 512, MIB + 32 * 512,
                       first - 4096, first, first + len(payload) - 1):
            def corrupt(fd):
                os.lseek(fd, offset, os.SEEK_SET)
                os.write(fd, b"!")

            with self.subTest(offset=offset), patch.object(os, "fsync", corrupt):
                with self.assertRaisesRegex(OSError, "readback"):
                    fat.write_image(self.disk, {EFI: payload})
            self.assertEqual(self.disk.read_bytes(), b"previous")
            self.assertEqual(list(self.root.iterdir()), [self.disk])

    def test_short_write_flush_and_rename_failures_are_atomic(self):
        class ShortWriter(io.BufferedRandom):
            def write(self, data):
                return super().write(data[:-1])

        def short_open(path, mode):
            return ShortWriter(io.FileIO(path, mode))

        self.disk.write_bytes(b"previous")
        for fault in (patch.object(Path, "open", short_open), patch.object(os, "fsync", side_effect=OSError),
                      patch.object(os, "replace", side_effect=OSError)):
            with self.subTest(fault=fault), fault, self.assertRaises(OSError):
                fat.write_image(self.disk, {EFI: b"efi"})
            self.assertEqual(self.disk.read_bytes(), b"previous")
            self.assertEqual(list(self.root.iterdir()), [self.disk])


if __name__ == "__main__":
    unittest.main()
