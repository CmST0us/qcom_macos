"""Exercise the portable installer without a board, platform SDK or access to USB."""
from contextlib import redirect_stdout
import hashlib
import importlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch
import zipfile

SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), str(SCRIPTS / "30-storage"), *sys.path]):
    import cable_fastboot
    import storage_edl
    import storage_kit as kit
    import ufs_sparse
    from recovery_content import SystemReader
    builder = importlib.import_module("build-storage-kit")


class KitTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.enterContext(redirect_stdout(io.StringIO()))
        self.archive = self.root / kit.KIT
        self.esp = b"clean EFI"
        self.index = hashlib.sha256(b"System").digest()
        self.pins = {name: hashlib.sha256(name.encode()).hexdigest() for name in kit.TOOL_PINS}
        self.enterContext(patch.multiple(kit, ESP_BYTES=len(self.esp), TOOL_PINS=self.pins,
                                         SYSTEM_INDEX=hashlib.sha256(self.index).hexdigest()))
        self.contents = {"esp.img": self.esp, kit.INDEX: self.index, kit.HANDOFF: b"boot delta",
                         "esp.json": json.dumps(dict(sha256=hashlib.sha256(self.esp).hexdigest())).encode(),
                         kit.RECEIVER: b"receiver", **{name: name.encode() for name in self.pins}}
        self.info = dict(format=kit.FORMAT, storage=list(kit.MEDIA), transports=["tcp", "edl", "cable"],
                         layout_version=3, system_build="26C5035r", data_mode="on-board",
                         system=dict(sha256=kit.IMAGE_SHA256, bytes=kit.SYSTEM_BYTES),
                         sha256={name: hashlib.sha256(data).hexdigest() for name, data in self.contents.items()})

    def bundle(self):
        with zipfile.ZipFile(self.archive, "w") as archive:
            archive.writestr("release.json", json.dumps(self.info))
            for name, data in self.contents.items():
                archive.writestr(name, data)

    def invoke(self, *words):
        kit.run(self.archive, kit.arguments(list(words)))

    def test_verify_distinguishes_a_standalone_zip_from_empty_disk_media(self):
        self.bundle()
        with redirect_stdout(io.StringIO()) as report:
            self.invoke("verify")
        self.assertIn("空盘首装还需要同版 System XZ", report.getvalue())

    def test_maintenance_uses_clean_efi_without_media_or_first_boot(self):
        del self.contents[kit.HANDOFF]
        self.bundle()

        def deploy(storage, action, **kwargs):
            self.assertEqual(kwargs["esp"].read_bytes(), self.esp)
            self.assertEqual(kwargs["digests"], self.index)
            self.assertIsNone(kwargs["system"])
            return dict(written_bytes=len(self.esp), read_bytes=0)

        with patch.object(kit, "_edl_tool", return_value=self.root / "edl"), \
                patch.object(storage_edl, "deploy", side_effect=deploy) as call:
            for storage in kit.MEDIA:
                for action in ("update", "repair"):
                    for transport in ("edl", "cable"):
                        self.invoke(action, "--storage", storage, "--transport", transport, "--yes")
                        self.assertEqual(call.call_args.args, (storage, action))

    def test_only_edl_can_reinstall_without_xz(self):
        # An explicit path must fail at the missing file, with a valid index.
        frames = len(range(0, kit.SYSTEM_BYTES, ufs_sparse.FRAME))
        segments = len(range(0, kit.SYSTEM_BYTES, ufs_sparse.CHUNK))
        self.info["system"].update(format=ufs_sparse.FORMAT, frame_bytes=ufs_sparse.FRAME,
                                   lengths=[100] * frames, segments=["00" * 32] * segments,
                                   compressed_bytes=frames * 100 + 80, header_bytes=80,
                                   compressed_sha256="01" * 32, records=frames, zero_bytes=0, crc32=0)
        self.bundle()
        with patch.object(kit, "materialize") as stage, patch.object(kit, "_edl_tool") as usb:
            for transport in ("cable", "tcp"):
                with self.assertRaisesRegex(ValueError, "simg.xz"):
                    self.invoke("install", "--storage", "ufs", "--transport", transport)
            with self.assertRaises(FileNotFoundError):
                self.invoke("--install", "--media", str(self.root / "missing.xz"), "--yes")
            stage.assert_not_called()
            self.invoke("--install")
            self.assertIsNone(stage.call_args.kwargs["session"])
            usb.assert_not_called()

    def test_wrong_index_or_changed_efi_fails_before_transport(self):
        self.contents[kit.INDEX] = bytes(len(self.index))
        self.bundle()
        with patch.object(kit, "_usb") as usb:
            with self.assertRaisesRegex(ValueError, "SYSTEM.IDX"):
                self.invoke("repair", "--storage", "ufs", "--yes")
            self.contents[kit.INDEX] = self.index
            self.contents["esp.img"] = bytes(len(self.esp))
            self.bundle()
            with self.assertRaisesRegex(ValueError, "esp.img"):
                self.invoke("install", "--storage", "nvme", "--yes")
            usb.assert_not_called()

    def test_tcp_plan_gets_exact_geometry_before_any_connection(self):
        self.bundle()
        with patch.object(kit, "build_storage_plan") as plan, patch.object(kit, "transfer") as network:
            for storage, sector, count in (("ufs", 4096, 16_777_239), ("nvme", 512, 1_000_215_216)):
                self.invoke("repair", "--storage", storage, "--tcp", "192.0.2.34",
                            "--disk", f"{sector}:{count}:" + "ab" * 32)
                layout, fingerprint = plan.call_args.args
                self.assertEqual((layout.medium.lower(), layout.backup_header_native_lba), (storage, count - 1))
                self.assertEqual(fingerprint, bytes.fromhex("ab" * 32))
                self.assertIsNone(plan.call_args.kwargs["system"])
            network.assert_not_called()

    def test_cable_streams_compressed_system_from_an_interrupted_batch(self):
        source = self.root / "system.img"
        piece = 4096
        raw = b"A" * piece + bytes(piece) + b"C" * piece
        source.write_bytes(raw)
        compressed = self.root / "system.xz"
        sha = hashlib.sha256(raw).hexdigest()
        index = ufs_sparse.pack(source, compressed, sha, workers=1)
        reader = SystemReader(compressed, size=len(raw), expected_sha256=sha, index=index)
        table = self.root / kit.INDEX
        table.write_bytes(b"".join(hashlib.sha256(raw[n:n + piece]).digest() for n in range(0, len(raw), piece)))
        sent = []

        def flash(_, files):
            sent.extend((name, path.read_bytes()) for name, path in files)

        with patch.multiple(cable_fastboot, CHUNK=piece, COUNT=3, SYSTEM_SIZE=len(raw)), \
                patch.object(cable_fastboot, "_connect"), patch.object(cable_fastboot, "_expect"), \
                patch.object(cable_fastboot, "_get", return_value="1"), \
                patch.object(cable_fastboot, "_flash", side_effect=flash), patch.object(cable_fastboot, "_run"):
            cable_fastboot.transfer(reader, table, storage="ufs", session="03" * 16)
        self.assertEqual(sent, [("q8b-0001", bytes(piece)), ("q8b-0002", b"C" * piece)])

    def test_mixed_recovery_and_portable_efi_cannot_share_a_release(self):
        (self.root / "qcom_macos-radxa_q8b-recovery_usb_writer.zip").write_bytes(b"writer")
        for kind in ("install", "minimal", "rescue"):
            folder = self.root / kind
            folder.mkdir()
            metadata = dict(kind=kind, installation_target=builder.UNIVERSAL_TARGET, layout_version=3,
                            system_build="26C5035r", data_mode="on-board" if kind == "install" else "none",
                            system_sha256=kit.IMAGE_SHA256, system_index_sha256=builder.SYSTEM_INDEX,
                            boot_sha256="old" if kind == "rescue" else "current", image=builder.RECOVERY_IMAGES[kind],
                            sha256="image", bytes=123)
            (folder / "release.json").write_text(json.dumps(metadata))
        with self.assertRaisesRegex(ValueError, "rescue"):
            builder.recovery_receipts(self.root, "current")


if __name__ == "__main__":
    unittest.main()
