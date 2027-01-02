"""Q8B native-LBA installation plans, commit ordering and on-demand WRITE payloads."""
from contextlib import ExitStack
import hashlib
import io
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
with patch.object(sys, "path", [str(HERE.parent / "lib"), str(HERE), *sys.path]):
    import apfs_partition as apfs
    from legacy_ufs import FULL
    import nvme_install as installer
    from nvme_layout import NvmeLayout
    import recovery_content
    import recovery_usb
    from storage_geometry import ufs_layout_from_probe
    import storage_plan as stream
    import test_apfs_partition as partition
    from test_ufs_sparse_installer import apfs_image, system_image
    from ufs_layout import ALIGN, BLOCK, EARLY_LOG


IDENTITY = bytes(range(32))
SLICE = 6 * BLOCK  # Fits the larger native GPT and splits the eight-page checkpoint ring.


class ProductionGeometryTests(unittest.TestCase):
    def test_v1_slice_and_record_limits(self):
        self.assertEqual((stream.CHUNK, stream.MAX_RECORDS), (8 << 20, 8192))
        self.assertEqual(divmod(NvmeLayout.efi_blocks * BLOCK, stream.CHUNK), (64, 0))
        self.assertEqual(divmod(NvmeLayout.root_blocks * BLOCK, stream.CHUNK), (2098, 4 << 20))


class StoragePlanTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        folder = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.system = folder / "system.img"
        self.esp = folder / "esp.img"
        # Keep the production record counts, half-size final chunk and unrounded GPT tail.
        self.first = b"S" * SLICE
        self.tail = b"T" * (SLICE // 2)
        self.size = 2098 * SLICE + len(self.tail)
        with self.system.open("wb") as source:
            source.write(self.first)
            source.seek(2098 * SLICE)
            source.write(self.tail)
        self.esp.write_bytes(b"E" * SLICE + bytes(63 * SLICE))
        self.digests = (hashlib.sha256(self.first).digest() + hashlib.sha256(bytes(SLICE)).digest() * 2097
                        + hashlib.sha256(self.tail).digest())
        stack.enter_context(patch.object(recovery_usb, "SYSTEM_INDEX", hashlib.sha256(self.digests).hexdigest()))
        stack.enter_context(patch.object(stream, "CHUNK", SLICE))
        stack.enter_context(patch.object(recovery_content, "CHUNK", SLICE))
        ufs = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=BLOCK, total_blocks=FULL.total + 13)
        for cls in (type(ufs), NvmeLayout):
            stack.enter_context(patch.multiple(cls, root_blocks=self.size // BLOCK, efi_blocks=64 * SLICE // BLOCK))
        self.layouts = (ufs, NvmeLayout(512, (1 << 32) + 13), NvmeLayout(BLOCK, ufs.sector_count))
        self.reader = recovery_content.SystemReader(self.system, size=self.size)
        stack.enter_context(patch.object(self.reader, "iter_chunks", side_effect=AssertionError("full System scan")))

    def plan(self, layout, action="install", **overrides):
        args = dict(identity=IDENTITY, action=action, esp=self.esp, digests=self.digests,
                    system=self.reader if action == "install" else None)
        args.update(overrides)
        return stream.build_storage_plan(layout, **args)

    def assert_storage_plan(self, plan, layout, mode, *, reuse_system=False):
        storage = "nvme" if isinstance(layout, NvmeLayout) else "ufs"
        medium = 2 if storage == "nvme" else 1
        count, commit = (2166, 2100) if mode == 1 else (2165, 2101)
        self.assertFalse(plan.legacy)
        self.assertEqual((plan.storage, plan.fingerprint, plan.commit, len(plan.records)),
                         (storage, IDENTITY, commit, count))
        self.assertEqual(len(plan.manifest), 72 + count * 48)
        self.assertEqual(struct.unpack_from("<8sIIIIQII32s", plan.manifest),
                         (b"Q8BINS02", mode, count, commit, layout.sector_size, layout.sector_count, medium, 3, IDENTITY))
        for index, record in enumerate(plan.records):
            self.assertEqual(struct.unpack_from("<QII32s", plan.manifest, 72 + index * 48),
                             (record.lba, record.size, record.op, record.digest))
        start = 0 if mode == 1 else 2
        check_system = mode != 1 or reuse_system
        for i, record in enumerate(plan.records[start:start + 2099]):
            op = stream.WRITE if i in (0, 2098) else stream.ZERO
            lba = (layout.system_first * BLOCK + i * SLICE) // layout.sector_size
            self.assertEqual((record.lba, record.size, record.op, record.digest),
                             (lba, min(SLICE, self.size - i * SLICE), stream.CHECK if check_system else op,
                              self.digests[i * 32:(i + 1) * 32]))
        if mode == 1:
            txn = plan.records[2099]
            self.assertEqual((txn.lba, txn.size, txn.op, txn.digest),
                             ((layout.store_first - 1) * BLOCK // layout.sector_size, BLOCK, stream.ZERO,
                              hashlib.sha256(bytes(BLOCK)).digest()))
        for i, record in enumerate(plan.records[commit:commit + 64]):
            self.assertEqual((record.lba, record.size, record.op),
                             ((ALIGN * BLOCK + i * SLICE) // layout.sector_size, SLICE, 3 if i == 0 else 4))
        self.assertEqual(plan.payload(commit), b"E" * SLICE)
        primary, backup = layout.gpt()
        main, mirror = (plan.records[-1], plan.records[-2]) if mode == 1 else plan.records[:2]
        tail = layout.sector_count - len(backup) // layout.sector_size
        for record, lba, data in ((main, 0, primary), (mirror, tail, backup)):
            self.assertEqual((record.lba, record.size, record.op, record.digest),
                             (lba, len(data), 3 if mode == 1 else 2, hashlib.sha256(data).digest()))

    def test_install_reads_only_requested_system_writes_and_clears_one_transaction_page(self):
        for layout in self.layouts:
            with self.subTest(layout=layout), patch.object(self.reader, "read", wraps=self.reader.read) as read:
                plan = self.plan(layout)
                self.assert_storage_plan(plan, layout, 1)
                self.assertEqual(plan.action, "install")
                for index in (1, 2099):
                    with self.assertRaises(ValueError):
                        plan.payload(index)
                read.assert_not_called()
                self.assertEqual(plan.payload(2098), self.tail)
                read.assert_called_once_with(2098 * SLICE, len(self.tail), digest=self.digests[-32:])
                self.assertEqual(plan.payload(0), self.first)
                read.assert_called_with(0, SLICE, digest=self.digests[:32])
                main, mirror = layout.gpt()
                self.assertEqual((plan.payload(2164), plan.payload(2165)), (mirror, main))

    def test_edl_install_without_image_checks_all_system_chunks_before_first_write(self):
        self.system.unlink()
        for layout in self.layouts:
            with self.subTest(layout=layout):
                plan = self.plan(layout, system=None)
                self.assert_storage_plan(plan, layout, 1, reuse_system=True)
                self.assertEqual(plan.action, "install")
                for index in (0, 1, 2098):
                    with self.assertRaises(ValueError):
                        plan.payload(index)

    def test_corrupt_system_chunk_fails_when_requested(self):
        with self.system.open("r+b") as source:
            source.write(b"!")
        reader = recovery_content.SystemReader(self.system, size=self.size)
        plan = self.plan(self.layouts[0], system=reader)
        self.assertEqual(plan.payload(2098), self.tail)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            plan.payload(0)

    def test_efi_only_modes_check_gpt_and_system_without_a_reader(self):
        self.system.unlink()
        for layout in self.layouts:
            for action, mode in (("update", 2), ("repair", 3), ("reset", 4)):
                with self.subTest(layout=layout, action=action):
                    plan = self.plan(layout, action)
                    self.assertEqual(plan.action, action)
                    self.assert_storage_plan(plan, layout, mode)
                    with self.assertRaises(ValueError):
                        plan.payload(2)

    def test_only_pinned_index_and_matching_install_reader_are_accepted(self):
        for changes in (dict(system=self.system), dict(action="update", system=self.reader),
                        dict(action="repair", system=self.reader), dict(action="reset", system=self.reader),
                        dict(action="erase"), dict(identity=bytes(32)),
                        dict(identity=IDENTITY[:-1]), dict(digests=self.digests[:-1]),
                        dict(system=None, digests=bytes(len(self.digests))),
                        dict(action="repair", digests=bytes(len(self.digests)))):
            with self.subTest(fields=list(changes)), self.assertRaises(ValueError):
                self.plan(self.layouts[0], **changes)
        with self.assertRaises(ValueError):
            self.plan(FULL)
        with patch.object(self.reader, "digests", bytes(len(self.digests))), self.assertRaises(ValueError):
            self.plan(self.layouts[0])

    def test_replacement_stops_build_retry_and_confirmation_even_if_system_was_skipped(self):
        layout = self.layouts[0]
        install = self.plan(layout)
        repair = self.plan(layout, "repair")
        self.system.rename(self.system.with_suffix(".old"))
        self.system.touch()
        with self.assertRaisesRegex(ValueError, "changed"):
            self.plan(layout)
        with self.assertRaisesRegex(ValueError, "changed"):
            install.check_inputs()
        with self.assertRaisesRegex(ValueError, "changed"):
            install.payload(install.commit)
        repair.check_inputs()
        other = self.esp.with_suffix(".new")
        other.write_bytes(self.esp.read_bytes())
        other.replace(self.esp)
        with self.assertRaisesRegex(ValueError, "changed"):
            repair.check_inputs()


class NvmeStreamTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        base = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        stack.enter_context(patch.object(subprocess, "Popen", side_effect=AssertionError("real command")))
        stack.enter_context(patch.object(apfs, "TEMPLATE_DIGEST", partition.template_digest()))
        # Keep all 64 EFI entries, a zero system slice and a short system tail.
        stack.enter_context(patch.multiple(NvmeLayout, root_blocks=15, efi_blocks=64 * SLICE // BLOCK))
        self.layout = NvmeLayout(512, (41 << 20) // 512 + 13)
        self.root = system_image(self.layout.root_blocks)
        self.efi = b"".join(bytes([i]) * SLICE for i in range(1, 64)) + bytes(SLICE)
        stack.enter_context(patch.multiple(stream, CHUNK=SLICE, IMAGE_SHA256=hashlib.sha256(self.root).hexdigest()))
        self.system = base / "userdata-root.img"
        self.esp = base / "esp.img"
        self.receipt = base / "esp.json"
        self.data = base / "macos-data.simg"
        self.system.write_bytes(self.root)
        self.esp.write_bytes(self.efi)
        self.receipt.write_bytes(b"{}")
        self.data.write_bytes(apfs_image(self.layout.data_pages))

    def verified(self):
        return {p: installer._revision(p) for p in (self.system, self.esp, self.receipt)}

    def plan(self, *, update=False, **changes):
        args = dict(layout=self.layout, identity=IDENTITY, system=self.system, esp=self.esp,
                    data=None if update else self.data, update=update, verified_inputs=self.verified())
        args.update(changes)
        return stream.build_plan(**args)

    def assert_plan(self, plan, layout, mode, commit, expected):
        self.assertTrue(plan.legacy)
        self.assertEqual((plan.storage, plan.action, plan.fingerprint),
                         ("nvme", "install" if mode == 1 else "update", IDENTITY))
        self.assertEqual(plan.commit, commit)
        self.assertEqual(len(plan.records), len(expected))
        self.assertIsInstance(plan.manifest, bytes)
        self.assertEqual(len(plan.manifest), 64 + 48 * len(expected))
        self.assertEqual(struct.unpack_from("<8sIIIIQ32s", plan.manifest),
                         (b"Q8BNVI01", mode, len(expected), commit, layout.sector_size, layout.sector_count, IDENTITY))
        for index, (lba, op, content) in enumerate(expected):
            with self.subTest(index=index):
                record = plan.records[index]
                self.assertEqual((record.lba, record.size, record.op), (lba, len(content), op))
                self.assertEqual(struct.unpack_from("<QII32s", plan.manifest, 64 + 48 * index),
                                 (lba, len(content), op, hashlib.sha256(content).digest()))
                if op == 3:
                    self.assertEqual(plan.payload(index), content)
                else:
                    with self.assertRaises(ValueError):
                        plan.payload(index)
        plan.check_inputs()

    @staticmethod
    def slices(layout, block, content, *, check=False):
        for pos in range(0, len(content), SLICE):
            piece = content[pos:pos + SLICE]
            op = 3 if any(piece) else 4
            yield (block * BLOCK + pos) // layout.sector_size, 2 if check else op, piece

    def test_install_native_sectors_sparse_raw_and_publication(self):
        for sector in (512, 4096):
            layout = NvmeLayout(sector, (41 << 20) // sector + 13)
            scale = BLOCK // sector
            primary, backup = layout.gpt()
            for fill_edges in (True, False):
                with self.subTest(sector=sector, fill_edges=fill_edges):
                    sparse = apfs_image(layout.data_pages, fill_edges=fill_edges)
                    self.data.write_bytes(sparse)
                    runs = apfs.validate_image(self.data, layout.data_pages)
                    expected = list(self.slices(layout, layout.system_first, self.root))
                    for first in (EARLY_LOG, layout.log_first, layout.store_first):
                        expected.append((first * scale, 4, bytes(BLOCK)))
                    for first, count, offset in runs:
                        raw = sparse[offset:offset + count * BLOCK]
                        if first == 0:
                            nxsb, raw = raw[:BLOCK], raw[BLOCK:]
                            first = 1
                        expected.extend(self.slices(layout, layout.store_first + first, raw))
                    expected.append((layout.store_first * scale, 3, nxsb))
                    commit = len(expected)
                    expected.extend(self.slices(layout, ALIGN, self.efi))
                    expected.extend(((layout.sector_count - len(backup) // sector, 3, backup), (0, 3, primary)))
                    with patch.object(Path, "read_bytes", side_effect=AssertionError("whole image read")):
                        self.assert_plan(self.plan(layout=layout), layout, 1, commit, expected)

    def test_update_checks_gpt_and_every_system_slice_then_only_efi(self):
        self.data.unlink()
        for sector in (512, 4096):
            with self.subTest(sector=sector):
                layout = NvmeLayout(sector, (4 << 40) // sector + 13)
                primary, backup = layout.gpt()
                expected = [(0, 2, primary), (layout.sector_count - len(backup) // sector, 2, backup)]
                expected.extend(self.slices(layout, layout.system_first, self.root, check=True))
                commit = len(expected)
                expected.extend(self.slices(layout, ALIGN, self.efi))
                self.assert_plan(self.plan(layout=layout, update=True), layout, 2, commit, expected)

    def test_only_valid_write_indices_and_repeated_verified_reads(self):
        plan = self.plan()
        for index in (-1, len(plan.records), True, 0.0, None, "0"):
            with self.subTest(index=index), self.assertRaises(ValueError):
                plan.payload(index)
        for index in (0, 6, plan.commit - 1, plan.commit, plan.commit + 62):
            expected = plan.payload(index)
            self.assertEqual(plan.payload(index), expected)
            # Even if the revision check succeeds, reject a bad or short read.
            for bad in (b"\xff" * len(self.efi), b""):
                with self.subTest(index=index, size=len(bad)), \
                        patch.object(stream, "_open_input", return_value=io.BytesIO(bad)), \
                        self.assertRaisesRegex(ValueError, "differs from plan"):
                    plan.payload(index)

    def test_replaced_inputs_including_receipt_block_build_and_retry(self):
        for path in (self.system, self.esp, self.data, self.receipt):
            with self.subTest(path=path.name):
                verified = self.verified()
                verified[self.data] = installer._revision(self.data)
                plan = self.plan(verified_inputs=verified)
                replacement = path.with_suffix(".new")
                replacement.write_bytes(path.read_bytes())
                replacement.replace(path)
                with self.assertRaisesRegex(ValueError, "changed"):
                    self.plan(verified_inputs=verified)
                verified[path] = installer._revision(path)
                with self.assertRaisesRegex(ValueError, "changed"):
                    plan.check_inputs()
                for index in (0, plan.commit - 1, plan.commit, len(plan.records) - 1):
                    with self.assertRaisesRegex(ValueError, "changed"):
                        plan.payload(index)

    def test_retry_checks_open_descriptor_even_for_identical_content(self):
        plan = self.plan(update=True)
        self.assertEqual(plan.payload(plan.commit), self.efi[:SLICE])
        clone = self.esp.with_suffix(".clone")
        clone.write_bytes(self.efi)
        with clone.open("rb") as other, patch.object(Path, "open", return_value=other), \
                self.assertRaisesRegex(ValueError, "changed while opening"):
            plan.payload(plan.commit)

    def test_generated_data_pinned_before_template_validation(self):
        def replace_after_validation(path, pages):
            runs = apfs.validate_image(path, pages)
            other = path.with_suffix(".new")
            other.write_bytes(path.read_bytes())
            other.replace(path)
            return runs

        with patch.object(installer, "validate_image", side_effect=replace_after_validation), \
                self.assertRaisesRegex(ValueError, "changed"):
            self.plan()

    def test_requires_exact_geometry_fingerprint_mode_and_verified_media(self):
        for changes in (dict(identity=b"x" * 31), dict(identity=b"x" * 33), dict(identity="x" * 32),
                        dict(identity=bytes(32)), dict(identity=bytearray(IDENTITY)),
                        dict(layout=FULL), dict(update=1), dict(data=None), dict(update=True, data=self.data),
                        dict(verified_inputs=None), dict(verified_inputs={self.esp: installer._revision(self.esp)}),
                        dict(verified_inputs={self.system: installer._revision(self.system)})):
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.plan(**changes)
        for path in (self.esp, self.system):
            content = path.read_bytes()
            path.write_bytes(content[:-1])
            with self.assertRaisesRegex(ValueError, "size"):
                self.plan()
            path.write_bytes(content)

    def test_missing_unaligned_or_oversized_gpt_range(self):
        primary, backup = self.layout.gpt()
        for invalid in (b"", backup[:-1], bytes(SLICE + self.layout.sector_size)):
            with patch.object(NvmeLayout, "gpt", return_value=(primary, invalid)), \
                    self.assertRaisesRegex(ValueError, "plan range"):
                self.plan(update=True)

    def test_full_system_digest_in_both_modes(self):
        self.system.write_bytes(self.root[:-1] + b"!")
        for update in (False, True):
            with self.subTest(update=update), self.assertRaisesRegex(ValueError, "SHNGROOT"):
                self.plan(update=update)

    def test_rejects_wrong_template_capacity_corruption_and_overlapping_runs(self):
        with patch.object(apfs, "TEMPLATE_DIGEST", partition.PRODUCTION_DIGEST), \
                self.assertRaisesRegex(ValueError, "unconfigured"):
            self.plan()
        good = self.data.read_bytes()
        for invalid in (good[:-1], good + b"!", apfs_image(self.layout.data_pages - 1)):
            self.data.write_bytes(invalid)
            with self.assertRaises(ValueError):
                self.plan()
        self.data.write_bytes(good)
        for runs in ([], [(0, 1, 40)], [(0, 2, 40), (1, 1, 40)], [(0, 1, 40), (self.layout.data_pages, 1, 40)],
                     [(0, 1, 40), (2, 1, len(good))]):
            with patch.object(installer, "validate_image", return_value=runs), self.assertRaises(ValueError):
                self.plan()

    def test_count_limit_includes_final_efi_and_gpt(self):
        for update in (False, True):
            plan = self.plan(update=update)
            count = len(plan.records)
            with patch.object(stream, "MAX_RECORDS", count):
                self.assertEqual(self.plan(update=update).manifest, plan.manifest)
            with patch.object(stream, "MAX_RECORDS", count - 1), self.assertRaisesRegex(ValueError, "Too many"):
                self.plan(update=update)


if __name__ == "__main__":
    unittest.main()
