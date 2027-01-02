"""Exercise release and installer publication with small, isolated files."""
from contextlib import redirect_stdout
import hashlib
import importlib
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts" / name) for name in ("lib", "30-storage", "50-verify")]
import artifact_publish as publish  # noqa: E402
import legacy_ufs  # noqa: E402
import mk_edl_bundle as edl  # noqa: E402
from ufs_sparse import BLOCK, Media  # noqa: E402

kit = importlib.import_module("build-install-kit")
packer = importlib.import_module("pack-system")
verifier = importlib.import_module("verify-resident-release")


def snapshot(directory):
    return {p.name: p.readlink() if p.is_symlink() else p.read_bytes() for p in directory.iterdir()}


def interrupt_after(destination):
    replace = Path.replace

    def interrupted(source, target):
        result = replace(source, target)
        if target == destination:
            raise KeyboardInterrupt
        return result

    return patch.object(Path, "replace", interrupted)


class PublicationTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.work = Path(folder.name).resolve()
        self.release = self.work / "release" / "board"
        self.out = self.work / "install" / "board"
        self.esp = self.work / "esp.img"
        self.esp.write_bytes(b"E" * BLOCK)
        self.image = self.work / "userdata.img"
        self.image.write_bytes(b"U" * BLOCK)
        self.sha = edl.sha256_file(self.image)
        self.media = self.out / f"macos-system-{self.sha}.simg.xz"
        self.index = self.media.with_suffix(".json")
        self.zip = self.out / "QcomMacos-Installer.zip"

    def bundle(self, *flags):
        config = ROOT / "configs/radxa_q8b_macos27_edl_standalone_defconfig"
        small = dict(edl.image_config(config, 0), QCOM_MACOS_EFI_LAST_LBA="256")
        argv = ["mk_edl_bundle.py", "--config", str(config), "--esp-image", str(self.esp),
                "--userdata-image", str(self.image), "--out-dir", str(self.release), *flags]
        with patch.object(edl, "image_config", return_value=small), \
                patch.object(sys, "argv", argv), redirect_stdout(io.StringIO()):
            self.assertEqual(edl.main(), 0)

    def test_bundle_failure_before_first_publish_and_rebuild_preserves_link(self):
        with patch.object(edl.json, "dumps", side_effect=OSError("full")), self.assertRaises(OSError):
            self.bundle()
        self.assertFalse(self.release.exists())
        self.bundle()
        link = self.release / "userdata-root.img"
        self.assertEqual(os.readlink(link), os.path.relpath(self.image, self.release))
        self.assertTrue(link.samefile(self.image))
        old = snapshot(self.release)
        self.esp.write_bytes(b"N" * BLOCK)
        with patch.object(edl.json, "dumps", side_effect=KeyboardInterrupt), self.assertRaises(KeyboardInterrupt):
            self.bundle("--copy-userdata")
        self.assertEqual(snapshot(self.release), old)
        self.bundle("--copy-userdata")
        self.assertFalse(link.is_symlink())
        self.assertEqual(link.read_bytes(), self.image.read_bytes())
        info = json.loads((self.release / "build-info.json").read_bytes())
        self.assertFalse(info["userdata_linked"])
        self.assertEqual(info["sha256"], {name: edl.sha256_file(self.release / name) for name in info["sha256"]})
        self.assertEqual(list(self.release.parent.iterdir()), [self.release])

    def test_mounted_bundle_interrupt_after_final_rename_restores_old_symlink(self):
        self.bundle()
        old = snapshot(self.release)
        self.esp.write_bytes(b"N" * BLOCK)
        with patch.object(Path, "is_mount", return_value=True), patch.object(publish, "_exchange") as exchange, \
                interrupt_after(self.release / "build-info.json"), self.assertRaises(KeyboardInterrupt):
            self.bundle("--copy-userdata")
        exchange.assert_not_called()
        self.assertEqual(snapshot(self.release), old)
        self.bundle("--copy-userdata")
        self.assertEqual((self.release / "esp.img").read_bytes(), self.esp.read_bytes())

    def test_production_verifier_rejects_staged_bundle_before_exchange(self):
        self.bundle()
        old = snapshot(self.release)
        config = edl.image_config(verifier.LEGACY_CONFIG, 3)
        config["QCOM_MACOS_EFI_LAST_LBA"] = config["QCOM_MACOS_EFI_FIRST_LBA"]
        self.image.write_bytes(b"SHNGROOT".ljust(24, b"\0") + b"OS".ljust(BLOCK - 24, b"\0"))
        storage = legacy_ufs.FULL.store()
        meta = dict(image=self.esp.name, layout_version=edl.LAYOUT_VERSION, bytes=BLOCK, sectors_4k=1, mib=0,
                    sha256=edl.sha256_file(self.esp), usb_fastboot=True, boot_mode="auto", fat_bps=512,
                    flag_file="AUTO_BOOT.FLAG", has_data_ramdisk=False, native_graphics={},
                    storage=dict(storage, kernel_sha256="a" * 64))
        self.esp.with_suffix(".json").write_text(json.dumps(meta))

        def reject(staged):
            self.assertNotEqual(staged, self.release)
            self.assertEqual(snapshot(self.release), old)
            self.assertTrue((staged / "build-info.json").is_file())
            self.assertTrue((staged / "SHA256SUMS").is_file())
            self.assertFalse((staged / "userdata-root.img").is_symlink())
            raise ValueError("invalid staged release")

        with patch.object(edl, "image_config", return_value=config), patch.object(edl, "validate_adreno_esp"), \
                patch.object(edl, "write_install_files", return_value=[]), patch.object(edl, "TOOL_PINS", {}), \
                patch.object(legacy_ufs, "FULL", root_blocks=1) as layout, \
                patch.object(verifier, "verify_release", side_effect=reject), \
                self.assertRaisesRegex(ValueError, "invalid staged release"):
            layout.store.return_value = storage
            layout.partitions.return_value = []
            self.bundle("--usb-host", "--usb-fastboot", "--dpu", "3", "--video", "--data-image", str(self.image))
        self.assertEqual(snapshot(self.release), old)

    def test_media_index_failure_keeps_previous_pair(self):
        self.out.mkdir(parents=True)
        self.media.write_bytes(b"old")
        self.index.write_text("{")
        old = snapshot(self.out)
        with patch.object(packer, "ROOT_BLOCKS", 1), redirect_stdout(io.StringIO()):
            write = Path.write_bytes
            with patch.object(Path, "write_bytes", lambda path, data: write(path, b"{")), \
                    self.assertRaisesRegex(OSError, "readback"):
                packer.build(self.image, self.out, self.sha, 1)
            self.assertEqual(snapshot(self.out), old)
            packer.build(self.image, self.out, self.sha, 1)
            with patch.object(publish, "_workspace", side_effect=AssertionError("cache must be read only")):
                packer.build(self.image, self.out, self.sha, 1)
        Media(self.media, json.loads(self.index.read_bytes()), BLOCK, self.sha).verify()

    def test_fallback_failure_keeps_a_recoverable_backup(self):
        self.out.mkdir(parents=True)
        receipt = self.out / "receipt"
        receipt.write_text("old")
        with patch.object(publish, "_exchange", return_value=False), interrupt_after(receipt), \
                patch.object(Path, "rename", side_effect=OSError("restore failed")), \
                self.assertRaises(publish.RecoveryError) as error:
            with publish.publication(self.out, commit_last=("receipt",)) as staged:
                (staged / "receipt").write_text("new")
        previous = staged.parent / "previous"
        self.assertIn(str(previous), str(error.exception))
        self.assertEqual((previous / "receipt").read_text(), "old")

    def test_fallback_interruption_removes_files_new_to_a_shared_directory(self):
        self.out.mkdir(parents=True)
        (self.out / "notes").write_text("mine")
        with interrupt_after(self.out / "receipt"), self.assertRaises(KeyboardInterrupt):
            with publish.publication(self.out, commit_last=("receipt",)) as staged:
                (staged / "payload").write_text("new")
                (staged / "receipt").write_text("new")
        self.assertEqual(snapshot(self.out), {"notes": b"mine"})
        self.assertEqual(list(self.out.parent.iterdir()), [self.out])

    def installer(self, *, pack=True, failure=None):
        self.release.mkdir(parents=True, exist_ok=True)
        (self.release / "userdata-root.img").write_bytes(self.image.read_bytes())
        (self.release / "esp.img").write_bytes(self.esp.read_bytes())
        (self.release / "SHA256SUMS").write_text("fixture")
        data_image = self.release / kit.DATA_IMAGE
        data_image.write_bytes(b"test sparse image")
        info = dict(layout_version=3, sha256={"userdata-root.img": self.sha, kit.DATA_IMAGE: edl.sha256_file(data_image)})
        old = snapshot(self.out) if self.out.exists() else None

        def dry_run(command, *, check):
            self.assertTrue(check)
            self.assertIn("--install", command)
            self.assertIn("--dry-run", command)
            path = Path(command[command.index("--media") + 1])
            with zipfile.ZipFile(command[3]) as archive:
                self.assertIsNone(archive.testzip())
                self.assertEqual(archive.read("package/esp.img"), self.esp.read_bytes())
                self.assertEqual(archive.read("package/" + kit.DATA_IMAGE), data_image.read_bytes())
                index = json.loads(archive.read("package/system-index.json"))
            self.assertEqual(index["header_sha256"], self.sha)
            Media(path, index, BLOCK, self.sha).verify()
            self.assertEqual(snapshot(self.out) if self.out.exists() else None, old)
            if failure:
                raise failure

        with patch.object(verifier, "verify_release", return_value=(info, True)), \
                patch.object(kit, "PACKAGE_FILES", ("esp.img", "userdata-root.img", kit.DATA_IMAGE)), \
                patch.object(kit, "KIT_FILES", ()), patch.object(kit, "FULL", root_blocks=1), \
                patch.object(packer, "ROOT_BLOCKS", 1), patch.object(kit.subprocess, "run", dry_run), \
                redirect_stdout(io.StringIO()):
            kit.build(self.release, self.out, pack=pack)

    def test_kit_checks_media_before_publication_and_reuses_other_versions(self):
        self.installer()
        original = self.media.stat()
        with patch.object(packer, "pack", side_effect=AssertionError("unnecessary compression")):
            self.installer(pack=False)
            self.installer()
        self.assertTrue(os.path.samestat(original, self.media.stat()))
        self.assertNotIn("header_sha256", json.loads(self.index.read_bytes()))
        previous = snapshot(self.out)
        self.image.write_bytes(b"V" * BLOCK)
        self.sha = edl.sha256_file(self.image)
        with self.assertRaises(subprocess.CalledProcessError):
            self.installer(failure=subprocess.CalledProcessError(1, "dry run"))
        self.assertEqual(snapshot(self.out), previous)
        self.installer()
        self.assertTrue(os.path.samestat(original, self.media.stat()))
        self.assertEqual(self.index.read_bytes(), previous[self.index.name])
        new = self.out / f"macos-system-{self.sha}.simg.xz"
        self.assertEqual((self.out / "SHA256SUMS").read_text(),
                         f"{edl.sha256_file(self.zip)}  {self.zip.name}\n{edl.sha256_file(new)}  {new.name}\n")
        self.assertEqual(list(self.out.parent.iterdir()), [self.out])

    def test_kit_mixed_directory_rolls_back_every_file_without_hardlinks(self):
        self.installer()
        self.esp.write_bytes(b"N" * BLOCK)
        self.index.write_text("invalid")
        self.media.write_bytes(b"invalid")
        (self.out / "notes").write_text("mine")
        old = snapshot(self.out)
        with patch.object(os, "link", side_effect=OSError("unsupported")), \
                interrupt_after(self.out / "SHA256SUMS"), self.assertRaises(KeyboardInterrupt):
            self.installer()
        self.assertEqual(snapshot(self.out), old)
        self.installer()
        self.assertEqual((self.out / "notes").read_text(), "mine")
        Media(self.media, json.loads(self.index.read_bytes()), BLOCK, self.sha).verify()

    def test_kit_refuses_a_release_swapped_after_verification(self):
        self.installer()
        old = snapshot(self.out)
        add = kit.add

        def replace_root(archive, name, data):
            if name == "package/system-header.bin":
                self.image.replace(self.release / "userdata-root.img")
            add(archive, name, data)

        with patch.object(kit, "add", replace_root), self.assertRaisesRegex(ValueError, "image changed"):
            self.installer()
        self.assertEqual(snapshot(self.out), old)


if __name__ == "__main__":
    unittest.main()
