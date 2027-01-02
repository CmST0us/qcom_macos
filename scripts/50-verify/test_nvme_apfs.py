"""Per-disk APFS images. QCOM_MACOS_TEST_NATIVE_APFS=1 also exercises private macOS disk images."""
from contextlib import ExitStack, redirect_stdout
import hashlib
import io
import os
from pathlib import Path
from struct import pack_into, unpack_from
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

with patch.object(sys, "path", [str(Path(__file__).resolve().parent), *sys.path]):
    import test_apfs_partition as partition
    from test_ufs_sparse_installer import apfs_image

apfs, builder, BLOCK = partition.apfs, partition.builder, partition.BLOCK
DESC, DATA = partition.objects.DESC, partition.objects.DATA
MAP = DESC + 7
SIZE = (1 << 20) + BLOCK
BLOCKS = SIZE // BLOCK
DATA_1TB = 982_023_929_856
DATA_4TB = 3_982_605_942_784


def wrapped_image(tail):
    """Map in the final descriptor slot, spaceman at data slots 7 and 0."""
    raw = partition.fixture()
    raw.extend(bytes(SIZE - len(raw)))
    pages = partition.objects.fixture(index=7)
    mapping = pages[MAP]
    reaper, spaceman, tree = (pages[DATA + i] for i in (7, 0, 1))
    pack_into("<Q", mapping, 40 + 32, DATA + 6)
    pack_into("<I", mapping, 80 + 8, 2 * BLOCK)
    pack_into("<Q", mapping, 80 + 32, DATA + 7)
    spaceman[:8] = partition.objects.fletcher64(spaceman[8:] + tail)
    raw[DESC * BLOCK:(DESC + 8) * BLOCK] = bytes(8 * BLOCK)
    raw[DATA * BLOCK:(DATA + 8) * BLOCK] = bytes(8 * BLOCK)
    # Block zero need not carry indices. The current NXSB owns the ring state.
    pages[0][128:152] = bytes(24)
    pack_into("<6I", pages[DESC], 128, 1, 2, 7, 2, 6, 4)
    for addr in (0, DESC):
        pack_into("<Q", pages[addr], 40, BLOCKS)
    for addr, page in ((0, pages[0]), (DESC, pages[DESC]), (MAP, mapping),
                       (DATA + 6, reaper), (DATA + 1, tree)):
        page[:8] = partition.objects.fletcher64(page[8:])
        raw[addr * BLOCK:(addr + 1) * BLOCK] = page
    raw[(DATA + 7) * BLOCK:(DATA + 8) * BLOCK] = spaceman
    raw[DATA * BLOCK:(DATA + 1) * BLOCK] = tail
    return raw


class PerDiskTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.work = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.raw = self.work / "partition.raw"
        self.image = self.work / "data.simg"
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", partition.template_digest()))

    def pack(self, raw):
        self.raw.write_bytes(raw)
        self.image.unlink(missing_ok=True)
        builder.pack_image(self.raw, self.image, BLOCKS)

    def test_both_rings_wrap_and_zero_continuation_is_raw(self):
        for tail in (apfs.ZERO, b"x" * BLOCK):
            raw = wrapped_image(tail)
            self.pack(raw)
            runs = apfs.validate_image(self.image, BLOCKS)
            self.assertTrue(any(first <= DATA < first + count for first, count, _ in runs))
            self.raw.write_bytes(b"stale" * BLOCK)
            builder._restore(self.image, self.raw, SIZE)
            self.assertEqual(self.raw.read_bytes(), raw)

    def test_corrupt_continuation_or_sparse_hole_with_correct_sparse_crc(self):
        raw = wrapped_image(apfs.ZERO)
        with patch.object(apfs, "checkpoint_data", return_value=()):
            self.pack(raw)
        with self.assertRaisesRegex(ValueError, "sparse hole"):
            apfs.validate_image(self.image, BLOCKS)
        raw[(DATA + 1) * BLOCK - 1] ^= 1
        self.pack(raw)
        with self.assertRaisesRegex(ValueError, "object checksum"):
            apfs.validate_image(self.image, BLOCKS)

    def test_rechecksummed_invalid_mappings_and_ring_coverage(self):
        for addr, offset, fmt, value in (
                (MAP, 36, "<I", 0), (MAP, 36, "<I", 102), (MAP, 36, "<I", 2),
                (MAP, 88, "<I", 0), (MAP, 88, "<I", BLOCK + 1), (MAP, 88, "<I", 5 * BLOCK),
                (MAP, 48, "<I", 2 * BLOCK), (MAP, 104, "<Q", 1025),
                (MAP, 112, "<q", DATA + 8), (MAP, 152, "<q", DATA),
                (DESC, 132, "<I", 1), (DESC, 144, "<I", 8), (DESC, 148, "<I", 9)):
            with self.subTest(address=addr, offset=offset, value=value):
                raw = wrapped_image(b"x" * BLOCK)
                partition.change(raw, addr, offset, fmt, value)
                with self.assertRaises(ValueError):
                    self.pack(raw)
                    apfs.validate_image(self.image, BLOCKS)

    def test_size_checked_before_worker_or_output(self):
        with patch.object(builder, "_check_inputs") as check:
            for size in (False, -BLOCK, 0, BLOCK, SIZE + 512, float(SIZE), (1 << 32) * BLOCK):
                with self.subTest(size=size), self.assertRaisesRegex(ValueError, "data-bytes"):
                    builder.build(self.image, size)
            check.assert_not_called()
        self.assertFalse(self.image.exists())
        self.assertEqual(builder._data_blocks(None), partition.FULL.data_pages)
        self.assertEqual(builder._data_blocks(apfs.MAX_BLOCKS * BLOCK), apfs.MAX_BLOCKS)

    def test_last_raw_block_on_512_and_4kn_media(self):
        blocks = builder._data_blocks(DATA_4TB)
        self.image.write_bytes(apfs_image(blocks))
        runs = apfs.validate_image(self.image, blocks)
        self.assertEqual(runs[-1][:2], (blocks - 1, 1))
        builder._restore(self.image, self.raw, DATA_4TB)
        with self.raw.open("rb") as disk, self.image.open("rb") as sparse:
            for sector in (512, 4096):
                sectors = DATA_4TB // sector
                scale = BLOCK // sector
                for first, count, offset in runs:
                    lba, length = first * scale, count * scale
                    self.assertLessEqual(lba + length, sectors)
                    disk.seek(lba * sector)
                    sparse.seek(offset)
                    self.assertEqual(disk.read(length * sector), sparse.read(count * BLOCK))
                self.assertEqual(lba + length, sectors)
                self.assertEqual(lba > 0xffffffff, sector == 512)

    def test_cli_forwards_only_geometry_and_refuses_uuid_reuse_even_on_race(self):
        self.pack(wrapped_image(apfs.ZERO))
        output = self.work / "new.simg"
        requested = SIZE

        def emit(command, stdout, check):
            self.assertEqual(command[-3:], ["--data-bytes", str(requested), "--emit"])
            self.assertNotIn(str(output), command)
            self.assertTrue(check)
            stdout.write(self.image.read_bytes())

        args = ["build-apfs-data.py", "--output", str(output), "--data-bytes", str(SIZE)]
        def concurrent_publish(candidate, destination):
            destination.write_bytes(candidate.read_bytes())
            raise FileExistsError

        with patch.object(builder, "_check_inputs"), patch.object(os, "geteuid", return_value=501), \
                patch.object(subprocess, "run", side_effect=emit) as worker, patch.object(sys, "argv", args), \
                redirect_stdout(io.StringIO()) as log:
            builder.main()
            self.assertIn(f"{BLOCKS} blocks", log.getvalue())
            self.assertEqual(output.read_bytes(), self.image.read_bytes())
            with self.assertRaises(FileExistsError):
                builder.main()
            worker.assert_called_once()
            output.unlink()
            with patch.object(os, "link", side_effect=concurrent_publish), self.assertRaises(FileExistsError):
                builder.main()
            self.assertEqual(output.read_bytes(), self.image.read_bytes())
            output.unlink()
            requested += BLOCK
            with self.assertRaisesRegex(ValueError, "full Data partition"):
                builder.build(output, requested)
            self.assertFalse(output.exists())


@unittest.skipUnless(sys.platform == "darwin" and os.environ.get("QCOM_MACOS_TEST_NATIVE_APFS") == "1",
                     "opt in to macOS virtual disk tests")
class NativeImageTests(unittest.TestCase):
    def test_blank_native_images(self):
        self.assertNotEqual(os.geteuid(), 0)
        containers, volumes = set(), set()
        for size in (256 << 20, 256 << 20, DATA_1TB, DATA_4TB):
            with self.subTest(size=size), tempfile.TemporaryDirectory() as folder:
                raw = Path(folder).resolve() / "private.raw"
                image = raw.with_suffix(".simg")
                with raw.open("xb") as disk:
                    disk.truncate(size)
                with builder._attach(raw, data_bytes=size) as store:
                    subprocess.run(["newfs_apfs", "-b", str(BLOCK), "-i", "-v", "Data", store],
                                   check=True, timeout=180)
                blocks = size // BLOCK
                builder.pack_image(raw, image, blocks)
                with self.assertRaisesRegex(ValueError, "unconfigured"):
                    apfs.validate_image(image, blocks)
                # A pristine newfs volume has an empty file tree, without the OS template.
                with patch.object(apfs, "TEMPLATE_DIGEST", hashlib.sha256(b"").hexdigest()):
                    builder._restore(image, raw, size)
                self.assertEqual(raw.stat().st_size, size)
                with raw.open("rb") as disk:
                    def read(addr):
                        return os.pread(disk.fileno(), BLOCK, addr * BLOCK)

                    nx = read(0)
                    apfs.validate_superblock(nx, blocks)
                    xid, = unpack_from("<Q", nx, 16)
                    omap, = unpack_from("<Q", nx, 160)
                    (_, addr), = apfs._object_map(read, omap, xid).values()
                    volume = read(addr)[240:256]
                    self.assertNotIn(nx[72:88], containers)
                    self.assertNotIn(volume, volumes)
                    containers.add(nx[72:88])
                    volumes.add(volume)
                    if size == DATA_4TB:
                        self.check_spaceman_tail(read, nx, blocks)
                with builder._attach(raw, data_bytes=size, readonly=True) as store:
                    device = Path(os.devnull).with_name("r" + store)
                    subprocess.run(["fsck_apfs", "-n", str(device)], check=True, timeout=300)
                self.assertFalse(builder._images(raw))

    def check_spaceman_tail(self, read, nx, blocks):
        base, end = apfs.checkpoint_descriptors(nx, blocks)
        checkpoint, = (page for page in map(read, range(base, end)) if page[8:32] == nx[8:32])
        index, = unpack_from("<I", checkpoint, 136)
        mapping = read(base + index)
        entries, = unpack_from("<I", mapping, 36)
        records = [unpack_from("<4IQQq", mapping, 40 + 40 * i) for i in range(entries)]
        record, = (item for item in records if item[0] == apfs.SPACEMAN)
        self.assertGreaterEqual(record[2], 2 * BLOCK)
        pages = apfs.checkpoint_data(nx, checkpoint)
        tail = pages[pages.index(record[-1]) + 1]

        def damaged(addr):
            page = bytearray(read(addr))
            if addr == tail:
                page[-1] ^= 1
            return page

        with self.assertRaisesRegex(ValueError, "object checksum"):
            apfs._checkpoint(damaged, nx, blocks)


if __name__ == "__main__":
    unittest.main()
