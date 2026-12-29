"""Exercise the pinned UniXNU writer with tiny, local disk windows."""
from contextlib import ExitStack, redirect_stdout
import hashlib
import io
import json
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import extract_raw_windows as build  # noqa: E402
import shngroot  # noqa: E402


class RootBuild(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        stack.enter_context(redirect_stdout(io.StringIO()))
        self.base = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.images = self.base / "raw inputs"
        self.images.mkdir()
        specs, windows, pins = [], [], {}
        self.tables = {}
        for i, name in enumerate(shngroot.WINDOWS, 1):
            raw = bytes([i]) * (i * 4096 + 512)
            (self.images / (name + ".raw")).write_bytes(raw)
            table = b"".join(hashlib.sha256(raw[n:n + 4096]).digest() for n in range(0, len(raw), 4096))
            self.tables[name] = table
            digest = hashlib.sha256(raw).hexdigest()
            pins[name.lower() + "_image_sha256"] = digest
            specs.append(dict(name=name, component="component-" + name))
            windows.append(shngroot.Window(name, len(raw), digest, hashlib.sha256(table).hexdigest()))
        profile = dict(userdata=dict(windows=specs), root=pins)
        stack.enter_context(patch.object(build, "inputs", return_value=(profile, windows, {})))
        stack.enter_context(patch.object(build.ipsw, "Ipsw", side_effect=AssertionError("IPSW access")))
        stack.enter_context(patch("subprocess.Popen", side_effect=AssertionError("device or shell access")))
        full = SimpleNamespace(root_blocks=7 * 256, system_first=256, store_first=12 * 256)
        stack.enter_context(patch.object(shngroot, "FULL", full))
        self.header, _ = shngroot.layout(windows)
        digest = hashlib.sha256(self.header.ljust(shngroot.MIB, b"\0"))
        for name in shngroot.WINDOWS:
            digest.update((self.images / (name + ".raw")).read_bytes().ljust(shngroot.MIB, b"\0"))
        for table in self.tables.values():
            digest.update(table.ljust(shngroot.MIB, b"\0"))
        stack.enter_context(patch.object(shngroot, "IMAGE_SHA256", digest.hexdigest()))

    def invoke(self, target, name, tables=None, verify=False):
        out = self.base / name
        build.build(SimpleNamespace(target=target, input_dir=self.images, out_dir=out,
                                    tables_dir=tables, verify_only=verify))
        return out

    def test_upstream_six_entries_with_or_without_prepared_tables(self):
        self.images = self.invoke("windows", "extracted")
        tables = self.invoke("policies", "policy tables")
        for name, expected in self.tables.items():
            self.assertEqual((tables / name / "hashes.bin").read_bytes(), expected)
        for name, prepared in (("fresh", None), ("reuse", tables)):
            out = self.invoke("userdata", name, prepared)
            image = out / shngroot.IMAGE
            self.assertEqual(build.sha256_file(image), shngroot.IMAGE_SHA256)
            with image.open("rb") as stream:
                self.assertEqual(stream.read(4096), self.header)
            self.assertNotIn("flash_command", json.loads((out / shngroot.REPORT).read_bytes()))
            stamp = image.stat().st_mtime_ns
            self.invoke("userdata", name, verify=True)
            self.assertEqual(image.stat().st_mtime_ns, stamp)

    def test_mixed_policy_and_bad_raw_do_not_publish(self):
        tables = self.invoke("policies", "tables")
        path = tables / "App/hashes.bin"
        path.write_bytes(bytes(path.stat().st_size))
        with self.assertRaisesRegex(ValueError, "App.vroot"):
            self.invoke("userdata", "bad", tables)
        (self.images / "OS.raw").write_bytes(bytes(4608))
        with self.assertRaisesRegex(ValueError, "OS: raw window"):
            self.invoke("userdata", "bad")
        self.assertFalse((self.base / "bad").exists())
        self.assertFalse(list(self.base.glob(".q8b-root-*")))

    def test_existing_output_and_symlink_are_preserved(self):
        out = self.invoke("userdata", "old")
        image = out / shngroot.IMAGE
        image.write_bytes(b"keep")
        with self.assertRaises(ValueError):
            self.invoke("userdata", "old")
        (self.base / "link").symlink_to("old")
        with self.assertRaises(ValueError):
            self.invoke("userdata", "link")
        self.assertEqual(image.read_bytes(), b"keep")

    def test_competing_publication_wins(self):
        out = self.base / "winner"
        assemble = build.assemble

        def competing_publisher(*args):
            assemble(*args)
            out.mkdir()
            (out / shngroot.IMAGE).write_bytes(b"keep")

        with patch.object(build, "assemble", competing_publisher), self.assertRaises(OSError):
            self.invoke("userdata", "winner")
        self.assertEqual((out / shngroot.IMAGE).read_bytes(), b"keep")
        self.assertFalse((out / shngroot.REPORT).exists())
        self.assertFalse(list(self.base.glob(".q8b-root-*")))


if __name__ == "__main__":
    unittest.main()
