"""Exercise raw System and sparse APFS Data installation on a simulated 4 KiB LUN."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
import hashlib
import importlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch
from uuid import uuid5

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(ROOT / "scripts/lib"),
    str(ROOT / "scripts/40-deploy"),
]
import apfs_partition as apfs  # noqa: E402
import test_apfs_partition as partition  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import ALIGN, BLOCK, DATA_IMAGE, DISK_ID, NO_PATCH, Layout  # noqa: E402

flash = importlib.import_module("install-ufs")
ZERO = bytes(BLOCK)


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
        bad[apfs.HEADER.size + apfs.CHUNK.size + 32] ^= 1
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

    def test_mixed_reuse_and_repair_verify_the_entire_installed_image(self):
        self.installed()
        # The first two segments match. Repair only the short final segment.
        segment_blocks = 96
        with patch.object(flash, "CHUNK", segment_blocks * BLOCK):
            info, pieces = flash.verify(self.package)
            device = flash.Installer(self.device, self.work)
            op = next(self.layout.programs(first_install=True))
            start, count = op[2:]
            self.device.blocks[start + count - 1] = ZERO
            with self.assertRaisesRegex(ValueError, "System differs"):
                device.deploy(self.package, info, pieces, install=False)
            self.assertFalse(self.device.writes)
            device.image(self.package, pieces, op)
            self.assertEqual(self.device.writes, [start + 2 * segment_blocks])
            self.assertEqual(self.device.get(start, count), (self.package / "userdata-root.img").read_bytes())
            self.device.writes.clear()
            pieces["userdata-root.img"] = "0" * 64
            for install in (True, False):
                with self.subTest(install=install), self.assertRaisesRegex(ValueError, "Installed system digest"):
                    device.deploy(self.package, info, pieces, install=install)
                self.assertFalse(self.device.writes)

    def test_incomplete_or_damaged_system_never_opens_the_device(self):
        path = self.package / "userdata-root.img"
        original = path.read_bytes()
        with patch.object(flash, "Firehose") as transport, patch.object(flash, "tools") as tools:
            for content in (original[:-BLOCK], original[:-1] + b"\0"):
                path.write_bytes(content)
                for install in (True, False):
                    with self.subTest(size=len(content), install=install), self.assertRaises(ValueError):
                        flash.run(self.package, install=install, write=True)
            path.unlink()
            for install in (True, False):
                with self.subTest(missing=True, install=install), self.assertRaises(FileNotFoundError):
                    flash.run(self.package, install=install, write=True)
            tools.assert_not_called()
            transport.assert_not_called()


class InstallTests(unittest.TestCase):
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
            with patch.object(flash, "run") as run, patch.object(flash.os, "umask"), \
                    patch.object(sys, "platform", platform_name):
                self.assertEqual(flash.main(["--install", "--yes", "--location", loc_arg]), 0)
                run.assert_called_once_with(flash.HERE, install=True, write=True, location=expected_port)
                for flags in (["--blank-data"], ["--user", "admin"], ["--os", "os.dmg"], ["--base", "data.dbr"]):
                    with redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                        flash.main(["--install", "--yes", *flags])
                self.assertEqual(run.call_count, 1)


if __name__ == "__main__":
    unittest.main()
