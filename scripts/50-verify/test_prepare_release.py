"""Regression coverage for a clean checkout and a partially populated release cache."""
import hashlib
import importlib.util
from pathlib import Path
import sys
import tempfile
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

    def test_tcp_inputs_are_independent_of_the_edl_programmer(self):
        edl = prepare.board_files()
        tcp = prepare.board_files("tcp")
        self.assertEqual(set(edl) - set(tcp), {Path("q8b-261015") / prepare.LOADER})
        self.assertEqual({name: edl[name] for name in tcp}, tcp)
        self.assertEqual(prepare.board_files("cable"), edl)
        self.assertIn(Path("q8b-ax210/ibt-0041-0041.sfi"), tcp)
        self.assertIn(Path("q8b-ax210/ibt-0041-0041.ddc"), tcp)

if __name__ == "__main__":
    unittest.main()
