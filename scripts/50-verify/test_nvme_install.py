"""Offline NVMe transfers with a sparse APFS fixture and a native-sector memory session."""
from contextlib import ExitStack, nullcontext, redirect_stderr, redirect_stdout
import hashlib
import importlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from uuid import UUID

HERE = Path(__file__).resolve().parent
with patch.object(sys, "path", [str(HERE.parent / "lib"), str(HERE.parent / "40-deploy"), str(HERE), *sys.path]):
    import apfs_partition as apfs
    import nvme_install as installer
    from storage_firehose import Namespace
    from nvme_layout import NvmeLayout
    import shngroot
    import test_apfs_partition as partition
    from test_ufs_sparse_installer import apfs_image, superblock, system_image
    from legacy_ufs import FULL
    from ufs_layout import ALIGN, BLOCK, EARLY_LOG, LAYOUT_VERSION
    cli = importlib.import_module("install-nvme")


MIB = 1 << 20
ZERO = bytes(BLOCK)


class MemorySession:
    def __init__(self, layout):
        self.sector = layout.sector_size
        self.total = layout.sector_count
        self.blocks = {}
        self.events = []
        self.after_write = None

    def load(self, lba, content):
        for offset in range(0, len(content), self.sector):
            self.blocks[lba + offset // self.sector] = content[offset:offset + self.sector]

    def get(self, lba, count):
        empty = bytes(self.sector)
        return b"".join(self.blocks.get(i, empty) for i in range(lba, lba + count))

    def record(self, op, lba, count, path):
        if not 0 <= lba < lba + count <= self.total:
            raise AssertionError("Out-of-range native transfer")
        if sum(p.stat().st_size for p in path.parent.iterdir()) > installer.CHUNK:
            raise AssertionError("More than one segment staged")
        self.events.append((op, lba, count))

    def read(self, lba, sectors, dest):
        if os.path.lexists(dest):
            raise AssertionError("Read destination already exists")
        with dest.open("xb") as out:
            out.write(self.get(lba, sectors))
        self.record("read", lba, sectors, dest)

    def write(self, lba, source):
        content = source.read_bytes()
        if len(content) % self.sector:
            raise AssertionError("Unaligned write")
        self.record("write", lba, len(content) // self.sector, source)
        self.load(lba, content)
        if self.after_write:
            self.after_write(lba, content)

    @property
    def writes(self):
        return [lba for op, lba, _ in self.events if op == "write"]


class NvmeInstallTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        base = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.work = base / "work"
        self.work.mkdir()
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", partition.template_digest()))
        # Preserve native geometry, the full log and guard, and a partial final system segment.
        stack.enter_context(patch.multiple(NvmeLayout, root_blocks=5 * ALIGN, efi_blocks=ALIGN))
        self.system = base / "userdata-root.img"
        self.root = system_image(NvmeLayout.root_blocks)
        self.system.write_bytes(self.root)
        self.esp = base / "esp.img"
        self.esp.write_bytes(b"E" * MIB)
        self.sha = hashlib.sha256(self.root).hexdigest()
        stack.enter_context(patch.multiple(installer, IMAGE_SHA256=self.sha, CHUNK=2 * MIB, BUFFER=2 * BLOCK))
        self.select(512)
        self.data = base / "macos-data.simg"
        self.data.write_bytes(apfs_image(self.layout.data_pages))

    def select(self, sector):
        self.layout = layout = NvmeLayout(sector, (4 << 40) // sector + 13)
        self.disk = MemorySession(layout)
        self.scale = BLOCK // sector
        self.efi = MIB // sector
        self.system_lba = layout.system_first * self.scale
        self.store = layout.store_first * self.scale
        self.log = layout.log_first * self.scale
        self.primary, self.backup = layout.gpt()
        self.tail = layout.sector_count - len(self.backup) // sector

    def installed(self):
        self.disk.load(0, self.primary)
        self.disk.load(self.tail, self.backup)
        self.disk.load(self.system_lba, self.root)
        live = bytearray(superblock(self.layout.data_pages, xid=99))
        partition.change(live, 0, 72, "<16s", UUID(int=42).bytes)
        self.disk.load(self.store, bytes(live))
        for lba in (EARLY_LOG * self.scale, self.store - self.scale, self.store + self.scale,
                    self.log - self.scale, self.log):
            self.disk.load(lba, b"U" * BLOCK)

    def deploy(self, *, update=False):
        try:
            return installer.deploy(self.disk, self.layout, self.system, self.esp,
                                    None if update else self.data, self.work, update=update)
        finally:
            self.assertEqual(list(self.work.iterdir()), [])

    def test_native_install_mixed_segments_holes_and_publication_order(self):
        for sector in (512, 4096):
            with self.subTest(sector=sector):
                self.select(sector)
                self.installed()
                chunk = installer.CHUNK // sector
                middle = self.system_lba + chunk
                self.disk.load(middle, b"X" * BLOCK)
                keep = (self.store - self.scale, self.store + 6 * self.scale,
                        self.log - 2 * self.scale, self.log + self.scale)
                for lba in keep:
                    self.disk.load(lba, b"K" * BLOCK)
                stale = self.store + (partition.objects.DESC + 7) * self.scale
                self.disk.load(stale, superblock(self.layout.data_pages, xid=1000))

                def check_invalid(lba, content):
                    if self.store < lba < self.log:
                        self.assertEqual(self.disk.get(self.store, self.scale), ZERO)

                self.disk.after_write = check_invalid
                result = self.deploy()
                events = self.disk.events
                system = [(op, lba, n) for op, lba, n in events if self.system_lba <= lba < self.store]
                self.assertEqual(system, [
                    ("read", self.system_lba, chunk), ("read", middle, chunk),
                    ("write", middle, chunk), ("read", middle, chunk), ("read", middle + chunk, MIB // sector)])
                self.assertEqual(self.disk.get(self.system_lba, len(self.root) // sector), self.root)
                self.assertEqual(result["system_sha256"], self.sha)
                self.assertEqual(result["system_reused_segments"], 2)
                self.assertEqual(result["system_written_segments"], 1)
                self.assertEqual(result["esp_sha256"], hashlib.sha256(self.esp.read_bytes()).hexdigest())
                for op, key in (("read", "read_bytes"), ("write", "written_bytes")):
                    self.assertEqual(result[key], sector * sum(n for kind, _, n in events if kind == op))
                for i, (op, lba, count) in enumerate(events):
                    if op == "write":
                        self.assertEqual(events[i + 1], ("read", lba, count))
                self.assertEqual(self.disk.writes[:4], [middle, EARLY_LOG * self.scale, self.log, self.store])
                self.assertEqual(self.disk.writes[-5:], [self.log - self.scale, self.store, self.efi, self.tail, 0])
                self.assertEqual(self.disk.writes.count(self.store), 2)
                self.assertEqual(self.disk.get(self.efi, MIB // sector), self.esp.read_bytes())
                self.assertEqual(self.disk.get(0, len(self.primary) // sector), self.primary)
                self.assertEqual(self.disk.get(self.tail, self.layout.sector_count - self.tail), self.backup)
                for lba in (stale, EARLY_LOG * self.scale, self.log):
                    self.assertEqual(self.disk.get(lba, self.scale), ZERO)
                for lba in keep:
                    self.assertEqual(self.disk.get(lba, self.scale), b"K" * BLOCK)
                sparse = self.data.read_bytes()
                for first, count, offset in apfs.validate_image(self.data, self.layout.data_pages):
                    self.assertEqual(self.disk.get(self.store + first * self.scale, count * self.scale),
                                     sparse[offset:offset + count * BLOCK])

    def test_single_block_first_run_and_trailing_hole(self):
        self.installed()
        self.data.write_bytes(apfs_image(self.layout.data_pages, fill_edges=False))
        self.deploy()
        for lba in (self.store + self.scale, self.log - self.scale):
            self.assertEqual(self.disk.get(lba, self.scale), b"U" * BLOCK)
        self.assertEqual(self.disk.writes.count(self.store), 2)

    def test_interrupted_raw_readback_leaves_invalid_header_then_reuses_good_segments(self):
        bad = self.store + 3 * self.scale

        def damage(lba, content):
            if lba == bad:
                self.disk.load(lba, ZERO)

        self.disk.after_write = damage
        with self.assertRaisesRegex(ValueError, "Readback"):
            self.deploy()
        self.assertEqual(self.disk.writes[-1], bad)
        self.assertEqual(self.disk.get(self.store, self.scale), ZERO)
        self.disk.after_write = None
        self.disk.events.clear()
        result = self.deploy()
        self.assertEqual(result["system_reused_segments"], 3)
        self.assertNotIn(self.store + self.scale, self.disk.writes)
        self.assertIn(bad, self.disk.writes)
        self.assertEqual(self.disk.get(self.store, self.scale), superblock(self.layout.data_pages))

    def test_each_failed_readback_stops_publication(self):
        for bad, commit in ((self.system_lba, False), (self.store, False), (self.store, True),
                            (self.efi, False), (self.tail, False), (0, False)):
            with self.subTest(bad=bad, commit=commit):
                self.select(512)

                def damage(lba, content):
                    if lba == bad and (lba != self.store or (content != ZERO) == commit):
                        self.disk.load(lba, bytes([content[0] ^ 1]) + content[1:BLOCK])

                self.disk.after_write = damage
                with self.assertRaisesRegex(ValueError, "Readback"):
                    self.deploy()
                self.assertEqual(self.disk.writes[-1], bad)

    def test_backup_only_blocks_update_and_resumes_without_rewriting_raw(self):
        write = self.disk.write

        def interrupt(lba, source):
            if lba == 0:
                raise OSError("interrupted before primary")
            write(lba, source)

        with patch.object(self.disk, "write", side_effect=interrupt), self.assertRaisesRegex(OSError, "primary"):
            self.deploy()
        self.assertEqual(self.disk.events[-1], ("read", self.tail, self.layout.sector_count - self.tail))
        self.disk.events.clear()
        with self.assertRaisesRegex(ValueError, "GPT"):
            self.deploy(update=True)
        self.assertFalse(self.disk.writes)
        result = self.deploy()
        self.assertEqual(result["system_reused_segments"], 3)
        self.assertEqual(self.disk.writes, [EARLY_LOG * self.scale, self.log, self.store, self.store,
                                            self.efi, self.tail, 0])

    def test_invalid_local_inputs_fail_before_transport(self):
        with self.assertRaises(ValueError):
            installer.deploy(self.disk, self.layout, self.system, self.esp, None, self.work)
        with self.assertRaises(ValueError):
            installer.deploy(self.disk, FULL, self.system, self.esp, self.data, self.work)
        for path, bad in ((self.esp, ZERO), (self.system, self.root[:-1]), (self.system, self.root[:-1] + b"!"),
                          (self.data, self.data.read_bytes()[:-1]),
                          (self.data, apfs_image(self.layout.data_pages - 1))):
            with self.subTest(path=path.name, size=len(bad)):
                saved = path.read_bytes()
                path.write_bytes(bad)
                with self.assertRaises(ValueError):
                    self.deploy()
                path.write_bytes(saved)
        self.assertFalse(self.disk.events)

    def test_invalid_raw_ranges_fail_before_transport(self):
        first = (0, 2, 40)
        for runs in ([], [(1, 1, 40)], [first, (1, 1, 40)], [first, (self.layout.data_pages - 1, 2, 40)],
                     [first, (3, 0, 40)], [first, (3, 1, -1)], [first, (3, 1, self.data.stat().st_size)]):
            with self.subTest(runs=runs), patch.object(installer, "validate_image", return_value=runs):
                with self.assertRaises(ValueError):
                    self.deploy()
                self.assertFalse(self.disk.events)

    def test_data_replaced_during_local_validation(self):
        def replace_after_validation(path, pages):
            runs = apfs.validate_image(path, pages)
            other = path.with_suffix(".new")
            other.write_bytes(path.read_bytes())
            other.replace(path)
            return runs

        with patch.object(cli, "validate_image", side_effect=replace_after_validation):
            with self.assertRaisesRegex(ValueError, "changed"):
                cli.verify_data(self.data)

    def test_cli_keeps_the_checked_data_revision_through_probe_and_dry_run(self):
        self.select(4096)
        self.disk.namespace = Namespace(self.layout, 45)
        replacement = apfs_image(self.layout.data_pages, fill_edges=False)
        original = apfs_image(self.layout.data_pages)
        args = SimpleNamespace(action="install", location="42", system=self.system, esp=self.esp,
                               loader=self.work / "loader", data_image=self.data)
        args.loader.write_bytes(b"test loader")

        def verify_media(*paths, full_hash):
            if full_hash:
                self.data.write_bytes(replacement)
            return {path: installer._revision(path) for path in paths}

        def probe(work):
            self.data.write_bytes(replacement)
            return self.disk.namespace

        self.disk.probe = probe
        tools = {"tools": lambda *args, **kwargs: (None, None)}
        with patch.object(cli, "verify_media", side_effect=verify_media), redirect_stdout(io.StringIO()), \
                patch.object(cli.runpy, "run_path", return_value=tools), \
                patch.object(cli.shutil, "disk_usage", return_value=SimpleNamespace(free=8 << 30)), \
                patch.object(cli, "NvmeFirehose", return_value=nullcontext(self.disk)) as transport:
            for write in (False, True):
                with self.subTest(write=write):
                    args.yes = write
                    self.data.write_bytes(original)
                    with self.assertRaisesRegex(ValueError, "changed"):
                        cli.run(args)
                    self.assertFalse(self.disk.writes)
                    self.assertEqual(transport.call_count, int(write))

    def test_loader_is_required_only_for_edl_device_access(self):
        def invoke(action, *options):
            argv = ["install-nvme.py", action, "--system", str(self.system), "--esp", str(self.esp), *options]
            with patch.object(sys, "argv", argv), patch.object(cli.os, "umask"):
                cli.main()

        with patch.object(cli, "verify_media", return_value={}) as verify, patch.object(cli, "run_tcp") as tcp, \
                patch.object(cli, "NvmeFirehose") as edl, redirect_stdout(io.StringIO()):
            invoke("install", "--dry-run")
            verify.assert_called_once_with(self.system, self.esp, full_hash=True)
            tcp.assert_not_called()
            invoke("update", "--tcp", "192.0.2.1", "--disk", "fixture", "--yes")
            tcp.assert_called_once()
            self.assertIsNone(tcp.call_args.args[0].loader)
            verify.reset_mock()
            for action, options in (("probe", ()), ("capture", ("--output", str(self.work))),
                                    ("install", ("--location", "42", "--yes")),
                                    ("update", ("--location", "42", "--yes", "--loader", str(self.work / "missing")))):
                errors = io.StringIO()
                with self.subTest(action=action), redirect_stderr(errors), self.assertRaises(SystemExit):
                    invoke(action, *options)
                self.assertIn("EDL access requires --loader", errors.getvalue())
            verify.assert_not_called()
            edl.assert_not_called()

    def test_receipt_must_match_the_nvme_esp_before_boot_validation(self):
        receipt = self.esp.with_suffix(".json")
        info = dict(image=self.esp.name, bytes=MIB, mib=1, sectors_4k=ALIGN, fat_bps=512, boot_mode="auto",
                    flag_file="AUTO_BOOT.FLAG", has_data_ramdisk=False, usb_fastboot=True,
                    layout_version=LAYOUT_VERSION, sha256=cli.sha256_file(self.esp), native_graphics={},
                    storage=dict(transport="nvme", data_mode="native-apfs", kernel_sha256="a" * 64))
        with patch.object(sys, "path", [str(HERE), *sys.path]):
            verifier = importlib.import_module("verify-resident-release")
        windows = SimpleNamespace(inputs=lambda: (None, [], {}))
        with patch.dict(sys.modules, extract_raw_windows=windows), \
                patch.object(shngroot, "layout", return_value=(self.root[:BLOCK], {})), \
                patch.multiple(cli, EFI_BLOCKS=self.layout.efi_blocks, ROOT_BLOCKS=self.layout.root_blocks,
                               IMAGE_SHA256=self.sha), \
                patch.object(cli.runpy, "run_path", return_value=vars(verifier)), \
                patch.object(verifier, "ROOT_SECTORS", self.layout.root_blocks), \
                patch.object(verifier, "verify_boot", return_value=True) as boot:
            for transport in ("nvme", "auto"):
                info["storage"]["transport"] = transport
                receipt.write_text(json.dumps(info))
                verified = cli.verify_media(self.system, self.esp, full_hash=True)
                self.assertEqual(set(verified), {self.system, self.esp, receipt})
                self.assertIs(boot.call_args.kwargs["nvme"], True)
                self.assertEqual(boot.call_args.args[1], info)
            boot.reset_mock()
            for field, value in (("image", "other.img"), ("sha256", "0" * 64), ("usb_fastboot", 1),
                                 ("mib", 2), ("sectors_4k", 1), ("fat_bps", 4096), ("bytes", float(MIB)),
                                 ("layout_version", float(LAYOUT_VERSION)), ("boot_mode", "manual"),
                                 ("flag_file", "BOOT_XNU.FLAG"), ("has_data_ramdisk", True),
                                 ("cpu_graphics", {}), ("lun", 0), ("storage", dict(info["storage"], transport="ufs")),
                                 ("storage", dict(info["storage"], data_pages=FULL.data_pages)),
                                 ("storage", dict(info["storage"], os_sha256="a" * 64, **FULL.store())),
                                 ("storage", dict(FULL.store(), kernel_sha256="a" * 64))):
                with self.subTest(field=field), self.assertRaises(ValueError):
                    receipt.write_text(json.dumps({**info, field: value}))
                    cli.verify_media(self.system, self.esp, full_hash=False)
            receipt.write_text(json.dumps(info).replace('"transport":', '"transport": "nvme", "transport":'))
            with self.assertRaisesRegex(ValueError, "重复"):
                cli.verify_media(self.system, self.esp, full_hash=False)
            boot.assert_not_called()

    def test_rejects_stale_layout_and_namespace_change_on_first_transfer(self):
        changed = NvmeLayout(self.layout.sector_size, self.layout.sector_count + 1)
        self.assertEqual(changed.data_pages, self.layout.data_pages)
        self.disk.namespace = Namespace(changed, 45)
        with self.assertRaisesRegex(ValueError, "namespace"):
            self.deploy()
        self.assertFalse(self.disk.events)
        self.disk.namespace = Namespace(self.layout, 45)
        read = self.disk.read

        def swap(lba, count, dest):
            read(lba, count, dest)
            self.disk.namespace = Namespace(changed, 45)

        with patch.object(self.disk, "read", side_effect=swap), self.assertRaisesRegex(ValueError, "namespace"):
            self.deploy()
        self.assertEqual(len(self.disk.events), 1)
        self.assertFalse(self.disk.writes)

    def test_disk_replaced_while_preparing_data_never_gets_a_transfer(self):
        self.disk.namespace = Namespace(self.layout, 45)

        def replace_disk(path, pages):
            runs = apfs.validate_image(path, pages)
            self.disk.namespace = Namespace(self.layout, 46)
            return runs

        with patch.object(installer, "validate_image", side_effect=replace_disk):
            with self.assertRaisesRegex(ValueError, "namespace"):
                self.deploy()
        self.assertFalse(self.disk.events)

    def test_changed_data_after_last_raw_prevents_commit(self):
        def change_input(lba, content):
            if lba == self.log - self.scale:
                self.data.write_bytes(b"replaced")

        self.disk.after_write = change_input
        with self.assertRaisesRegex(ValueError, "changed"):
            self.deploy()
        self.assertEqual(self.disk.get(self.store, self.scale), ZERO)
        self.assertEqual(self.disk.writes[-1], self.log - self.scale)

    def test_unreadable_tail_and_bad_read_files_prevent_writes(self):
        other = self.esp.with_name("other.bin")
        other.write_bytes(self.backup)

        def bad_read(lba, count, dest):
            self.assertEqual(lba + count, self.layout.sector_count)
            if kind == "link":
                dest.symlink_to(os.path.relpath(other, dest.parent))
            else:
                dest.write_bytes(bytes(count * self.disk.sector + delta))
                if kind == "interrupted":
                    raise OSError("transport stopped")

        for kind, delta in (("short", -1), ("long", 1), ("link", 0), ("interrupted", 0)):
            with self.subTest(kind=kind), patch.object(self.disk, "read", side_effect=bad_read):
                with self.assertRaises(OSError if kind == "interrupted" else ValueError):
                    self.deploy()
                self.assertFalse(self.disk.writes)

    def test_probe_rejects_short_gpt_and_nxsb_reads(self):
        self.select(4096)
        self.disk.probe = lambda work: Namespace(self.layout, 45)
        self.installed()

        def truncated(lba, count, dest):
            data = self.disk.get(lba, count)
            dest.write_bytes(data[:-1] if lba == bad else data)

        for bad in (0, self.tail, self.store):
            with self.subTest(lba=bad), tempfile.TemporaryDirectory(dir=self.work) as folder, \
                    patch.object(self.disk, "read", side_effect=truncated), redirect_stdout(io.StringIO()):
                with self.assertRaises(ValueError):
                    cli.describe(self.disk, Path(folder))

    def test_tail_truncated_after_length_check_prevents_installation(self):
        original = Path.open

        def truncate(path, mode="r", *args, **kwargs):
            stream = original(path, mode, *args, **kwargs)
            if mode == "rb" and path.name == "readback.bin":
                if kind == "truncate":
                    os.truncate(path, 0)
                else:
                    stream.seek(1)
            return stream

        for kind in ("truncate", "short"):
            with self.subTest(kind=kind):
                self.disk.events.clear()
                with patch.object(Path, "open", truncate), self.assertRaises(ValueError):
                    self.deploy()
                self.assertEqual(len(self.disk.events), 1)
                self.assertFalse(self.disk.writes)

    def test_update_refuses_a_different_opened_efi_inode(self):
        self.installed()
        other = self.esp.with_name("other.img")
        other.write_bytes(b"X" * MIB)
        original = Path.open

        def swapped(path, *args, **kwargs):
            return original(other if path == self.esp else path, *args, **kwargs)

        with patch.object(Path, "open", swapped), self.assertRaisesRegex(ValueError, "changed while opening"):
            self.deploy(update=True)
        self.assertFalse(self.disk.writes)

    def test_update_checks_system_and_live_headers_and_writes_only_efi(self):
        self.data.unlink()
        for sector in (512, 4096):
            with self.subTest(sector=sector):
                self.select(sector)
                self.installed()
                before = self.disk.blocks.copy()
                result = self.deploy(update=True)
                self.assertEqual(self.disk.writes, [self.efi])
                self.assertEqual(result["written_bytes"], MIB)
                self.assertEqual(result["container_uuid"], str(UUID(int=42)))
                self.assertEqual(result["system_reused_segments"], 3)
                self.assertEqual(self.disk.get(self.efi, MIB // sector), self.esp.read_bytes())
                self.assertEqual({i: self.disk.blocks[i] for i in before}, before)
                data = [event for event in self.disk.events if self.store <= event[1] < self.log]
                self.assertEqual(data, [("read", self.store, self.scale)] * 2)
                self.assertEqual(result["read_bytes"], len(self.root) + MIB +
                                 2 * (len(self.primary) + len(self.backup) + BLOCK))

    def test_update_rejects_stale_geometry_invalid_identity_and_different_system(self):
        pages = self.layout.data_pages
        missing_id = bytearray(superblock(pages))
        partition.change(missing_id, 0, 72, "<16s", bytes(16))
        stale = NvmeLayout(512, self.layout.sector_count - 1).gpt()
        last = self.system_lba + len(self.root) // 512 - 1
        for lba, bad in ((0, stale[0]), (self.tail, stale[1]), (0, ZERO), (self.tail, ZERO),
                         (self.store, bytes(missing_id)), (self.store, ZERO), (self.store, superblock(pages - 1)),
                         (self.store, superblock(pages)[:-1] + b"!"), (last, bytes(512))):
            with self.subTest(lba=lba):
                self.installed()
                self.disk.load(lba, bad)
                with self.assertRaises(ValueError):
                    self.deploy(update=True)
                self.assertFalse(self.disk.writes)

    def test_aggregate_is_checked_independently_of_segment_matches(self):
        self.installed()
        index = installer._system_index(self.system, len(self.root))
        with patch.multiple(installer, _system_index=lambda path, size: index, IMAGE_SHA256="0" * 64):
            with self.assertRaisesRegex(ValueError, "Installed system SHA-256"):
                self.deploy(update=True)
        self.assertFalse(self.disk.writes)

    def test_update_detects_metadata_changes_and_can_retry_an_interrupted_efi(self):
        for lba in (self.store, 0, self.tail):
            with self.subTest(lba=lba):
                self.select(512)
                self.installed()

                def change_metadata(start, content):
                    self.disk.load(lba, superblock(self.layout.data_pages, xid=100) if lba == self.store else ZERO)

                self.disk.after_write = change_metadata
                with self.assertRaises(ValueError):
                    self.deploy(update=True)
                self.assertEqual(self.disk.writes, [self.efi])

        self.select(4096)
        self.installed()

        def interrupt(start, content):
            self.disk.load(start, ZERO)
            raise OSError("EFI interrupted")

        self.disk.after_write = interrupt
        with self.assertRaisesRegex(OSError, "interrupted"):
            self.deploy(update=True)
        self.disk.after_write = None
        self.deploy(update=True)
        self.assertEqual(self.disk.writes, [self.efi, self.efi])
        self.assertEqual(self.disk.get(self.efi, ALIGN), self.esp.read_bytes())


if __name__ == "__main__":
    unittest.main()
