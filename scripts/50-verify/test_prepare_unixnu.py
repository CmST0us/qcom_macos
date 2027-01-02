"""Check UniXNU preparation with small local inputs and disposable workspaces."""
from contextlib import chdir
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch
from urllib.request import urlopen


SCRIPT = Path(__file__).resolve().parents[1] / "20-kernel/prepare_unixnu.py"
spec = importlib.util.spec_from_file_location("prepare_unixnu", SCRIPT)
prepare = importlib.util.module_from_spec(spec)
spec.loader.exec_module(prepare)


def write(path, content):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(content)
    return path


class XnuHeaderTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.previous = self.root / "previous/tree/.cache"
        self.downloads = self.root / "shared downloads %"
        self.out = self.root / "workspace/build/adreno/unixnu"
        self.work = self.out / "RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos"
        self.feed = self.root / "third_party/UniXNU/out/feeds/xnu"
        self.responses = {}
        indexes = {}
        for name, (tag, folder, _) in prepare.INDEXES.items():
            path = f"{folder}/API.h"
            url = f"https://example.invalid/{tag}/{path}"
            content = path.encode()
            blob = hashlib.sha1(f"blob {len(content)}\0".encode() + content).hexdigest()
            entries = [{"type": "file", "name": "API.h", "path": path, "sha": blob, "download_url": url}]
            data = (json.dumps(entries) + "\n").encode()
            indexes[name] = (tag, folder, hashlib.sha256(data).hexdigest())
            write(self.previous / "sources" / name, data)
            api = f"https://api.github.com/repos/apple-oss-distributions/xnu/contents/{folder}?ref={tag}"
            self.responses[api] = json.dumps(entries, indent=2).encode()
            if tag == prepare.TRUSTCACHE_TAG:
                self.responses[url] = content
                self.header = write(self.previous / "xnu-work" / path, content)
            else:
                write(self.feed / path, content)
        headers = {"API.h": hashlib.sha256(self.header.read_bytes()).hexdigest()}
        self.enterContext(patch.multiple(prepare, INDEXES=indexes, HEADERS=headers))
        self.fetch = self.enterContext(patch.object(prepare, "download", side_effect=self.responses.__getitem__))

    def test_offline_import_and_cold_tree(self):
        cache, _ = prepare.cache_headers(self.downloads, self.previous)
        self.previous.rename(self.root / "detached")
        unixnu = self.root / "third_party/UniXNU"
        (unixnu / "out/ipsw").mkdir()
        build = self.root / "workspace/build"
        build.parent.mkdir()
        (self.root / "external").mkdir()
        build.symlink_to("../external")
        prepare.prepare_workspace(unixnu, self.out, self.work, build / "data-boot/python",
                                  *prepare.cache_headers(self.downloads))
        self.fetch.assert_not_called()
        tree = self.work / "tree"
        (tree / "refer").mkdir()
        (tree / "refer/xnu").symlink_to(os.path.relpath(self.feed, tree.resolve() / "refer"))
        # UniXNU reads the indexes with tree as its working directory after replacing xnu-work.
        with chdir(tree):
            for name in prepare.INDEXES:
                self.assertEqual((cache / name).read_bytes(), (self.root / "detached/sources" / name).read_bytes())
                entry, = json.loads((Path(".cache/sources") / name).read_bytes())
                url = entry["download_url"]
                self.assertTrue(url.startswith("file:"))
                self.assertFalse(url.startswith("file:/"))
                with urlopen(url) as response:
                    self.assertEqual(response.read(), entry["path"].encode())

    def test_git_blob_mismatch_prevents_publication(self):
        target = self.root / "API.h"
        with self.assertRaisesRegex(ValueError, "Git blob mismatch"):
            prepare.cached_input(target, prepare.HEADERS["API.h"], "", self.header, git_blob="0" * 40)
        self.assertFalse(target.exists())

    def test_corrupt_cache_refetches_only_the_failed_input(self):
        cache, _ = prepare.cache_headers(self.downloads)
        self.assertEqual(self.fetch.call_count, 4)
        header = cache / prepare.TRUSTCACHE_TAG / prepare.TRUSTCACHE_DIR / "API.h"
        header.write_bytes(b"truncated")
        self.fetch.side_effect = lambda url: b"bad response"
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            prepare.cache_headers(self.downloads)
        self.assertEqual(header.read_bytes(), b"truncated")
        self.fetch.reset_mock()
        self.fetch.side_effect = self.responses.__getitem__
        prepare.cache_headers(self.downloads)
        self.fetch.assert_called_once()
        self.assertEqual(header.read_bytes(), self.header.read_bytes())

    def test_bad_import_and_redirected_cache_are_rejected(self):
        name = prepare.TRUSTCACHE_INDEX
        (self.previous / "sources" / name).write_text("[]")
        with self.assertRaisesRegex(ValueError, "SHA-256 mismatch"):
            prepare.cache_headers(self.downloads, self.previous)
        target = self.downloads / "q8b-xnu-headers" / name
        self.assertFalse(target.exists())
        target.symlink_to(os.path.relpath(self.header, target.parent))
        with self.assertRaisesRegex(ValueError, "regular cache file"):
            prepare.cache_headers(self.downloads)
        self.fetch.assert_not_called()
        self.assertTrue(target.is_symlink())


class UniXnuWorkspaceTests(unittest.TestCase):
    def setUp(self):
        self.root = Path(self.enterContext(tempfile.TemporaryDirectory())).resolve()
        self.unixnu = self.root / "third_party/UniXNU"
        self.out = self.root / "build/adreno/unixnu"
        self.out.mkdir(parents=True)
        for name in ("feeds", "ipsw"):
            (self.unixnu / "out" / name).mkdir(parents=True)
        self.python = self.root / "build/data-boot/python"
        self.python.parent.mkdir()

    def test_repair_dangling_and_misdirected_links(self):
        (self.out / "feeds").symlink_to("absent")
        marker = write(self.out / "other/keep", b"external")
        (self.out / "ipsw").symlink_to("other")
        prepare.link_inputs(self.unixnu, self.out)
        for name in ("feeds", "ipsw"):
            link = self.out / name
            self.assertFalse(Path(os.readlink(link)).is_absolute())
            self.assertTrue(link.samefile(self.unixnu / "out" / name))
        self.assertEqual(marker.read_bytes(), b"external")

    def test_refuse_unknown_directories(self):
        marker = write(self.out / "ipsw/keep", b"local")
        with self.assertRaisesRegex(ValueError, "non-symlink"):
            prepare.link_inputs(self.unixnu, self.out)
        self.assertFalse((self.out / "feeds").exists())
        self.assertEqual(marker.read_bytes(), b"local")
        marker = write(self.python / "keep", b"user")
        with self.assertRaisesRegex(ValueError, "unknown Python directory"):
            prepare.prepare_venv(self.python)
        self.assertEqual(marker.read_bytes(), b"user")

    def test_reuse_relocate_and_repair_virtual_environment(self):
        prepare.prepare_venv(self.python)
        config = self.python / "pyvenv.cfg"
        before = config.stat().st_mtime_ns
        prepare.prepare_venv(self.python)
        self.assertEqual(config.stat().st_mtime_ns, before)
        moved = self.root / "relocated python"
        self.python.rename(moved)
        self.assertFalse(prepare.usable_venv(moved))
        prepare.prepare_venv(moved)
        self.assertTrue(prepare.usable_venv(moved))
        launcher = moved / "bin/python3"
        launcher.unlink()
        launcher.symlink_to("removed")
        prepare.prepare_venv(moved)
        self.assertTrue(prepare.usable_venv(moved))

    def test_failed_venv_creation_preserves_old_link_and_target(self):
        marker = write(self.python.parent / "external/keep", b"outside")
        self.python.symlink_to("external")
        with patch.object(prepare.venv.EnvBuilder, "create", side_effect=OSError("interrupted")):
            with self.assertRaisesRegex(OSError, "interrupted"):
                prepare.prepare_venv(self.python)
        self.assertEqual(os.readlink(self.python), "external")
        prepare.prepare_venv(self.python)
        self.assertFalse(self.python.is_symlink())
        self.assertEqual(marker.read_bytes(), b"outside")


if __name__ == "__main__":
    unittest.main()
