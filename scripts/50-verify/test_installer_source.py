"""Exercise System XZ acquisition with in-memory HTTP responses."""
from concurrent.futures import ThreadPoolExecutor
import hashlib
import io
from pathlib import Path
import sys
import tempfile
from threading import Barrier
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError

with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "lib"), *sys.path]):
    import installer_source


URL = "https://reader:example@mirror.invalid/System.xz?signature=private"
DATA = b"compressed System"


class Response(io.BytesIO):
    def __init__(self, body, status=200, content_range=None):
        super().__init__(body)
        self.status = status
        self.headers = {"Content-Range": content_range}

    def read(self, size=-1):
        if not 0 < size <= installer_source.CHUNK:
            raise AssertionError("Expected a bounded read")
        return super().read(size)


class InstallerSourceTests(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.cache = Path(folder.name) / "System.xz"
        self.part = self.cache.with_name("System.xz.part")
        self.index = dict(compressed_bytes=len(DATA), compressed_sha256=hashlib.sha256(DATA).hexdigest())
        self.messages = []
        network = patch.object(installer_source, "urlopen")
        self.http = network.start()
        self.addCleanup(network.stop)

    def acquire(self, source=URL):
        return installer_source.acquire(source, self.cache, self.index, progress=self.messages.append)

    def test_local_copy_and_offline_cache_hit(self):
        source = self.cache.with_name("local.xz")
        source.write_bytes(DATA)
        self.cache.write_bytes(bytes(len(DATA)))
        self.assertEqual(self.acquire(str(source)), self.cache)
        self.assertEqual(source.read_bytes(), DATA)
        self.assertEqual(self.acquire().read_bytes(), DATA)
        self.http.assert_not_called()

    def test_short_read_resumes_and_checks_the_whole_file(self):
        self.cache.write_bytes(b"previous")
        self.http.side_effect = [Response(DATA[:5]), Response(DATA[5:], 206, f"bytes 5-{len(DATA) - 1}/{len(DATA)}")]
        with patch.object(installer_source, "CHUNK", 3):
            with self.assertRaises(OSError):
                self.acquire()
            self.assertEqual(self.cache.read_bytes(), b"previous")
            self.assertEqual(self.part.read_bytes(), DATA[:5])
            self.assertEqual(self.acquire().read_bytes(), DATA)
        self.assertEqual(self.http.call_args.args[0].get_header("Range"), "bytes=5-")
        self.assertFalse(self.part.exists())
        self.assertNotIn("private", "".join(self.messages))

    def test_ignored_range_uses_the_full_response_once(self):
        self.part.write_bytes(DATA[:3])
        self.http.return_value = Response(DATA)
        self.assertEqual(self.acquire().read_bytes(), DATA)
        self.http.assert_called_once()

    def test_corrupt_prefix_requires_a_fresh_download(self):
        self.part.write_bytes(b"old")
        self.http.side_effect = [Response(DATA[3:], 206, f"bytes 3-{len(DATA) - 1}/{len(DATA)}"), Response(DATA)]
        self.assertEqual(self.acquire().read_bytes(), DATA)
        self.assertEqual([call.args[0].get_header("Range") for call in self.http.call_args_list], ["bytes=3-", None])

    def test_invalid_or_rejected_range_restarts_without_appending(self):
        for response in (Response(DATA, 206, f"bytes 0-{len(DATA) - 1}/{len(DATA)}"),
                         HTTPError(URL, 416, "range", {}, None)):
            with self.subTest(response=response):
                self.cache.write_bytes(b"previous")
                self.part.write_bytes(DATA[:3])
                self.http.side_effect = [response, Response(DATA)]
                self.assertEqual(self.acquire().read_bytes(), DATA)
                self.assertIsNone(self.http.call_args.args[0].get_header("Range"))

    def test_bad_download_preserves_old_cache(self):
        self.cache.write_bytes(b"previous")
        for body in (bytes(len(DATA)), DATA + b"!"):
            with self.subTest(body=body), self.assertRaises(ValueError):
                self.http.return_value = Response(body)
                self.acquire()
            self.assertEqual(self.cache.read_bytes(), b"previous")

    def test_failed_publication_can_finish_offline(self):
        self.cache.write_bytes(b"previous")
        self.http.return_value = Response(DATA)
        with patch.object(Path, "replace", side_effect=PermissionError), self.assertRaises(PermissionError):
            self.acquire()
        self.assertEqual(self.cache.read_bytes(), b"previous")
        self.assertEqual(self.acquire().read_bytes(), DATA)
        self.http.assert_called_once()

    def test_concurrent_acquisitions_share_one_transfer(self):
        ready = Barrier(2)
        lock = installer_source._lock

        def synchronize(stream):
            ready.wait(timeout=5)
            lock(stream)

        self.http.side_effect = lambda *args, **kwargs: Response(DATA)
        with patch.object(installer_source, "_lock", synchronize), ThreadPoolExecutor(2) as pool:
            results = [pool.submit(self.acquire) for _ in range(2)]
            for result in results:
                self.assertEqual(result.result().read_bytes(), DATA)
        self.http.assert_called_once()

    def test_network_errors_hide_userinfo_and_signed_query(self):
        self.http.side_effect = [URLError(URL), HTTPError(URL, 403, URL, {}, None)]
        for _ in range(2):
            with self.assertRaises(OSError) as failure:
                self.acquire()
            report = "".join(self.messages) + str(failure.exception)
            self.assertNotIn("reader", report)
            self.assertNotIn("example", report)
            self.assertNotIn("private", report)


if __name__ == "__main__":
    unittest.main()
