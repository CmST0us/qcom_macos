"""Exercise the production sparse reader and installer against a simulated 4 KiB LUN."""
import hashlib
import importlib
import io
import json
import lzma
from pathlib import Path
from contextlib import redirect_stderr
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(ROOT / "scripts/lib"),
    str(ROOT / "scripts/30-storage"),
    str(ROOT / "scripts/40-deploy"),
]
import ufs_sparse as sparse  # noqa: E402
from ufs_layout import BLOCK, FULL, INIT_DATA, metadata_blocks, usable_pages  # noqa: E402

flash = importlib.import_module("install-ufs")
setup = importlib.import_module("os-install")
ZERO = bytes(BLOCK)
IDENTITY = "3a" * 32


class SparseTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.work = Path(tmp.name)
        dims = patch.multiple(sparse, FRAME=BLOCK * 4, CHUNK=BLOCK * 8)
        dims.start()
        self.addCleanup(dims.stop)
        self.content = ((b"A" * BLOCK + ZERO * 3) * 5) + b"B" * BLOCK
        self.sha = hashlib.sha256(self.content).hexdigest()
        self.source = self.work / "source.img"
        self.source.write_bytes(self.content)
        self.target = self.work / "compressed.xz"
        self.index = sparse.pack(self.source, self.target, self.sha, workers=2)

    def test_roundtrip_and_standard_android_fill(self):
        media = sparse.Media(self.target, self.index, len(self.content), self.sha)
        media.verify()
        self.assertEqual(self.index["zero_bytes"], len(ZERO) * 15)
        result = bytearray()
        for offset in range(0, len(self.content), sparse.CHUNK):
            tmp = self.work / f"piece-{offset}"
            media.extract(offset, min(sparse.CHUNK, len(self.content) - offset), tmp)
            result.extend(tmp.read_bytes())
        self.assertEqual(result, self.content)
        # Decode separately as a conventional Android sparse file. A DONT_CARE
        # run on a previously used drive could retain nonzero bytes.
        stream = io.BytesIO(lzma.decompress(self.target.read_bytes()))
        header = struct.unpack("<I4H4I", stream.read(28))
        self.assertEqual(header[:7], (0xED26FF3A, 1, 0, 28, 12, 4096, len(self.content) // BLOCK))
        raw = bytearray()
        for _ in range(header[7]):
            kind, _, blocks, size = struct.unpack("<HHII", stream.read(12))
            self.assertIn(kind, (0xCAC1, 0xCAC2))
            body = stream.read(size - 12)
            raw += body if kind == 0xCAC1 else body * (blocks * BLOCK // 4)
        self.assertFalse(stream.read())
        self.assertEqual(raw, self.content)
        self.assertEqual(zlib.crc32(raw), header[8])

    def test_invalid_index_oversize_and_damaged_payload(self):
        for key, value in (("bytes", BLOCK), ("frame_bytes", True), ("segments", []),
                           ("lengths", [0]), ("zero_bytes", 1), ("header_bytes", 9999)):
            with self.subTest(key=key), self.assertRaises(ValueError):
                sparse.Media(self.target, {**self.index, key: value}, len(self.content), self.sha)
        with self.assertRaises(ValueError):
            sparse.decode(lzma.compress(bytes(2 * BLOCK)), BLOCK)
        with self.assertRaises(ValueError):
            sparse.decode(lzma.compress(struct.pack("<HHII", 0xCAC3, 0, 1, 12)), BLOCK)
        media = sparse.Media(self.target, self.index, len(self.content), self.sha)
        original = self.target.read_bytes()
        for bad in (original + b"more", original[:-2], b"?" + original[1:]):
            self.target.write_bytes(bad)
            with self.assertRaises((ValueError, lzma.LZMAError)):
                media.verify()

    def test_rebuild_corrupt_cache_and_publish_only_verified_media(self):
        builder = importlib.import_module("pack-system")
        path = self.work / f"macos-system-{self.sha}.simg.xz"
        index = path.with_suffix(".json")
        self.target.rename(path)
        index.write_bytes(b"{")
        with patch.object(builder, "FULL", root_blocks=len(self.content) // BLOCK):
            builder.build(self.source, self.work, self.sha, 1)
            self.assertEqual(json.loads(index.read_bytes()), self.index)
            path.write_bytes(b"damaged")
            with patch.object(sparse.Media, "verify", side_effect=ValueError("test failure")):
                with self.assertRaisesRegex(ValueError, "test failure"):
                    builder.build(self.source, self.work, self.sha, 1)
            self.assertEqual(path.read_bytes(), b"damaged")
            builder.build(self.source, self.work, self.sha, 1)
            with patch.object(builder, "pack", side_effect=AssertionError("unexpected rebuild")):
                builder.build(self.source, self.work, self.sha, 1)

    def test_current_disk_segment_needs_no_media_and_mismatch_needs_a_file(self):
        media = sparse.Media(self.target, self.index, len(self.content), self.sha)
        path = self.work / "unpacked"
        self.target.rename(path)
        device = MemoryDevice()
        installer = flash.Installer(device, self.work, media)
        pieces = {("userdata-root.img", n * sparse.CHUNK): sha for n, sha in enumerate(self.index["segments"])}
        op = ("macos-system", "userdata-root.img", FULL.system_first, len(self.content) // BLOCK)
        with patch.object(flash, "CHUNK", sparse.CHUNK):
            with self.assertRaisesRegex(ValueError, "System differs"):
                installer.image(self.work, pieces, op)
            self.assertFalse(device.writes)
            path.rename(self.target)
            installer.image(self.work, pieces, op)
            self.assertEqual(len(device.writes), 3)
            self.assertEqual(device.get(op[2], op[3]), self.content)
            device.writes.clear()
            self.target.unlink()
            installer.image(self.work, pieces, op)
            self.assertFalse(device.writes)

    def test_mixed_reuse_and_repair_verify_the_entire_installed_image(self):
        media = sparse.Media(self.target, self.index, len(self.content), self.sha)
        device = MemoryDevice()
        device.write(FULL.system_first, self.source)
        device.writes.clear()
        middle = FULL.system_first + sparse.CHUNK // BLOCK
        device.blocks[middle] = ZERO
        installer = flash.Installer(device, self.work, media)
        pieces = {("userdata-root.img", n * sparse.CHUNK): sha for n, sha in enumerate(self.index["segments"])}
        op = ("macos-system", "userdata-root.img", FULL.system_first, len(self.content) // BLOCK)
        with patch.object(flash, "CHUNK", sparse.CHUNK):
            with self.assertRaisesRegex(ValueError, "System differs"):
                installer.image(self.work, pieces, op, verify_only=True)
            self.assertFalse(device.writes)
            installer.image(self.work, pieces, op)
            self.assertEqual(device.writes, [middle])
            self.assertEqual(device.get(op[2], op[3]), self.content)
            media.index["sha256"] = "0" * 64
            with self.assertRaisesRegex(ValueError, "Installed system digest"):
                installer.image(self.work, pieces, op, verify_only=True)
            self.assertEqual(device.writes, [middle])


class MemoryDevice:
    def __init__(self):
        self.blocks = {}
        self.writes = []

    def get(self, start, count):
        return b"".join(self.blocks.get(number, ZERO) for number in range(start, start + count))

    def read(self, start, count, dest):
        dest.write_bytes(self.get(start, count))

    def write(self, start, path):
        data = path.read_bytes()
        self.writes.append(start)
        for i in range(0, len(data), BLOCK):
            self.blocks[start + i // BLOCK] = data[i:i + BLOCK]


class InstallTests(unittest.TestCase):
    def test_portable_kit_rejects_aliased_output_and_omits_host_account_tooling(self):
        kit = importlib.import_module("build-install-kit")
        self.assertTrue(all("install-account" not in item and "template" not in item.lower()
                            and "make-macos-data-seed" not in item for item in kit.KIT_FILES))
        self.assertFalse(hasattr(kit, "add_home_template"))
        self.assertFalse(hasattr(kit, "template_source"))
        with tempfile.TemporaryDirectory() as folder:
            work = Path(folder)
            source = work / "release"
            source.mkdir()
            alias = work / "out"
            alias.symlink_to(source, target_is_directory=True)
            with self.assertRaisesRegex(ValueError, "separate installer"):
                kit.build(source, alias, pack=True)
            with patch.object(sys, "argv", ["build-install-kit.py", "--release", str(source),
                                            "--out", str(work / "kit"), "--os", "os.dmg"]), \
                    redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                kit.main()

    def test_missing_explicit_media_never_opens_the_device(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(flash, "run") as run, \
                patch.object(setup.os, "umask"), redirect_stderr(io.StringIO()) as errors:
            package = Path(folder)
            (package / "build-info.json").write_text(json.dumps({"sha256": {"userdata-root.img": IDENTITY}}))
            (package / "system-index.json").write_text("{}")
            result = setup.main(["--install", "--yes", "--release", folder, "--media", str(package / "missing")])
            self.assertEqual(result, 1)
            self.assertIn("--media", errors.getvalue())
            run.assert_not_called()

    def test_full_capacity_and_non_monotone_bitmap_boundary(self):
        self.assertEqual(FULL.data_bytes, 109_801_422_848)
        self.assertEqual(FULL.page_first + FULL.data_pages, FULL.log_first)
        self.assertEqual(FULL.metadata_blocks, 820)
        self.assertEqual(FULL.page_first % 4, 0)
        self.assertEqual(FULL.store_first, 4_430_080)
        for count in (3, 32768, 32770, 32771, 32772, FULL.log_first - FULL.store_first):
            pages = usable_pages(count)
            self.assertLessEqual(pages + metadata_blocks(pages), count)
            self.assertGreater(pages + 1 + metadata_blocks(pages + 1), count)

    def test_first_install_only_and_gpt_commit_order(self):
        fresh = list(FULL.programs(first_install=True))
        update = list(FULL.programs(first_install=False))
        self.assertEqual([s[0] for s in fresh[-2:]], ["BackupGPT", "PrimaryGPT"])
        self.assertEqual([s for s in fresh if s not in update], [("DataInit", "init-data-v2.bin", 4430080, 1)])
        self.assertEqual(flash.INIT_DATA, b"Q8BINIT2" + bytes(BLOCK - 8))
        self.assertTrue(all(start + count <= FULL.store_first or start >= FULL.log_first
                            for _, _, start, count in update))

    def test_store_metadata_checks_valid_bitmap_highest_page_and_corrupt_headers(self):
        header = bytearray(BLOCK)
        struct.pack_into("<8sIIQ32sI", header, 0, b"SHNGDATA", 1, 64, FULL.data_pages, bytes.fromhex(IDENTITY), 1)
        struct.pack_into("<I", header, 60, zlib.crc32(header[:60]))
        bits = bytearray((FULL.metadata_blocks - 1) * BLOCK)
        for index in (0, 1, FULL.data_pages - 1):
            bits[index // 8] |= 1 << (index % 8)
        meta = bytes(header) + bytes(bits)
        flash.check_store(meta, IDENTITY)
        self.assertEqual(int.from_bytes(meta[BLOCK:], "little"), 3 | (1 << (FULL.data_pages - 1)))
        with self.assertRaises(ValueError):
            flash.check_store(meta[:BLOCK] + bytes(len(meta) - BLOCK), IDENTITY)
        with self.assertRaises(ValueError):
            flash.check_store(meta[:-1] + b"\x01", IDENTITY)
        with self.assertRaises(ValueError):
            flash.check_store(meta, "0" * 64)
        with self.assertRaises(ValueError):
            flash.check_store(INIT_DATA + bytes(bits), IDENTITY)

    def test_no_mutation_for_dry_run_or_implicit_mode(self):
        with patch.object(flash, "run") as run, patch.dict(flash.os.environ, FLASH_CONFIRM="1"), \
                patch.object(flash.os, "umask"), redirect_stderr(io.StringIO()):
            self.assertEqual(flash.main(["--install", "--yes", "--dry-run"]), 0)
            self.assertFalse(run.call_args.kwargs["write"])
            with self.assertRaises(SystemExit):
                flash.main(["--yes"])
            self.assertEqual(run.call_count, 1)

    def test_on_device_account_only_cli_works_cross_platform_and_rejects_host_account_flags(self):
        for platform_name, loc_arg, expected_port in (
            ("linux", "2-1.4", "2-1.4"),
            ("darwin", "0x20120000", 0x20120000),
        ):
            with tempfile.TemporaryDirectory() as folder, patch.object(flash, "run") as run, \
                    patch.object(setup.os, "umask"), patch.object(setup.sys, "platform", platform_name):
                package = Path(folder)
                (package / "build-info.json").write_text(json.dumps({"sha256": {"userdata-root.img": IDENTITY}}))
                self.assertEqual(
                    setup.main(["--install", "--yes", "--location", loc_arg, "--release", folder]),
                    0,
                )
                run.assert_called_once_with(
                    package.resolve(),
                    install=True,
                    write=True,
                    location=expected_port,
                    media=None,
                )
                for legacy_args in (
                    ["--install", "--yes", "--blank-data", "--release", folder],
                    ["--install", "--yes", "--user", "admin", "--release", folder],
                    ["--install", "--yes", "--os", "os.dmg", "--release", folder],
                    ["--install", "--yes", "--base", "data.dbr", "--release", folder],
                ):
                    with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                        setup.main(legacy_args)


if __name__ == "__main__":
    unittest.main()
