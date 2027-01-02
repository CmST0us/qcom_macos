"""Compare the local SHNGROOT assembler with the pinned UniXNU writer on tiny raw disks."""
from contextlib import ExitStack, redirect_stdout
from dataclasses import asdict, replace
import filecmp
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
import installer_system  # noqa: E402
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
            raw = b"".join(bytes([i + n]) * 4096 for n in range(i)) + bytes([i]) * 512
            (self.images / (name + ".raw")).write_bytes(raw)
            table = b"".join(hashlib.sha256(raw[n:n + 4096]).digest() for n in range(0, len(raw), 4096))
            self.tables[name] = table
            digest = hashlib.sha256(raw).hexdigest()
            pins[name.lower() + "_image_sha256"] = digest
            specs.append(dict(name=name, component="component-" + name))
            windows.append(shngroot.Window(name, len(raw), digest, hashlib.sha256(table).hexdigest()))
        self.windows = windows
        self.sources = {name: self.images / (name + ".raw") for name in reversed(shngroot.WINDOWS)}
        self.destination = self.base / "staged.img"
        profile = dict(userdata=dict(windows=specs), root=pins)
        stack.enter_context(patch.object(build, "inputs", return_value=(profile, windows, {})))
        stack.enter_context(patch.object(build.ipsw, "Ipsw", side_effect=AssertionError("IPSW access")))
        stack.enter_context(patch("subprocess.Popen", side_effect=AssertionError("device or shell access")))
        stack.enter_context(patch.object(shngroot, "ROOT_BLOCKS", 7 * 256))
        self.header, _ = shngroot.layout(windows)
        digest = hashlib.sha256(self.header.ljust(shngroot.MIB, b"\0"))
        for name in shngroot.WINDOWS:
            digest.update((self.images / (name + ".raw")).read_bytes().ljust(shngroot.MIB, b"\0"))
        for table in self.tables.values():
            digest.update(table.ljust(shngroot.MIB, b"\0"))
        stack.enter_context(patch.object(shngroot, "IMAGE_SHA256", digest.hexdigest()))
        self.cache = self.base / "cache"
        stack.enter_context(patch.object(installer_system, "cache_directory", return_value=self.cache))
        profile = dict(url="https://updates.cdn-apple.com/example.ipsw",
                       images=[dict(asdict(window), filename=window.name + ".raw") for window in windows])
        self.info = dict(system=dict(ipsw=profile, sha256=shngroot.IMAGE_SHA256, bytes=7 * shngroot.MIB))

    def invoke(self, target, name, tables=None, verify=False):
        out = self.base / name
        build.build(SimpleNamespace(target=target, input_dir=self.images, out_dir=out,
                                    tables_dir=tables, verify_only=verify))
        return out

    def test_assemble_system_matches_upstream_byte_for_byte(self):
        expected = self.invoke("userdata", "reference") / shngroot.IMAGE
        messages = []
        with patch.object(shngroot, "CHUNK", 2 * shngroot.BLOCK):
            shngroot.assemble_system(self.sources, self.windows, self.destination, progress=messages.append)
        self.assertTrue(filecmp.cmp(self.destination, expected, shallow=False))
        self.assertTrue(any("SystemOS" in message for message in messages))
        self.assertEqual(set(self.base.iterdir()), {self.images, expected.parent, self.destination})

    def test_install_uses_one_local_assembly_and_reuses_the_raw_cache_offline(self):
        with patch.object(installer_system.installer_ipsw, "extract_images") as online:
            path = installer_system.prepare(self.images, self.info)
            self.assertEqual(path, installer_system.image_path(self.info))
            self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(), shngroot.IMAGE_SHA256)
            with patch.object(shngroot, "assemble_system") as assemble, patch.object(installer_system, "_matches") as scan:
                self.assertEqual(installer_system.prepare(installer_system.select(self.info), self.info), path)
                assemble.assert_not_called()
                scan.assert_not_called()
            online.assert_not_called()
            self.assertTrue(all(source.exists() for source in self.sources.values()))

    def test_download_uses_the_supplied_image_in_place_or_imports_to_a_chosen_directory(self):
        shngroot.assemble_system(self.sources, self.windows, self.destination)
        self.assertTrue(installer_system.prepare(self.destination, self.info).samefile(self.destination))
        self.assertFalse(self.cache.exists())
        target = installer_system.prepare(self.destination, self.info, output=self.cache)
        self.assertTrue(filecmp.cmp(self.destination, target, shallow=False))
        with self.destination.open("r+b") as stream:
            stream.seek(shngroot.MIB)
            stream.write(b"wrong")
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            installer_system.prepare(self.destination, self.info)

    def test_interrupted_local_assembly_keeps_existing_target_and_source_images(self):
        target = installer_system.image_path(self.info)
        target.parent.mkdir()
        target.write_bytes(b"previous")
        source = self.sources["App"]
        source.write_bytes(bytes(source.stat().st_size))
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            installer_system.prepare(self.images, self.info)
        self.assertEqual(target.read_bytes(), b"previous")
        self.assertTrue(all(item.exists() for item in self.sources.values()))
        self.assertEqual(list(self.cache.glob("*.img")), [target])

    def test_assemble_system_rejects_wrong_raw_bytes_and_length(self):
        path = self.sources["SystemOS"]
        raw = path.read_bytes()
        for data in (bytes(len(raw)), raw[:-512], raw + bytes(512)):
            with self.subTest(size=len(data)):
                path.write_bytes(data)
                with self.assertRaisesRegex(ValueError, "SystemOS"):
                    shngroot.assemble_system(self.sources, self.windows, self.destination)
                self.assertEqual(set(self.base.iterdir()), {self.images})

    def test_assemble_system_checks_table_and_image_digests(self):
        windows = self.windows.copy()
        windows[-1] = replace(windows[-1], table_sha256="0" * 64)
        with self.assertRaisesRegex(ValueError, r"App\.vroot"):
            shngroot.assemble_system(self.sources, windows, self.destination)
        self.assertEqual(set(self.base.iterdir()), {self.images})
        with patch.object(shngroot, "IMAGE_SHA256", "0" * 64), self.assertRaisesRegex(ValueError, "SHNGROOT"):
            shngroot.assemble_system(self.sources, self.windows, self.destination)
        self.assertEqual(set(self.base.iterdir()), {self.images})

    def test_assemble_system_cleans_up_on_interrupt(self):
        def interrupt(message):
            raise KeyboardInterrupt

        with self.assertRaises(KeyboardInterrupt):
            shngroot.assemble_system(self.sources, self.windows, self.destination, progress=interrupt)
        self.assertEqual(set(self.base.iterdir()), {self.images})

    def test_assemble_system_preserves_existing_file_and_symlink(self):
        self.destination.write_bytes(b"keep")
        link = self.base / "link.img"
        link.symlink_to(self.destination.name)
        for path in (self.destination, link):
            with self.subTest(path=path), self.assertRaises(FileExistsError):
                shngroot.assemble_system(self.sources, self.windows, path)
        self.assertTrue(link.is_symlink())
        self.assertEqual(self.destination.read_bytes(), b"keep")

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
