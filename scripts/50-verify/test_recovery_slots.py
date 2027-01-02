"""File-backed Recovery tests with the real slot ESP and a miniature System."""
from contextlib import redirect_stderr, redirect_stdout
from functools import partial
import hashlib
import importlib
import io
import json
from pathlib import Path
import struct
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

SCRIPTS = Path(__file__).resolve().parents[1]
MODULE_DIRS = ("lib", "30-storage", "40-deploy", "50-verify")
with patch.object(sys, "path", [str(SCRIPTS / name) for name in MODULE_DIRS] + sys.path):
    import boot_slot_media as slots
    import recovery_media as media
    import recovery_usb as usb
    import shngroot
    import test_resident_release_verify as resident
    import ufs_sparse as sparse
    from nvme_install import _digest, _revision
    from test_boot_slot_media import simulated_manager
    from test_recovery_usb import firmware, flip, receipts, sha
    builder = importlib.import_module("build-recovery-media")
    kit = importlib.import_module("build-recovery-kit")
    installer = importlib.import_module("install-nvme")


VERSION = (1 << 64) - 1
UPDATE = "Q8B/UPDATE.BIN"
INDEX = "Q8B/SLOTS.IDX"
ARGS = b"q8b-disk=auto log=1 log-display=1 q8b-usb=1 q8b-apfs=1 data-persist=2 data-fua=1"


def candidate(kernel, args=ARGS):
    parts = {name: bytes(low) for name, (low, _) in slots.LIMITS.items()}
    parts["kernel.macho"] = kernel
    parts["kernel.macho.adt"] = b"q8b-slot\0"
    parts["BOOT_ARGS.TXT"] = args
    header, size = slots._slot_header(parts, VERSION)
    image = bytearray(size)
    image[:usb.BLOCK] = header
    for i, data in enumerate(parts.values()):
        offset, _, _ = slots.ENTRY.unpack_from(header, slots.HEADER.size + i * slots.ENTRY.size)
        image[offset:offset + len(data)] = data
    return io.BytesIO(image)


class TrialTests(unittest.TestCase):
    def test_qbr1_must_be_reachable_in_the_candidate_kernel(self):
        old = bytes(32) + b"q8b-boot\0"
        with self.assertRaisesRegex(ValueError, "QBR1"):
            usb.check_slot(candidate(old), 0, VERSION)
        ready = old + b"q8b-slot\0"
        for args in (ARGS.replace(b"data-fua=1", b"data-fua=0"), ARGS + b" q8b-recovery=1",
                     ARGS + b" autoreset=0", ARGS + b" q8b-ram=1", ARGS + b" q8b-usb=0"):
            with self.subTest(args=args), self.assertRaisesRegex(ValueError, "QBR1"):
                usb.check_slot(candidate(ready, args), 0, VERSION)
        with self.assertRaisesRegex(ValueError, "header"):
            usb.check_slot(candidate(ready), 0, VERSION - 1)
        with patch.object(usb, "CHUNK", 128):
            usb.check_slot(candidate(old.ljust(125, b" ") + b"q8b-slot\0"), 0, VERSION)

    def test_version_and_manager_are_optional_as_a_pair(self):
        for kind, extra in (("minimal", ["--boot-version", "1", "--manager", "efi"]),
                            ("rescue", ["--boot-version", "5"]), ("install", ["--manager", "efi"]),
                            ("rescue", ["--boot-version", "0", "--manager", "efi"]),
                            ("install", ["--boot-version", str(1 << 64), "--manager", "efi"])):
            argv = ["builder", kind, "--out", "out", "--loader", "loader", *extra]
            with self.subTest(extra=extra), patch.object(sys, "argv", argv), \
                    redirect_stderr(io.StringIO()) as error, self.assertRaises(SystemExit):
                builder.main()
            self.assertRegex(error.getvalue(), "together|uint64|install or rescue")

    def test_require_ufs_rejects_nvme_only_modes_before_opening_inputs(self):
        for kind, extra in (("rescue", ["--boot-version", "1", "--manager", "efi"]),
                            ("install", ["--data-image", "data"])):
            argv = ["builder", kind, "--require-ufs", "--loader", "loader", "--out", "out", *extra]
            with self.subTest(kind=kind), patch.object(sys, "argv", argv), \
                    redirect_stderr(io.StringIO()) as error, self.assertRaises(SystemExit):
                builder.main()
            self.assertIn(media.UFS_REQUIREMENT, error.getvalue())

    def test_ufs_requires_automatic_selection_and_dynamic_lun0_kernel(self):
        current = b"Q8B UFS layout v3: lun0=%llu"
        for args, kernel, expected in ((ARGS, current, True),
                                       (ARGS, b"Q8B UFS layout v3: blocks=%llu", False),
                                       (b"q8b-nvme=1", current, False),
                                       (b"q8b-disk=automatic", current, False)):
            files = {"Q8B/BOOT_ARGS.TXT": args, "Q8B/kernel.macho": kernel, "Q8B/Q8BStart.efi": b"q8b-ufs-lun"}
            with self.subTest(args=args, kernel=kernel), \
                    patch.object(builder, "read_efi_file", side_effect=lambda esp, name: files[name]):
                self.assertEqual(builder.supports_ufs_esp(Path("esp.img")), expected)


class SlotMediaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.enterClassContext(patch.object(sys, "path", [str(SCRIPTS / "lib"), str(SCRIPTS / "50-verify"), *sys.path]))
        root = Path(cls.enterClassContext(tempfile.TemporaryDirectory()))
        fixture = resident.Release()
        fixture.release = root / "original"
        policy = resident.release_verify.policy
        with patch.object(policy, "NVME_MARKERS", (*policy.NVME_MARKERS, b"q8b-slot\0", b"Q8B UFS layout v3: lun0=")):
            cls.esp, pins = fixture.build_resident_esp("auto")
        cls.enterClassContext(patch.dict(slots.VERIFIER["USB_BLOBS"], pins))
        cls.manager = root / "QcomMacosSlotStart.efi"
        cls.manager.write_bytes(simulated_manager())
        header, _ = shngroot.layout(fixture.roots[0])
        cls.contents = header + b"System".ljust(usb.BLOCK, b"\0")
        build = hashlib.sha256(cls.contents).hexdigest()
        index = hashlib.sha256(bytes.fromhex(build)).hexdigest()
        cls.loader = root / "loader"
        cls.loader.write_bytes(firmware(index, ufs=True))
        # Keep the production sizes of BOOT.IMG and both slots. Only System and its pins shrink.
        cls.enterClassContext(patch.multiple(usb, SYSTEM_SIZE=len(cls.contents), SYSTEM_SHA=build,
                                             SYSTEM_INDEX=index))
        cls.enterClassContext(patch.multiple(media, SYSTEM_BYTES=usb.SYSTEM_SIZE, IMAGE_SHA256=build, INDEX_BYTES=32,
                                             SYSTEM_INDEX_SHA256=index))
        cls.enterClassContext(patch.multiple(builder, SYSTEM_INDEX_SHA256=index, IMAGE_SHA256=build, INDEX_BYTES=32,
                                             SYSTEM_BYTES=usb.SYSTEM_SIZE,
                                             make_image=partial(media.make_image, expected_sha256=build)))
        cls.enterClassContext(patch.object(kit, "SYSTEM_INDEX_SHA256", index))
        cls.enterClassContext(patch.multiple(slots, BUILD=bytes.fromhex(build),
                                             build_slot_esp=partial(slots.build_slot_esp, build=bytes.fromhex(build))))

    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.out = self.root / "release"
        self.image = self.out / usb.RECOVERY_IMAGES["rescue"]
        self.system = self.root / shngroot.IMAGE
        self.system.write_bytes(self.contents)
        paths = (self.system, self.esp, self.esp.with_suffix(".json"))
        self.verify = Mock(return_value={path: _revision(path) for path in paths})
        modules = {"build-recovery-kit.py": dict(vars(kit), verify_release=self.verify),
                   "install-nvme.py": vars(installer)}
        self.enterContext(patch.object(builder, "runpy", SimpleNamespace(run_path=lambda path: modules[Path(path).name])))
        self.enterContext(patch.object(installer, "runpy", SimpleNamespace(run_path=lambda path: slots.VERIFIER)))

    def publish(self, kind, *options, dual=True, raw=True):
        self.image = self.out / usb.RECOVERY_IMAGES[kind]
        argv = ["builder", kind, "--loader", self.loader, "--esp", self.esp, "--out", self.out, *options]
        if raw:
            argv.extend(["--system", self.system])
        else:
            self.assertFalse(self.system.exists())
        if dual:
            argv.extend(["--boot-version", VERSION, "--manager", self.manager])
        with patch.object(sys, "argv", list(map(str, argv))), redirect_stdout(io.StringIO()):
            builder.main()
        if raw:
            self.verify.assert_called_once_with(self.system, self.esp)
        else:
            self.verify.assert_not_called()
        expected = {self.image.name, usb.MANIFEST, usb.SUMS}
        if kind == "install":
            expected.add(media.INDEX)
            self.assertEqual((self.out / media.INDEX).read_bytes(), bytes.fromhex(usb.SYSTEM_SHA))
        self.assertEqual({p.name for p in self.out.iterdir()}, expected)
        info = json.loads((self.out / usb.MANIFEST).read_bytes())
        self.assertEqual(info["pins"].keys(), info["offsets"].keys())
        self.assertEqual(info["boot_sha256"], info["pins"]["Q8B/BOOT.IMG"])
        return info

    def test_rescue_index_and_standalone_verification(self):
        source = self.root / media.INDEX
        source.write_bytes(bytes.fromhex(usb.SYSTEM_SHA))
        self.system.unlink()
        info = self.publish("rescue", "--source", source, raw=False)
        self.assertEqual(info["boot_version"], VERSION)
        self.assertEqual(info["installation_target"], "J3 NVMe")
        self.assertNotEqual(info["boot_sha256"], sha(self.esp))
        with self.image.open("rb") as stream:
            files = usb._fat_files(stream, info)
            self.assertEqual(files[INDEX][1], 80)
            self.assertEqual(files[UPDATE][1], 192 << 20)
            index = usb._read(stream, *files[INDEX])
            header = usb._read(stream, *files["Q8B/MEDIA.BIN"])
            self.assertEqual(header[:8], b"Q8BMED02")
            self.assertEqual(header[-32:], hashlib.sha256(header[:-32] + hashlib.sha256(index).digest()).digest())
            self.assertEqual(struct.unpack("<8sQ32s32s", index),
                             (b"Q8BUPD01", VERSION, bytes.fromhex(info["pins"][UPDATE]),
                              hashlib.sha256(usb._read(stream, *files["Q8B/BOOT.IDX"])).digest()))
            slot = files["Q8B/BOOT.IMG"][0] + 1081344
            for pos in range(0, 192 << 20, usb.CHUNK):
                self.assertTrue(usb._read(stream, slot + pos, usb.CHUNK) ==
                                usb._read(stream, files[UPDATE][0] + pos, usb.CHUNK))
        with patch.object(usb, "inventory") as probe, redirect_stdout(io.StringIO()) as output:
            self.assertEqual(usb.main(["--release", str(self.out), "--verify-only"]), 0)
            probe.assert_not_called()
        self.assertIn(f"boot_version={VERSION}", output.getvalue())
        receipts(self.out, dict(info, installation_target=usb.UNIVERSAL_TARGET))
        with self.assertRaisesRegex(ValueError, "installation target"), usb.open_release(self.out):
            self.fail("Accepted universal dual-slot media")
        for key in ("pins", "boot_version"):
            receipts(self.out, {k: v for k, v in info.items() if k != key})
            with self.subTest(missing=key), self.assertRaises(ValueError), usb.open_release(self.out):
                self.fail("Unversioned or unpinned update")
        for version in (True, 0, VERSION + 1, VERSION - 1):
            receipts(self.out, dict(info, boot_version=version))
            with self.subTest(version=version), self.assertRaises(ValueError), usb.open_release(self.out):
                self.fail("Wrong update version")
        for name in info["pins"]:
            pins = dict(info["pins"])
            del pins[name]
            receipts(self.out, dict(info, pins=pins))
            with self.subTest(name=name), self.assertRaisesRegex(ValueError, "pins"), usb.open_release(self.out):
                self.fail("Missing payload pin")
        receipts(self.out, info)
        for pos in (0, 8, 16, 48):
            with self.subTest(pos=pos), flip(self.image, files[INDEX][0] + pos), \
                    self.assertRaisesRegex(ValueError, "SLOTS.IDX"), usb.open_release(self.out):
                self.fail("Bad slot receipt")
        with flip(self.image, files[UPDATE][0] + files[UPDATE][1] - 1):
            receipts(self.out, dict(info, sha256=sha(self.image)))
            with self.assertRaisesRegex(ValueError, "UPDATE.BIN"), usb.open_release(self.out):
                self.fail("Modified update tail with resealed image")
        # A separately valid update must still match the actual SLOT0.BIN in BOOT.IMG.
        with self.image.open("r+b") as stream:
            stream.seek(files[UPDATE][0] + 16)
            stream.write(struct.pack("<Q", VERSION - 1))
            stream.seek(files[UPDATE][0])
            updated = _digest(stream, files[UPDATE][1])
            index = struct.pack("<8sQ32s32s", b"Q8BUPD01", VERSION - 1, bytes.fromhex(updated), index[48:])
            stream.seek(files[INDEX][0])
            stream.write(index)
        info["pins"].update({UPDATE: updated, INDEX: hashlib.sha256(index).hexdigest()})
        receipts(self.out, dict(info, boot_version=VERSION - 1, sha256=sha(self.image)))
        with self.assertRaisesRegex(ValueError, "media header"), usb.open_release(self.out):
            self.fail("Replaced slot index was not bound to the media header")
        with self.image.open("r+b") as stream:
            header = header[:-32] + hashlib.sha256(header[:-32] + hashlib.sha256(index).digest()).digest()
            stream.seek(files["Q8B/MEDIA.BIN"][0])
            stream.write(header)
        info["pins"]["Q8B/MEDIA.BIN"] = hashlib.sha256(header).hexdigest()
        receipts(self.out, dict(info, boot_version=VERSION - 1, sha256=sha(self.image)))
        with self.assertRaisesRegex(ValueError, "SLOT0.BIN"), usb.open_release(self.out):
            self.fail("Mismatched update with valid indexes and payload pins")

    def test_install_with_board_runtime(self):
        runtime = self.root / "runtime"
        runtime.mkdir()
        files = {}
        for name in media.RUNTIME_FILES:
            path = runtime / name
            path.write_bytes(name.encode("ascii"))
            files[name] = dict(bytes=path.stat().st_size, sha256=sha(path))
        receipt = dict(format="q8b-recovery-runtime-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                       template_sha256=usb.TEMPLATE_SHA, files=files)
        (runtime / "runtime.json").write_text(json.dumps(receipt))
        source = self.root / "system.simg.xz"
        index = sparse.pack(self.system, source, usb.SYSTEM_SHA, workers=1)
        source.with_suffix(".json").write_text(json.dumps(index))
        self.system.unlink()
        info = self.publish("install", "--runtime", runtime, "--source", source, raw=False)
        self.assertEqual(info["pins"]["Q8B/SYSTEM00.BIN"], usb.SYSTEM_SHA)
        with usb.open_release(self.out) as release:
            self.assertEqual(release.metadata, info)

    def test_index_requires_rescue_and_the_pinned_release(self):
        source = self.root / media.INDEX
        self.system.unlink()
        for kind, data, message in (("install", bytes.fromhex(usb.SYSTEM_SHA), "only valid for rescue"),
                                    ("rescue", bytes(32), "Wrong system release index")):
            source.write_bytes(data)
            with self.subTest(kind=kind), redirect_stderr(io.StringIO()) as errors, self.assertRaises(SystemExit):
                self.publish(kind, "--source", source, raw=False, dual=False)
            self.assertIn(message, errors.getvalue())
            self.assertFalse(self.out.exists())

    def test_segments_must_match_signed_header_and_entire_system(self):
        source = self.root / "segments"
        source.mkdir()
        self.system.unlink()
        self.out.mkdir()
        self.image.write_bytes(b"previous")
        for pos, message in ((0, "System range SHA-256"), (-1, "SHNGROOT size or SHA-256")):
            damaged = bytearray(self.contents)
            damaged[pos] ^= 1
            (source / "SYSTEM00.BIN").write_bytes(damaged)
            with self.subTest(pos=pos), redirect_stderr(io.StringIO()) as errors, self.assertRaises(SystemExit):
                self.publish("rescue", "--source", source, raw=False, dual=False)
            self.assertIn(message, errors.getvalue())
            self.assertEqual(self.image.read_bytes(), b"previous")

    def test_source_only_rejects_extra_esp_files_before_slot_conversion(self):
        source = self.root / media.INDEX
        source.write_bytes(bytes.fromhex(usb.SYSTEM_SHA))
        self.system.unlink()
        with patch.object(kit, "run_mtools", return_value="::/EFI/Q8B/PRIVATE.LOG\n"), \
                patch.object(slots, "build_slot_esp") as convert, redirect_stderr(io.StringIO()) as errors, \
                self.assertRaises(SystemExit):
            self.publish("rescue", "--source", source, raw=False)
        self.assertIn("Unexpected files", errors.getvalue())
        convert.assert_not_called()
        self.assertFalse(self.out.exists())

    def test_legacy_rescue_without_pins(self):
        self.loader = self.root / "old.efi"
        self.loader.write_bytes(firmware(usb.SYSTEM_INDEX) + b"Q8BMED03 UFS LUN 0")
        info = self.publish("rescue", dual=False)
        self.assertEqual(info["installation_target"], "J3 NVMe")
        self.assertNotIn("boot_version", info)
        self.assertTrue({UPDATE, INDEX}.isdisjoint(info["offsets"]))
        self.assertEqual(info["boot_sha256"], sha(self.esp))
        del info["pins"]
        receipts(self.out, info)
        with usb.open_release(self.out) as release:
            self.assertEqual(release.metadata, info)

    def test_universal_rescue_and_usb_preview(self):
        info = self.publish("rescue", "--require-ufs", dual=False)
        self.assertEqual(info["installation_target"], "UFS LUN 0 + J3 NVMe")
        with patch.object(usb, "inventory", return_value=[]) as probe, redirect_stdout(io.StringIO()) as output:
            self.assertEqual(usb.main(["--release", str(self.out), "--verify-only"]), 0)
            probe.assert_not_called()
            self.assertEqual(usb.main(["--release", str(self.out), "--dry-run"]), 0)
        self.assertEqual(output.getvalue().count("UFS LUN 0 + J3 NVMe"), 2)

    def test_require_ufs_rejects_legacy_firmware_before_writing_image(self):
        self.loader = self.root / "old.efi"
        self.loader.write_bytes(firmware(usb.SYSTEM_INDEX))
        with patch.object(media, "write_image") as write, redirect_stderr(io.StringIO()) as error, \
                self.assertRaises(SystemExit):
            self.publish("rescue", "--require-ufs", dual=False)
        self.assertIn(media.UFS_REQUIREMENT, error.getvalue())
        write.assert_not_called()
        self.assertFalse(self.out.exists())

    def test_reject_original_before_slot_conversion(self):
        source = self.root / media.INDEX
        source.write_bytes(bytes.fromhex(usb.SYSTEM_SHA))
        self.verify.side_effect = ValueError("Invalid original ESP")
        with patch.object(slots, "build_slot_esp") as convert, redirect_stderr(io.StringIO()), \
                self.assertRaises(SystemExit):
            self.publish("rescue", "--source", source)
        self.verify.assert_called_once_with(self.system, self.esp)
        convert.assert_not_called()
        self.assertFalse(self.out.exists())

    def test_qbh1_only_kernel_cannot_replace_a_previous_release(self):
        parts = slots._release(self.esp)
        parts["kernel.macho"] = parts["kernel.macho"].replace(b"q8b-slot", b"old-slot")
        self.out.mkdir()
        self.image.write_bytes(b"previous")
        with patch.object(slots, "_release", return_value=parts), redirect_stderr(io.StringIO()) as errors, \
                self.assertRaises(SystemExit):
            self.publish("rescue")
        self.assertIn("QBR1", errors.getvalue())
        self.assertEqual(self.image.read_bytes(), b"previous")
        self.assertCountEqual(self.root.iterdir(), [self.out, self.system])


if __name__ == "__main__":
    unittest.main()
