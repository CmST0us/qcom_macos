"""Compare portable Recovery media with the developer release and the USB reader."""
from contextlib import ExitStack, redirect_stdout
from functools import partial
import hashlib
import importlib
import io
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile


SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / name) for name in ("lib", "30-storage", "50-verify")] + sys.path):
    import installer_media
    import recovery_media as media
    import recovery_usb as usb
    import storage_kit
    from nvme_install import _revision
    from release_names import RECOVERY_IMAGES
    from test_recovery_usb import firmware
    builder = importlib.import_module("build-recovery-media")


class InstallerMediaTests(unittest.TestCase):
    def setUp(self):
        self.stack = ExitStack()
        self.addCleanup(self.stack.close)
        self.root = Path(self.stack.enter_context(tempfile.TemporaryDirectory()))
        self.out = self.root / "media"
        self.loader = self.root / "loader.efi"
        self.loader.write_bytes(firmware(ufs=True) + "--storage ufs --disk ".encode("utf-16le"))

    def test_minimal_from_standalone_pyz_preserves_install_image(self):
        self.out.mkdir()
        other = self.out / RECOVERY_IMAGES["install"]
        other.write_bytes(b"keep")
        package = self.root / storage_kit.KIT
        with zipfile.ZipFile(package, "x") as archive:
            for module in storage_kit.MODULES:
                archive.write(SCRIPTS / "lib" / (module + ".py"), module + ".py")
            archive.writestr("__main__.py", """\
from pathlib import Path
from installer_media import create
create("minimal", Path("media"), loader=Path("loader.efi"))
""")
        subprocess.run([sys.executable, "-I", "-B", "-S", package], cwd=self.root,
                       env=dict(os.environ, PATH=""), check=True)
        self.assertEqual(other.read_bytes(), b"keep")
        with usb.open_release(self.out) as release:
            self.assertEqual(release.metadata["image"], RECOVERY_IMAGES["minimal"])
            self.assertEqual(release.metadata["installation_target"], usb.UNIVERSAL_TARGET)
            self.assertEqual(set(release.metadata["pins"]), {usb.LOADER})

    def prepare_system(self):
        self.raw = self.root / "system.img"
        raw = b"System".ljust(4096, b"\0") + bytes(4096)
        self.raw.write_bytes(raw)
        digest = hashlib.sha256(raw).digest()
        self.table = self.root / media.INDEX
        self.table.write_bytes(digest)
        pin = hashlib.sha256(digest).hexdigest()
        self.stack.enter_context(patch.multiple(media, SYSTEM_BYTES=len(raw), INDEX_BYTES=len(digest),
                                                IMAGE_SHA256=digest.hex(), SYSTEM_INDEX_SHA256=pin))
        self.stack.enter_context(patch.multiple(usb, SYSTEM_SIZE=len(raw), SYSTEM_SHA=digest.hex(), SYSTEM_INDEX=pin))
        self.loader.write_bytes(firmware(pin, ufs=True))
        self.boot = self.root / "esp.img"
        with self.boot.open("xb") as esp:
            esp.truncate(media.BOOT_BYTES)

    def test_rescue_uses_only_the_installer_index_and_esp(self):
        self.prepare_system()
        self.raw.unlink()
        info = installer_media.create("rescue", self.out, loader=self.loader, boot=self.boot, system=self.table)
        self.assertEqual(info["data_mode"], "none")
        self.assertEqual(info["installation_target"], usb.UNIVERSAL_TARGET)
        with usb.open_release(self.out) as release:
            self.assertEqual(info, release.metadata)

    def prepare_install(self):
        self.prepare_system()
        self.directory = self.root / "runtime"
        self.directory.mkdir()
        contents = {name: name.encode("ascii") for name in media.RUNTIME_FILES}
        contents["KERNEL.BIN"] += b"\0q8b-ufs-lun"
        entries = bytearray()
        files = {}
        for name, data in contents.items():
            (self.directory / name).write_bytes(data)
            digest = hashlib.sha256(data).digest()
            entries.extend(struct.pack("<Q32s", len(data), digest))
            files[name] = dict(bytes=len(data), sha256=digest.hex())
        self.runtime = dict(format="q8b-recovery-runtime-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                            template_sha256=usb.TEMPLATE_SHA, workspace_uuid="fixture", files=files)
        (self.directory / "runtime.json").write_text(json.dumps(self.runtime, sort_keys=True))
        self.reset = self.root / "reset.efi"
        self.reset.write_bytes(b"MZ\0Q8BCableIndexV01" + self.table.read_bytes() + entries
                               + b"".join(contents.values()) + bytes(16))

    def install(self, system):
        return installer_media.create("install", self.out, loader=self.loader, boot=self.boot, system=system,
                                      reset=self.reset, runtime=self.runtime)

    def test_install_from_segments_matches_raw_developer_build(self):
        self.prepare_install()
        dev = self.root / "developer"
        args = SimpleNamespace(kind="install", out=dev, loader=self.loader, system=self.raw, source=None,
                               esp=self.boot, data_image=None, runtime=self.directory, require_ufs=True)
        kit = dict(check_recovery=lambda path, revision: None,
                   verify_release=lambda *paths: {path: _revision(path) for path in paths})
        with patch.object(builder.runpy, "run_path", return_value=kit), \
                patch.object(builder, "supports_ufs_esp", return_value=True), redirect_stdout(io.StringIO()), \
                patch.multiple(builder, INDEX_BYTES=media.INDEX_BYTES, SYSTEM_INDEX_SHA256=media.SYSTEM_INDEX_SHA256,
                               make_image=partial(media.make_image, expected_sha256=media.IMAGE_SHA256)):
            builder.build(args)
        self.assertEqual((dev / media.INDEX).read_bytes(), self.table.read_bytes())
        segments = self.root / "segments"
        segments.mkdir()
        self.raw.rename(segments / "SYSTEM00.BIN")
        self.table.unlink()
        info = self.install(segments)
        self.assertEqual(info["installation_target"], usb.UNIVERSAL_TARGET)
        self.assertEqual(info["runtime"], self.runtime)
        for name in (usb.MANIFEST, usb.SUMS):
            self.assertEqual((self.out / name).read_bytes(), (dev / name).read_bytes())
        with usb.open_release(self.out) as release:
            self.assertEqual(info, release.metadata)

    def test_raw_system_uses_the_same_installer_index(self):
        self.prepare_install()
        info = self.install(self.raw)
        self.assertEqual(info["pins"]["Q8B/" + media.INDEX], hashlib.sha256(self.table.read_bytes()).hexdigest())
        with usb.open_release(self.out) as release:
            self.assertEqual(info, release.metadata)

    def test_damaged_reset_or_raw_system_cannot_replace_an_existing_release(self):
        self.prepare_install()
        self.out.mkdir()
        previous = self.out / usb.MANIFEST
        previous.write_bytes(b"previous")
        app = self.reset.read_bytes()
        tree_digest = bytes.fromhex(self.runtime["files"]["TREE.ADT"]["sha256"])
        for original in (b"Q8BCableIndexV01", self.table.read_bytes(), tree_digest, b"SEED.DBR"):
            with self.subTest(original=original), self.assertRaises(ValueError):
                self.reset.write_bytes(app.replace(original, bytes(len(original)), 1))
                self.install(self.raw)
        self.reset.write_bytes(app)
        self.raw.write_bytes(bytes(self.raw.stat().st_size))
        with self.assertRaisesRegex(ValueError, "SHNGROOT size or SHA-256"):
            self.install(self.raw)
        self.assertEqual(list(self.out.iterdir()), [previous])
        self.assertEqual(previous.read_bytes(), b"previous")


if __name__ == "__main__":
    unittest.main()
