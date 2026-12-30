"""Regression coverage for a clean checkout and a partially populated release cache."""
import hashlib
import importlib.util
import os
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

SCRIPT = Path(__file__).resolve().parents[1] / "00-env/prepare_release.py"
spec = importlib.util.spec_from_file_location("prepare_release", SCRIPT)
prepare = importlib.util.module_from_spec(spec)
with patch.object(sys, "path", sys.path.copy()):
    spec.loader.exec_module(prepare)


class PrepareReleaseTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.source = self.root / "board inputs"
        self.source.mkdir()
        self.dl = self.root / "dl"
        self.pins = {"blob": hashlib.sha256(b"original").hexdigest()}

    def test_import_checks_copy_and_cache_and_never_replaces_existing_bytes(self):
        source = self.source / "blob"
        target = self.dl / "blob"
        with self.assertRaisesRegex(ValueError, "blob"):
            prepare.import_files(self.source, self.dl, self.pins)
        self.assertFalse(self.dl.exists())
        source.write_bytes(b"wrong")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            prepare.import_files(self.source, self.dl, self.pins)
        self.assertEqual(list(self.dl.iterdir()), [])
        source.write_bytes(b"original")
        prepare.import_files(self.source, self.dl, self.pins)
        self.assertFalse(target.samefile(source))
        source.unlink()
        prepare.import_files(self.source, self.dl, self.pins)
        target.write_bytes(b"edited")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            prepare.import_files(self.source, self.dl, self.pins)
        self.assertEqual(target.read_bytes(), b"edited")

    def test_redirected_subdirectory_does_not_receive_firmware(self):
        self.dl.mkdir()
        (self.dl / "video").symlink_to(self.root)
        (self.source / "video").mkdir()
        (self.source / "video/blob").write_bytes(b"original")
        with self.assertRaisesRegex(ValueError, "redirected"):
            prepare.import_files(self.source, self.dl, {"video/blob": self.pins["blob"]})
        self.assertFalse((self.root / "blob").exists())

    def test_download_and_container_use_the_same_verified_archive(self):
        dockerfile = (prepare.ROOT / "docker/Dockerfile").read_text()
        self.assertIn(prepare.EDL_URL, dockerfile)
        self.assertTrue(prepare.EDL_URL.endswith("/v1.6.0/edl-ng-dist.zip"))
        self.assertIn(prepare.ARCHIVE, dockerfile)
        self.assertIn(prepare.TOOL_PINS[prepare.ARCHIVE], dockerfile)
        self.enterContext(patch.object(prepare, "ROOT", self.root))
        self.enterContext(patch.dict(prepare.TOOL_PINS, {prepare.ARCHIVE: self.pins["blob"]}))
        def download(command, *, check):
            self.assertEqual(command[-1], prepare.EDL_URL)
            Path(command[command.index("-o") + 1]).write_bytes(payload)

        self.enterContext(patch.object(prepare.subprocess, "run", side_effect=download))
        payload = b"truncated"
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            prepare.prepare_edl()
        self.assertEqual(list((self.root / "docker/vendor").iterdir()), [])
        payload = b"original"
        prepare.prepare_edl()
        with patch.object(prepare.subprocess, "run", side_effect=AssertionError("unexpected network access")):
            prepare.prepare_edl()

    def test_orphaned_expanded_seed_never_generates_a_new_base(self):
        directory = self.dl / "q8b-install"
        directory.mkdir(parents=True)
        with patch.object(prepare.subprocess, "run", side_effect=AssertionError("unexpected new seed")):
            for name in ("data.dbr", "data.dbr.json"):
                (directory / name).touch()
                with self.assertRaisesRegex(ValueError, "基础模板"):
                    prepare.prepare_seed(self.dl)
                (directory / name).unlink()

    def test_fresh_seed_excludes_trial_settings_and_retry_keeps_identity(self):
        seed = self.dl / "q8b-data-seed/data.dbr"
        trial = {"Q8B_DATA_RAMDISK": "trial", "Q8B_LAB_USER": "fixture", "Q8B_DATA_GIB": "1"}
        self.dl.mkdir()

        def create(command, *, env, check):
            self.assertEqual(command, ["bash", "scripts/30-storage/make-data-seed.sh"])
            self.assertFalse(trial.keys() & env.keys())
            self.assertEqual(env["Q8B_DL_DIR"], str(self.dl))
            seed.write_bytes(b"template")

        def read_seed(path):
            self.assertEqual(path.read_bytes(), b"template")
            return SimpleNamespace(size=10 * 1024**3, sha256="digest", volume="uuid"), []

        self.enterContext(patch.dict(os.environ, trial))
        self.enterContext(patch.object(prepare.runpy, "run_path", return_value={"read_seed": read_seed}))
        with patch.object(prepare.subprocess, "run", side_effect=create) as writer:
            prepare.prepare_seed(self.dl)
            prepare.prepare_seed(self.dl)
            writer.assert_called_once()


if __name__ == "__main__":
    unittest.main()
