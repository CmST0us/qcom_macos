"""Exercise stage and FAT publication with isolated, synthetic inputs."""
from contextlib import redirect_stdout
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch

from test_artifact_publish import interrupt_after, snapshot
from test_resident_package_policy import assert_stage_preserved
import mk_esp_image as esp
import stage_payload as stage


class StageEspTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.stage = self.root / "stage"
        self.image = self.root / "images" / "custom.fat"
        self.metadata = self.image.with_suffix(".json")
        self.kernel = self.root / "kernel"
        self.kernel.write_bytes(b"first kernel")
        for name in ("policy", "trust", "seed", "QcomMacosStart.efi", "DarwinBoot.efi", "QcomMacosFastboot.efi"):
            (self.root / name).write_bytes(name.encode())
        self.enterContext(redirect_stdout(io.StringIO()))
        board = {"payload": {"adt": {"packed_data_ramdisk": True}}}
        self.enterContext(patch.object(stage.config, "Context", return_value=Mock(board=board)))
        self.enterContext(patch.object(stage.devicetree, "compile_hardware", return_value=b"dtb"))
        self.generate = self.enterContext(patch.object(stage.devicetree, "generate"))

    def payload(self, *, data=False, mode="auto"):
        args = ["stage_payload.py", "--profile", "smp", "--boot-mode", mode,
                "--boot-args", "native-ufs-coherent=0", "--kernel", str(self.kernel),
                "--vroot", str(self.root / "policy"), "--trust-cache", str(self.root / "trust"),
                "--out-dir", str(self.stage), "--unixnu-out", str(self.root / "unixnu")]
        keys = ["TrustCache", "RootPolicies"]
        if data:
            args.extend(("--data-ramdisk", str(self.root / "seed")))
            keys.append("PackedRAMDisk")
        node = stage.devicetree.node
        memory = node("memory-map", [(key, bytes(16)) for key in keys])
        self.generate.return_value = node("tree", children=[node("chosen", children=[memory])])
        with patch.object(sys, "argv", args):
            self.assertEqual(stage.main(), 0)
        return json.loads((self.stage / "manifest.json").read_bytes())

    def build_image(self):
        config = stage.REPO_ROOT / "configs/radxa_q8b_macos27_edl_standalone_defconfig"
        cfg = dict(esp.image_config(config, 0), QCOM_MACOS_ESP_SIZE_MIB="40")
        args = ["mk_esp_image.py", "--config", str(config), "--firmware-dir", str(self.root),
                "--stage-dir", str(self.stage), "--out", str(self.image)]
        with patch.object(esp, "image_config", return_value=cfg), patch.object(sys, "argv", args):
            self.assertEqual(esp.main(), 0)
        meta = json.loads(self.metadata.read_bytes())
        self.assertEqual(meta["image"], self.image.name)
        self.assertEqual(meta["sha256"], esp.sha256_file(self.image))
        self.assertEqual(meta["bytes"], self.image.stat().st_size)
        self.assertEqual(meta["fat_bps"], 512)
        return meta

    def test_interrupted_stage_and_bad_receipt_preserve_last_success(self):
        with patch.object(stage.json, "dumps", side_effect=OSError("full")), self.assertRaises(OSError):
            self.payload()
        self.assertFalse(self.stage.exists())
        previous = self.payload(data=True)
        self.kernel.write_bytes(b"new kernel")
        with patch.object(stage.devicetree, "generate", side_effect=KeyboardInterrupt), self.assertRaises(KeyboardInterrupt):
            self.payload(mode="oneshot")
        assert_stage_preserved(self, self.stage, previous)
        write = Path.write_bytes

        def truncate(path, data, **kwargs):
            return write(path, b"{" if path.name == "manifest.json" else data, **kwargs)

        with patch.object(Path, "write_bytes", truncate), self.assertRaisesRegex(OSError, "readback"):
            self.payload()
        assert_stage_preserved(self, self.stage, previous)
        self.kernel.unlink()
        with self.assertRaisesRegex(SystemExit, "missing kernel"):
            self.payload()
        assert_stage_preserved(self, self.stage, previous)
        self.assertFalse(list(self.root.glob(".publish-*")))

    def test_stage_retires_only_omitted_sidecars_and_rolls_back_links(self):
        self.payload(data=True, mode="oneshot")
        (self.stage / "kernel.macho.gpuaddon").symlink_to("../missing")
        (self.stage / "kernel.macho.trustcache.json").symlink_to("../policy")
        (self.stage / "notes").write_bytes(b"keep")
        kernel = self.stage / "kernel.macho"
        kernel.unlink()
        kernel.symlink_to("../kernel")
        old = snapshot(self.stage)
        with interrupt_after(self.stage / "manifest.json"), self.assertRaises(KeyboardInterrupt):
            self.payload()
        self.assertEqual(snapshot(self.stage), old)
        self.kernel.write_bytes(b"next")
        staged = self.payload()
        self.assertEqual(set(snapshot(self.stage)), {*staged["files"], "manifest.json", "notes"})
        self.assertEqual((self.stage / "notes").read_bytes(), b"keep")
        self.assertEqual((self.root / "policy").read_bytes(), b"policy")
        self.assertFalse(kernel.is_symlink())
        self.assertEqual(kernel.read_bytes(), b"next")
        self.assertFalse(list(self.root.glob(".publish-*")))

    def test_stage_and_esp_refuse_linked_output_directories(self):
        self.stage.symlink_to(".")
        with self.assertRaisesRegex(SystemExit, "symlink"):
            self.payload()
        self.image.parent.symlink_to("missing")
        with self.assertRaisesRegex(SystemExit, "symlink"):
            self.build_image()
        self.assertFalse((self.root / "missing").exists())
        self.assertFalse((self.root / "manifest.json").exists())

    def test_esp_rejects_bad_manifest_and_stale_or_linked_payloads_before_formatting(self):
        manifest = self.payload()
        receipt = self.stage / "manifest.json"
        self.image.parent.mkdir()
        self.image.write_bytes(b"previous image")
        self.metadata.write_text("previous metadata")
        old = snapshot(self.image.parent)
        with patch.object(esp, "run_mtools") as mtools:
            receipt.unlink()
            with self.assertRaisesRegex(SystemExit, "manifest"):
                self.build_image()
            receipt.symlink_to("../missing")
            with self.assertRaisesRegex(SystemExit, "manifest"):
                self.build_image()
            receipt.unlink()
            for text in ("{", "{}", json.dumps(dict(manifest, files={})), json.dumps(dict(manifest, boot_mode="oneshot"))):
                receipt.write_text(text)
                with self.subTest(text=text), self.assertRaises(SystemExit):
                    self.build_image()
            receipt.write_text(json.dumps(manifest))
            extra = self.stage / "scratch-data.img"
            extra.write_bytes(b"stale")
            with self.assertRaisesRegex(SystemExit, "scratch-data"):
                self.build_image()
            extra.unlink()
            kernel = self.stage / "kernel.macho"
            kernel.write_bytes(b"other kernel")
            with self.assertRaisesRegex(SystemExit, "kernel.macho"):
                self.build_image()
            kernel.unlink()
            kernel.symlink_to("../kernel")
            with self.assertRaisesRegex(SystemExit, "kernel.macho"):
                self.build_image()
            mtools.assert_not_called()
        self.assertEqual(snapshot(self.image.parent), old)

    def test_interruption_during_file_replacement_restores_receipt_last(self):
        previous = self.payload()
        (self.stage / "notes").write_bytes(b"keep")
        self.kernel.write_bytes(b"next")
        replace = Path.replace

        def interrupt(source, target):
            result = replace(source, target)
            if target == self.stage / "kernel.macho":
                self.assertFalse((self.stage / "manifest.json").exists())
                raise KeyboardInterrupt
            return result

        with patch.object(Path, "replace", interrupt), self.assertRaises(KeyboardInterrupt):
            self.payload(data=True, mode="oneshot")
        self.assertEqual((self.stage / "notes").read_bytes(), b"keep")
        (self.stage / "notes").unlink()
        assert_stage_preserved(self, self.stage, previous)

    def test_esp_fat_and_metadata_failure_preserve_previous_pair(self):
        self.payload()
        with patch.object(esp, "run_mtools", side_effect=KeyboardInterrupt), self.assertRaises(KeyboardInterrupt):
            self.build_image()
        self.assertFalse(self.image.parent.exists())
        old = self.build_image()
        receipt = self.metadata.read_bytes()
        self.kernel.write_bytes(b"next kernel")
        self.payload()
        notes = self.image.parent / "notes"
        notes.write_bytes(b"keep")
        with interrupt_after(self.metadata), self.assertRaises(KeyboardInterrupt):
            self.build_image()
        self.assertEqual(esp.sha256_file(self.image), old["sha256"])
        self.assertEqual(self.metadata.read_bytes(), receipt)
        with patch.object(esp, "write_receipt", side_effect=OSError("full")), self.assertRaises(OSError):
            self.build_image()
        self.assertEqual(esp.sha256_file(self.image), old["sha256"])
        self.assertEqual(self.metadata.read_bytes(), receipt)
        self.assertNotEqual(self.build_image()["sha256"], old["sha256"])
        self.assertEqual(notes.read_bytes(), b"keep")
        self.assertEqual(set(self.image.parent.iterdir()), {self.image, self.metadata, notes})
        self.assertFalse(list(self.root.glob(".publish-*")))


if __name__ == "__main__":
    unittest.main()
