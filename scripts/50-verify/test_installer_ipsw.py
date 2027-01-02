"""Exercise local and ranged IPSWs with synthetic images and an offline AEA stand-in."""
from contextlib import ExitStack, redirect_stderr, redirect_stdout
import hashlib
import io
from pathlib import Path
import plistlib
import random
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import Mock, patch
from urllib.error import HTTPError, URLError
import zipfile


SCRIPTS = Path(__file__).resolve().parents[1]
with patch.object(sys, "path", [str(SCRIPTS / "lib"), *sys.path]):
    import installer_ipsw

ipsw = installer_ipsw._unixnu_ipsw()


URL = "https://updates.cdn-apple.com/test.ipsw?ticket=private"
BLOCK = 512


class SmallRanges(ipsw.RangeFile):
    def __init__(self, url, **options):
        super().__init__(url, block=BLOCK, **options)


class InstallerIpswTests(unittest.TestCase):
    def setUp(self):
        stack = ExitStack()
        self.addCleanup(stack.close)
        root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.source = root / "local.ipsw"
        self.work = root / "work"
        self.work.mkdir()
        self.messages = []
        self.requests = []
        self.fail_at = None
        self.http = stack.enter_context(patch.object(ipsw.urllib.request, "urlopen", side_effect=self.respond))
        stack.enter_context(patch.object(ipsw, "RangeFile", SmallRanges))
        stack.enter_context(patch.object(installer_ipsw, "CHUNK", BLOCK // 2))
        self.tools = Mock()
        self.tools.executable.return_value = root / "bundled tools" / "ipsw"
        self.tool = stack.enter_context(patch.object(subprocess, "run", side_effect=self.expand))

        rng = random.Random(7)
        self.raw = {}
        self.images = []
        self.files = {}
        components = {}
        for name, component in (("OS", "OS"), ("SystemOS", "Cryptex1,SystemOS"), ("App", "Cryptex1,AppOS")):
            data = bytes(32) + b"NXSB" + rng.randbytes(8192 - 36)
            self.raw[name] = data
            filename = name + ".dmg"
            self.images.append(dict(name=name, component=component, filename=filename, size=len(data),
                                    sha256=hashlib.sha256(data).hexdigest(), table_sha256="0" * 64))
            path = "Images/" + filename
            if name != "App":
                path += ".aea"
                data = b"AEA" + data
            components[component] = {"Info": {"Path": path}}
            self.files[path] = data
        self.profile = dict(url=URL, version="1.2", build="3A4", product="Mac1,2", device_class="sample",
                            chip_id=0x1234, board_id=10, images=self.images)
        self.identity = dict(Info=dict(RestoreBehavior="Erase", DeviceClass="sample"), ApChipID="0x1234",
                             ApBoardID="0x0A", Manifest=components)
        update = dict(self.identity, Info=dict(RestoreBehavior="Update", DeviceClass="sample"), Manifest={})
        self.manifest = dict(ProductVersion="1.2", ProductBuildVersion="3A4", SupportedProductTypes=["Mac1,2"],
                             BuildIdentities=[update, self.identity])
        self.pack()

    def pack(self):
        with zipfile.ZipFile(self.source, "w") as archive:
            for name, data in self.files.items():
                entry = zipfile.ZipInfo(name)
                entry.compress_type = zipfile.ZIP_STORED if name.endswith(".aea") else zipfile.ZIP_DEFLATED
                with archive.open(entry, "w", force_zip64=True) as target:
                    target.write(data)
            archive.writestr("unrelated.dmg", bytes(8192))
            archive.writestr("BuildManifest.plist", plistlib.dumps(self.manifest), zipfile.ZIP_DEFLATED)
        self.archive = self.source.read_bytes()

    def respond(self, request, timeout):
        self.assertEqual(request.full_url, URL)
        size = len(self.archive)
        if request.get_method() == "HEAD":
            response = io.BytesIO()
            response.status = 200
            response.headers = {"Content-Length": str(size)}
            return response
        first, last = map(int, request.get_header("Range").removeprefix("bytes=").split("-"))
        self.requests.append(first)
        self.assertLessEqual(last - first + 1, BLOCK)
        if first == self.fail_at:
            raise HTTPError(URL, 403, "private", {}, None)
        response = io.BytesIO(self.archive[first:last + 1])
        response.status = 206
        response.headers = {"Content-Range": f"bytes {first}-{last}/{size}", "Content-Length": str(last - first + 1)}
        return response

    def expand(self, args, **options):
        self.assertEqual(args[:3], [self.tools.executable.return_value, "fw", "aea"])
        self.assertEqual(args[4:], ["-o", args[5]])
        self.assertTrue(options["check"])
        for channel in ("stdin", "stdout", "stderr"):
            self.assertEqual(options[channel], subprocess.DEVNULL)
        path = Path(args[3])
        self.assertEqual(path.suffix, ".aea")
        data = path.read_bytes()
        self.assertTrue(data.startswith(b"AEA"))
        (Path(args[5]) / path.stem).write_bytes(data[3:])

    def extract(self, source=None):
        return installer_ipsw.extract_images(source or self.source, self.profile, self.work, tools=self.tools,
                                             progress=self.messages.append)

    def assert_images(self, images):
        self.assertEqual(list(images), list(self.raw))
        self.assertEqual(set(self.work.iterdir()), set(images.values()))
        for name, path in images.items():
            self.assertEqual(path.read_bytes(), self.raw[name])
        self.assertEqual(self.tool.call_count, 2)
        self.assertNotIn("private", "".join(self.messages))

    def test_local_erase_zip64_and_offline_reuse(self):
        images = self.extract()
        self.assert_images(images)
        self.assertEqual(self.source.read_bytes(), self.archive)
        self.tools.executable.assert_called_once_with("ipsw")
        self.tools.executable.reset_mock()
        self.assertEqual(self.extract(URL), images)
        self.tools.executable.assert_not_called()
        self.http.assert_not_called()

    def test_profile_mismatch_precedes_extraction(self):
        for field in ("version", "build", "product", "device_class", "chip_id", "board_id"):
            with self.subTest(field=field), patch.dict(self.profile, {field: "other"}), self.assertRaises(ValueError):
                self.extract()
        self.identity["Info"]["RestoreBehavior"] = "Update"
        self.pack()
        with self.assertRaisesRegex(ValueError, "Erase"):
            self.extract()
        self.tool.assert_not_called()
        self.assertEqual(list(self.work.iterdir()), [])

    def test_all_member_names_checked_before_first_transfer(self):
        self.identity["Manifest"]["Cryptex1,AppOS"]["Info"]["Path"] = "unrelated.dmg"
        self.pack()
        with self.assertRaisesRegex(ValueError, "AppOS"):
            self.extract()
        self.tool.assert_not_called()
        self.assertEqual(list(self.work.iterdir()), [])

    def test_local_preview_reads_the_manifest_without_extracting_members(self):
        installer_ipsw.check_local(self.source, self.profile)
        with self.assertRaisesRegex(ValueError, "版本"):
            installer_ipsw.check_local(self.source, dict(self.profile, build="wrong"))
        self.assertEqual(list(self.work.iterdir()), [])
        self.tool.assert_not_called()
        self.http.assert_not_called()

    def test_needs_ipsw_only_for_missing_aea_images(self):
        self.tools.executable.side_effect = ValueError("当前主机缺少 ipsw")
        with self.assertRaisesRegex(ValueError, "ipsw"):
            self.extract()
        self.tools.executable.assert_called_once_with("ipsw")
        self.tools.executable.reset_mock()
        self.assertEqual(list(self.work.iterdir()), [])
        for name in ("OS", "SystemOS"):
            (self.work / (name + ".dmg")).write_bytes(self.raw[name])
        self.assertEqual(self.extract()["App"].read_bytes(), self.raw["App"])
        self.tool.assert_not_called()
        self.tools.executable.assert_not_called()

    def test_failed_tool_preserves_member_and_hides_its_output(self):
        self.tool.side_effect = subprocess.CalledProcessError(2, [URL], output=b"private", stderr=b"private")
        with self.assertRaises(OSError) as failure:
            self.extract()
        self.assertNotIn("private", str(failure.exception) + "".join(self.messages))
        self.assertEqual((self.work / "OS.dmg.aea").read_bytes(), self.files["Images/OS.dmg.aea"])
        self.assertFalse((self.work / "OS.dmg").exists())
        self.tool.reset_mock()
        self.tool.side_effect = self.expand
        self.assert_images(self.extract())

    def test_damaged_prefix_restarts_only_affected_members(self):
        (self.work / "OS.dmg.aea").write_bytes(bytes(BLOCK))
        (self.work / "App.dmg.part").write_bytes(b"\x07" * BLOCK)
        self.assert_images(self.extract(URL))
        restarted = [line for line in self.messages if "续传数据损坏" in line]
        self.assertEqual(len(restarted), 2)
        self.assertIn("[IPSW OS]", restarted[0])
        self.assertIn("[IPSW App]", restarted[1])

    def test_rejects_invalid_disk_and_corrupt_stored_member(self):
        self.files["Images/OS.dmg.aea"] = b"AEA" + bytes(len(self.raw["OS"]))
        self.pack()
        with self.assertRaisesRegex(ValueError, "NXSB"):
            self.extract()
        self.assertFalse((self.work / "OS.dmg").exists())
        (self.work / "OS.dmg.aea").unlink()
        self.source.write_bytes(self.archive.replace(b"AEA", b"BAD", 1))
        with self.assertRaisesRegex(ValueError, "ZIP"):
            self.extract()
        self.assertEqual(list(self.work.iterdir()), [])

    def test_rejects_unofficial_url_before_request(self):
        self.assertIsNone(installer_ipsw.apple_url(URL))
        for source in ("http://updates.cdn-apple.com/test", "https://apple.com.invalid/test",
                       "https://notapple.com/test", "https://private@apple.com/test"):
            with self.subTest(source=source), self.assertRaises(ValueError) as failure:
                self.extract(source)
            self.assertNotIn("private", str(failure.exception))
        self.http.assert_not_called()

    def test_unsafe_destination_rejected_before_request(self):
        self.images[0]["filename"] = "../outside.dmg"
        with self.assertRaises(ValueError):
            self.extract(URL)
        self.http.assert_not_called()

    def test_transient_and_permanent_errors_redact_upstream_messages(self):
        self.http.side_effect = [URLError(URL), HTTPError(URL, 403, URL, {}, None)]
        log = io.StringIO()
        with patch.object(installer_ipsw.time, "sleep"), redirect_stdout(log), redirect_stderr(log):
            with self.assertRaisesRegex(OSError, "403") as failure:
                self.extract(URL)
        self.assertEqual(self.http.call_count, 2)
        self.assertNotIn("private", log.getvalue() + str(failure.exception) + "".join(self.messages))

    def resume_member(self, member):
        with zipfile.ZipFile(self.source) as archive:
            start = archive.getinfo(member).header_offset
            unused = archive.getinfo("unrelated.dmg").header_offset
        first_body_block = (start // BLOCK + 2) * BLOCK
        self.fail_at = first_body_block + 5 * BLOCK
        with self.assertRaisesRegex(OSError, "续传"):
            self.extract(URL)
        self.assertIn(first_body_block, self.requests)
        self.assertNotIn((unused // BLOCK + 2) * BLOCK, self.requests)
        self.requests.clear()
        self.fail_at = None
        self.assert_images(self.extract(URL))
        self.assertNotIn(first_body_block, self.requests)
        self.assertNotIn((unused // BLOCK + 2) * BLOCK, self.requests)
        self.assertIn("续传", "".join(self.messages))
        self.assertIn("100.0%", "".join(self.messages))

    def test_resume_stored_aea(self):
        self.resume_member("Images/OS.dmg.aea")

    def test_resume_deflated_app(self):
        self.resume_member("Images/App.dmg")


if __name__ == "__main__":
    unittest.main()
