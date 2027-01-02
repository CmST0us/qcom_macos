"""Exercise the production sparse reader and installer against a simulated 4 KiB LUN."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
import hashlib
import importlib
import io
import json
import lzma
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from uuid import uuid5
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(ROOT / "scripts/lib"),
    str(ROOT / "scripts/30-storage"),
    str(ROOT / "scripts/40-deploy"),
]
import apfs_partition as apfs  # noqa: E402
import test_apfs_partition as partition  # noqa: E402
import ufs_sparse as sparse  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import ALIGN, BLOCK, DATA_IMAGE, DISK_ID, NO_PATCH, Layout  # noqa: E402

flash = importlib.import_module("install-ufs")
setup = importlib.import_module("os-install")
ZERO = bytes(BLOCK)
SYSTEM_SHA = "3a" * 32


def superblock(blocks, xid=7):
    page = partition.fixture()[:BLOCK]
    partition.change(page, 0, 40, "<Q", blocks)
    partition.change(page, 0, 16, "<Q", xid)
    partition.change(page, 0, 96, "<Q", xid + 1)
    return bytes(page)


def apfs_image(blocks, *, fill_edges=True):
    content = partition.fixture()
    for addr in (0, partition.objects.DESC + 1):
        partition.change(content, addr, 40, "<Q", blocks)
    # Block zero shares a RAW extent with the next five pages. The final page
    # touches the log partition boundary. Fill the gaps with DONT_CARE records.
    if fill_edges:
        for n in range(1, 6):
            content[n * BLOCK:(n + 1) * BLOCK] = bytes([n]) * BLOCK
    with tempfile.TemporaryDirectory() as folder:
        raw = Path(folder) / "data.raw"
        packed = Path(folder) / DATA_IMAGE
        with raw.open("xb") as stream:
            stream.write(content)
            stream.truncate(blocks * BLOCK)
            if fill_edges:
                stream.seek((blocks - 1) * BLOCK)
                stream.write(b"T" * BLOCK)
        partition.builder.pack_image(raw, packed, blocks)
        return packed.read_bytes()


def system_image(blocks):
    root = bytearray(blocks * BLOCK)
    struct.pack_into("<8sIIQ", root, 0, b"SHNGROOT", 2, 1, len(root))
    root[-1] = 0xAB
    struct.pack_into("<32sQQII32s", root, 24, b"OS", BLOCK, len(root) - BLOCK, 512, 1,
                     hashlib.sha256(root[BLOCK:]).digest())
    root[BLOCK - 32:BLOCK] = hashlib.sha256(root[:BLOCK - 32]).digest()
    return bytes(root)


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
        with patch.object(builder, "ROOT_BLOCKS", len(self.content) // BLOCK):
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
        self.events = []

    def get(self, start, count):
        return b"".join(self.blocks.get(number, ZERO) for number in range(start, start + count))

    def read(self, start, count, dest):
        self.events.append(("read", start, count))
        dest.write_bytes(self.get(start, count))

    def write(self, start, path):
        data = path.read_bytes()
        self.writes.append(start)
        self.events.append(("write", start, len(data) // BLOCK))
        for i in range(0, len(data), BLOCK):
            self.blocks[start + i // BLOCK] = data[i:i + BLOCK]


class NativeDataTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        self.work = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.package = self.work / "package"
        self.package.mkdir()
        self.layout = layout = Layout(total=12_288, efi_blocks=512, root_blocks=256, log_blocks=8192)
        self.first = layout.store_first
        self.end = layout.log_first
        self.device = MemoryDevice()
        stack.enter_context(redirect_stdout(io.StringIO()))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", partition.template_digest()))
        stack.enter_context(patch.multiple(flash, FULL=layout, CHUNK=128 * BLOCK, BUFFER=2 * BLOCK))
        stack.enter_context(patch.object(setup, "FULL", layout))
        stack.enter_context(patch.object(sparse, "CHUNK", flash.CHUNK))
        stack.enter_context(patch.object(sparse, "FRAME", 32 * BLOCK))
        esp = bytearray(layout.efi_blocks * BLOCK)
        struct.pack_into("<H", esp, 11, 512)
        struct.pack_into("<I", esp, 32, len(esp) // 512)
        esp[82:90] = b"FAT32   "
        esp[510:512] = b"\x55\xaa"
        main, mirror = layout.gpt()
        root = system_image(layout.root_blocks)
        files = {"gpt_main0.bin": main, "gpt_backup0.bin": mirror, "zero_4k.bin": ZERO,
                 "rawprogram0.xml": layout.xml(first_install=False), "patch0.xml": NO_PATCH,
                 "rawprogram-install.xml": layout.xml(first_install=True), DATA_IMAGE: apfs_image(layout.data_pages),
                 "esp.img": esp, "userdata-root.img": root}
        for name in flash.PACKAGE_FILES:
            (self.package / name).write_bytes(files.get(name, name.encode()))
        pins = {name: flash.digest(self.package / name) for name in flash.TOOL_PINS}
        stack.enter_context(patch.object(flash, "TOOL_PINS", pins))
        self.info = dict(layout_version=3, layout="standalone", boot_mode="auto", boot_profile="adreno-metal",
                         userdata_linked=False, lun=0, sector_size=BLOCK, total_sectors=layout.total,
                         partitions=layout.partitions(), storage=dict(layout.store(), os_sha256=root[80:112].hex()),
                         sha256={name: flash.digest(self.package / name) for name in flash.PACKAGE_FILES})
        self.manifest()

    def manifest(self):
        (self.package / "build-info.json").write_text(json.dumps(self.info))
        (self.package / "SHA256SUMS").write_text("".join(
            f"{digest}  {name}\n" for name, digest in self.info["sha256"].items()))

    def installed(self):
        for label, name, start, _ in self.layout.programs(first_install=False):
            if label in ("macos-system", "PrimaryGPT", "BackupGPT"):
                self.device.write(start, self.package / name)
        self.device.blocks[self.first] = superblock(self.layout.data_pages, xid=81)
        for block in (16, self.first - 1, self.first + 1, self.end - 1, self.end):
            self.device.blocks[block] = b"U" * BLOCK
        self.device.writes.clear()
        self.device.events.clear()

    def deploy(self, *, install):
        info, pieces = flash.verify(self.package, install=install)
        flash.Installer(self.device, self.work).deploy(self.package, info, pieces, install=install)

    def test_first_install_invalidates_then_commits_and_skips_holes(self):
        self.installed()
        keep = (self.first - 1, self.first + 6, self.end - 2, self.end + 1)
        stale = self.first + partition.objects.DESC + 7
        self.device.blocks[stale] = superblock(self.layout.data_pages, xid=12345)
        for block in keep:
            self.device.blocks[block] = b"K" * BLOCK
        write = self.device.write

        def check_order(start, path):
            if self.first < start < self.end:
                self.assertEqual(self.device.blocks[self.first], ZERO)
            write(start, path)

        with patch.object(self.device, "write", side_effect=check_order):
            self.deploy(install=True)
        events = self.device.events
        writes = [(start, count) for op, start, count in events if op == "write" and self.first <= start < self.end]
        self.assertEqual(writes[:4], [(self.first, 1), (self.first + 1, 2), (self.first + 3, 2), (self.first + 5, 1)])
        self.assertEqual(writes[-2:], [(self.end - 1, 1), (self.first, 1)])
        self.assertTrue(all(0 < count <= 2 for _, count in writes))
        for i, (op, start, count) in enumerate(events):
            if op == "write":
                self.assertEqual(events[i + 1], ("read", start, count))
        self.assertEqual(self.device.writes[-2:], [self.layout.total - 5, 0])
        self.assertEqual(self.device.blocks[self.first], superblock(self.layout.data_pages))
        for n in range(1, 6):
            self.assertEqual(self.device.blocks[self.first + n], bytes([n]) * BLOCK)
        self.assertEqual(self.device.blocks[self.end - 1], b"T" * BLOCK)
        self.assertEqual(self.device.blocks[stale], ZERO)
        for block in keep:
            self.assertEqual(self.device.blocks[block], b"K" * BLOCK)
        path = self.package / DATA_IMAGE
        image = path.read_bytes()
        for first, count, offset in apfs.validate_image(path, self.layout.data_pages):
            self.assertEqual(self.device.get(self.first + first, count), image[offset:offset + count * BLOCK])

    def test_failed_raw_readback_keeps_header_invalid_and_retry_reuses_verified_blocks(self):
        write = self.device.write

        def fail_middle(start, path):
            write(start, path)
            if start == self.first + 3:
                self.device.blocks[start] = ZERO

        with patch.object(self.device, "write", side_effect=fail_middle), self.assertRaisesRegex(ValueError, "Readback"):
            self.deploy(install=True)
        self.assertEqual(self.device.blocks[self.first], ZERO)
        self.assertNotIn(ALIGN, self.device.writes)
        self.assertNotIn(0, self.device.writes)
        self.device.writes.clear()
        self.deploy(install=True)
        self.assertNotIn(self.layout.system_first, self.device.writes)
        self.assertNotIn(self.first + 1, self.device.writes)
        self.assertIn(self.first + 3, self.device.writes)
        self.assertEqual(self.device.blocks[self.first], superblock(self.layout.data_pages))

    def test_single_page_first_extent_and_trailing_hole(self):
        path = self.package / DATA_IMAGE
        path.write_bytes(apfs_image(self.layout.data_pages, fill_edges=False))
        self.info["sha256"][DATA_IMAGE] = flash.digest(path)
        self.manifest()
        self.installed()
        self.deploy(install=True)
        self.assertEqual(self.device.blocks[self.first], superblock(self.layout.data_pages))
        self.assertEqual(self.device.writes.count(self.first), 2)
        for block in (self.first + 1, self.end - 1):
            self.assertNotIn(block, self.device.writes)
            self.assertEqual(self.device.blocks[block], b"U" * BLOCK)

    def test_failed_invalidation_or_commit_stops_before_efi_and_gpt(self):
        write = self.device.write
        for invalidating in (True, False):
            self.installed()

            def corrupt_header(start, path):
                write(start, path)
                if start == self.first and (self.device.blocks[start] == ZERO) == invalidating:
                    self.device.blocks[start] = b"!" * BLOCK

            with self.subTest(invalidating=invalidating), patch.object(self.device, "write", side_effect=corrupt_header):
                with self.assertRaisesRegex(ValueError, "Readback"):
                    self.deploy(install=True)
                self.assertNotIn(ALIGN, self.device.writes)
                self.assertNotIn(0, self.device.writes)
                if invalidating:
                    self.assertNotIn(self.first + 1, self.device.writes)

    def test_invalid_image_or_release_rejected_before_opening_transport(self):
        path = self.package / DATA_IMAGE
        original = path.read_bytes()
        bad = bytearray(original)
        bad[sparse.HEADER.size + sparse.RECORD.size + 32] ^= 1
        overrun = bytearray(original)
        struct.pack_into("<I", overrun, len(overrun) - BLOCK - 8, 2)
        with patch.object(flash, "Firehose") as transport, patch.object(flash, "tools") as tools:
            for image in (original[:-1], original + b"!", bad, overrun, apfs_image(self.layout.data_pages - 1)):
                path.write_bytes(image)
                self.info["sha256"][DATA_IMAGE] = flash.digest(path)
                self.manifest()
                with self.subTest(size=len(image)), self.assertRaises(ValueError):
                    flash.run(self.package, install=True, write=True)
            path.write_bytes(original)
            with self.assertRaisesRegex(ValueError, "SHA-256"):
                flash.run(self.package, install=True, write=True)
            self.info["sha256"][DATA_IMAGE] = flash.digest(path)
            self.info["layout_version"] = 2
            self.manifest()
            with self.assertRaisesRegex(ValueError, "GPT v3"):
                flash.run(self.package, install=True, write=True)
            tools.assert_not_called()
            transport.assert_not_called()

    def test_source_replaced_after_preflight_refuses_before_first_write(self):
        info, pieces = flash.verify(self.package)
        (self.package / DATA_IMAGE).write_bytes(b"truncated")
        with self.assertRaisesRegex(ValueError, "changed"):
            flash.Installer(self.device, self.work).deploy(self.package, info, pieces, install=True)
        self.assertFalse(self.device.writes)

    def test_changed_source_after_last_raw_write_cannot_publish_nxsb(self):
        write = self.device.write

        def replace_image(start, path):
            write(start, path)
            if start == self.end - 1:
                (self.package / DATA_IMAGE).write_bytes(b"truncated")

        with patch.object(self.device, "write", side_effect=replace_image), self.assertRaisesRegex(ValueError, "changed"):
            self.deploy(install=True)
        self.assertEqual(self.device.blocks[self.first], ZERO)
        self.assertNotIn(ALIGN, self.device.writes)

    def test_native_manifest_rejects_stale_overlay_fields(self):
        for key in ("data_uuid", "data_volume_uuid", "seed_identity", "data_sha256"):
            with self.subTest(key=key), patch.dict(self.info["storage"], {key: "legacy"}):
                self.manifest()
                for install in (True, False):
                    with self.assertRaisesRegex(ValueError, "GPT v3"):
                        self.deploy(install=install)
                self.assertFalse(self.device.writes)

    def test_update_checks_entire_system_writes_only_efi_and_preserves_live_data(self):
        self.installed()
        (self.package / DATA_IMAGE).unlink()
        before = self.device.blocks.copy()
        self.deploy(install=False)
        self.assertEqual(self.device.writes, list(range(ALIGN, self.layout.system_first, flash.CHUNK // BLOCK)))
        self.assertEqual(self.device.get(ALIGN, self.layout.efi_blocks), (self.package / "esp.img").read_bytes())
        for block, content in before.items():
            self.assertEqual(self.device.blocks[block], content)
        self.assertEqual([event for event in self.device.events if self.first <= event[1] < self.end],
                         [("read", self.first, 1)] * 2)

    def test_update_refuses_old_or_damaged_disks_without_writes(self):
        live = superblock(self.layout.data_pages)
        for block, content in ((0, ZERO), (self.layout.total - 1, ZERO),
                               (self.first, b"SHNGDATA".ljust(BLOCK, b"\0")),
                               (self.first, b"Q8BINIT2".ljust(BLOCK, b"\0")), (self.first, ZERO),
                               (self.first, superblock(self.layout.data_pages - 1)),
                               (self.first, live[:-1] + b"!"),
                               (self.layout.system_first + self.layout.root_blocks - 1, ZERO)):
            self.installed()
            self.device.blocks[block] = content
            with self.subTest(block=block, prefix=content[:8]), self.assertRaises(ValueError):
                self.deploy(install=False)
            self.assertFalse(self.device.writes)

    def test_update_rejects_a_consistent_old_gpt_even_with_valid_nxsb(self):
        self.installed()
        with patch("ufs_layout.APFS_TYPE", uuid5(DISK_ID, "type-data")):
            primary, mirror = self.layout.gpt()
        for start, table in ((0, primary), (self.layout.total - 5, mirror)):
            for offset in range(0, len(table), BLOCK):
                self.device.blocks[start + offset // BLOCK] = table[offset:offset + BLOCK]
        with self.assertRaisesRegex(ValueError, "GPT v3"):
            self.deploy(install=False)
        self.assertFalse(self.device.writes)

    def test_interrupted_efi_update_can_retry_without_writing_data(self):
        self.installed()
        before = self.device.blocks.copy()
        write = self.device.write

        def stop_after_first(start, path):
            write(start, path)
            raise OSError("interrupted EFI write")

        with patch.object(self.device, "write", side_effect=stop_after_first), self.assertRaisesRegex(OSError, "EFI"):
            self.deploy(install=False)
        self.assertEqual(self.device.writes, [ALIGN])
        self.deploy(install=False)
        self.assertTrue(all(ALIGN <= start < self.layout.system_first for start in self.device.writes))
        for block, content in before.items():
            self.assertEqual(self.device.blocks[block], content)
        self.assertEqual(self.device.get(ALIGN, self.layout.efi_blocks), (self.package / "esp.img").read_bytes())

    def test_update_detects_a_different_valid_superblock_after_efi_write(self):
        self.installed()
        write = self.device.write

        def change_nxsb(start, path):
            write(start, path)
            self.device.blocks[self.first] = superblock(self.layout.data_pages, xid=82)

        with patch.object(self.device, "write", side_effect=change_nxsb), self.assertRaisesRegex(ValueError, "NXSB"):
            self.deploy(install=False)
        self.assertTrue(all(ALIGN <= start < self.layout.system_first for start in self.device.writes))

    def test_compact_kit_installs_then_updates_from_board_without_media(self):
        root = self.package / "userdata-root.img"
        sha = self.info["sha256"][root.name]
        media = self.work / f"macos-system-{sha}.simg.xz"
        index = sparse.pack(root, media, sha, workers=1)
        header = root.read_bytes()[:BLOCK]
        index["header_sha256"] = hashlib.sha256(header).hexdigest()
        encoded = json.dumps(index).encode("ascii")
        self.info["system_index_sha256"] = hashlib.sha256(encoded).hexdigest()
        (self.package / "system-header.bin").write_bytes(header)
        (self.package / "system-index.json").write_bytes(encoded)
        root.unlink()
        self.manifest()
        with patch.object(flash, "Firehose") as transport, patch.object(flash, "tools", return_value=(None, None)), \
                patch.object(setup.os, "umask"), patch.object(sys, "argv", [str(self.work / "qcom_macos-radxa_q8b-installer.zip")]):
            transport.return_value.__enter__.return_value = self.device
            args = ["--release", str(self.package), "--yes"]
            self.assertEqual(setup.main(["--install", "--dry-run", *args]), 0)
            transport.assert_not_called()
            self.assertEqual(setup.main(["--install", *args]), 0)
            self.assertEqual(self.device.blocks[self.first], superblock(self.layout.data_pages))
            self.device.writes.clear()
            last = self.layout.system_first + self.layout.root_blocks - 1
            saved = self.device.blocks[last]
            self.device.blocks[last] = ZERO
            with redirect_stderr(io.StringIO()) as errors:
                self.assertEqual(setup.main(["--update", *args]), 1)
            self.assertIn("System differs", errors.getvalue())
            self.assertFalse(self.device.writes)
            self.device.blocks[last] = saved
            media.unlink()
            self.assertEqual(setup.main(["--update", *args]), 0)
            self.assertEqual(self.device.writes, list(range(ALIGN, self.layout.system_first, flash.CHUNK // BLOCK)))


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
            (package / "build-info.json").write_text(json.dumps({"sha256": {"userdata-root.img": SYSTEM_SHA}}))
            (package / "system-index.json").write_text("{}")
            result = setup.main(["--install", "--yes", "--release", folder, "--media", str(package / "missing")])
            self.assertEqual(result, 1)
            self.assertIn("--media", errors.getvalue())
            run.assert_not_called()

    def test_full_capacity_and_native_partition_type(self):
        self.assertEqual(FULL.data_bytes, 109_804_781_568)
        self.assertEqual(FULL.data_pages, 26_807_808)
        self.assertEqual(FULL.page_first + FULL.data_pages, FULL.log_first)
        self.assertEqual(FULL.metadata_blocks, 0)
        self.assertEqual(FULL.page_first, FULL.store_first)
        self.assertEqual(FULL.store_first, 4_430_080)
        self.assertEqual(FULL.log_first, 31_237_888)
        self.assertEqual(FULL.store()["data_mode"], "native-apfs")
        self.assertEqual(FULL.partitions()[2]["type_guid"], "7C3457EF-0000-11AA-AA11-00306543ECAC")

    def test_first_install_only_and_gpt_commit_order(self):
        fresh = list(FULL.programs(first_install=True))
        update = list(FULL.programs(first_install=False))
        self.assertEqual([s[0] for s in fresh[-2:]], ["BackupGPT", "PrimaryGPT"])
        self.assertEqual([s for s in fresh if s not in update],
                         [("macos-data", "macos-data.simg", 4_430_080, 26_807_808)])
        self.assertTrue(all(start + count <= FULL.store_first or start >= FULL.log_first
                            for _, _, start, count in update))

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
                (package / "build-info.json").write_text(json.dumps({"sha256": {"userdata-root.img": SYSTEM_SHA}}))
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
