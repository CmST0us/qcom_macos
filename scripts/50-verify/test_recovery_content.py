"""用原始镜像和分段目录核验 Recovery 文件、按需读片和失败重试。"""
import hashlib
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import recovery_content as recovery  # noqa: E402
from ufs_layout import BLOCK  # noqa: E402


class ProductionDimensions(unittest.TestCase):
    def test_release_geometry_and_unpadded_last_chunk(self):
        self.assertEqual((recovery.CHUNK, recovery.SYSTEM_SEGMENT_BYTES), (8 << 20, 1 << 30))
        self.assertEqual(divmod(recovery.SYSTEM_BYTES, recovery.SYSTEM_SEGMENT_BYTES), (16, 423624704))
        self.assertEqual(divmod(recovery.SYSTEM_BYTES, recovery.CHUNK), (2098, 4 << 20))
        with tempfile.TemporaryDirectory() as folder:
            source = Path(folder) / "userdata-root.img"
            first = b"A" * (8 << 20)
            tail = b"last bytes"
            source.write_bytes(first + tail)
            dest = Path(folder) / "output"
            report = recovery.build_system(source, dest, expected_sha256=hashlib.sha256(first + tail).hexdigest(),
                                           size=len(first) + len(tail))
            self.assertEqual(report["chunks"], 2)
            self.assertEqual((dest / "SYSTEM00.BIN").read_bytes(), first + tail)
            self.assertEqual((dest / "SYSTEM.IDX").read_bytes(),
                             hashlib.sha256(first).digest() + hashlib.sha256(tail).digest())

    def test_scaled_release_keeps_all_segment_and_digest_boundaries(self):
        # 缩小 1024 倍，保留正式版的每个边界，独立构造 2099 个已知答案。
        with tempfile.TemporaryDirectory() as folder, \
                patch.multiple(recovery, CHUNK=8 << 10, SYSTEM_SEGMENT_BYTES=1 << 20):
            source = Path(folder) / "system.img"
            dest = Path(folder) / "output"
            whole = hashlib.sha256()
            digests = bytearray()
            segments = []
            with source.open("xb") as stream:
                for number in range(2099):
                    length = 4096 if number == 2098 else 8192
                    data = number.to_bytes(4, "little").ljust(length, b"\0")
                    stream.write(data)
                    whole.update(data)
                    digests.extend(hashlib.sha256(data).digest())
                    if number % 128 == 0:
                        segments.append(hashlib.sha256())
                    segments[-1].update(data)
            report = recovery.build_system(source, dest, expected_sha256=whole.hexdigest(),
                                           size=recovery.SYSTEM_BYTES // 1024)
            self.assertEqual(report["chunks"], 2099)
            self.assertEqual(report["index"]["bytes"], 67168)
            self.assertEqual((dest / "SYSTEM.IDX").read_bytes(), digests)
            self.assertEqual(len(report["segments"]), 17)
            self.assertEqual((dest / "SYSTEM10.BIN").stat().st_size, 423624704 // 1024)
            self.assertEqual([item["sha256"] for item in report["segments"]],
                             [part.hexdigest() for part in segments])


class RecoveryContent(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.raw = self.root / "userdata-root.img"
        self.dest = self.root / "system"
        # 每段四个分片，共 17 段，最后一段只含三个块。
        dims = patch.multiple(recovery, CHUNK=2 * BLOCK, SYSTEM_SEGMENT_BYTES=8 * BLOCK)
        dims.start()
        self.addCleanup(dims.stop)
        self.data = b"".join(bytes([0 if i % 3 == 1 else i + 1]) * BLOCK for i in range(16 * 8 + 3))
        self.raw.write_bytes(self.data)
        self.sha = hashlib.sha256(self.data).hexdigest()
        self.identity = dict(expected_sha256=self.sha, size=len(self.data))
        self.digests = b"".join(hashlib.sha256(self.data[i:i + 2 * BLOCK]).digest()
                                for i in range(0, len(self.data), 2 * BLOCK))

    def test_raw_and_segment_directory_publish_the_same_content(self):
        report = recovery.build_system(self.raw, self.dest, **self.identity)
        copy = self.root / "copy"
        self.assertEqual(recovery.build_system(self.dest, copy, **self.identity), report)
        self.assertEqual(report["sha256"], self.sha)
        self.assertEqual(report["bytes"], len(self.data))
        self.assertEqual(report["segment_bytes"], 8 * BLOCK)
        self.assertEqual(report["chunks"], 66)
        self.assertEqual(report["index"], dict(path="SYSTEM.IDX", bytes=66 * 32,
                                                sha256=hashlib.sha256(self.digests).hexdigest()))
        self.assertEqual((self.dest / "SYSTEM.IDX").read_bytes(), self.digests)
        self.assertEqual((copy / "SYSTEM.IDX").read_bytes(), self.digests)
        names = [f"SYSTEM{digit}.BIN" for digit in "00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 10".split()]
        self.assertEqual(sorted(p.name for p in self.dest.iterdir()), ["SYSTEM.IDX", *names])
        self.assertEqual(len(report["segments"]), len(names))
        for i, name in enumerate(names):
            offset = i * 8 * BLOCK
            payload = self.data[offset:offset + 8 * BLOCK]
            self.assertEqual((self.dest / name).read_bytes(), payload)
            self.assertEqual((copy / name).read_bytes(), payload)
            self.assertEqual(report["segments"][i], dict(path=name, offset=offset, bytes=len(payload),
                                                          sha256=hashlib.sha256(payload).hexdigest()))

    def test_stream_order_and_portable_random_reads(self):
        report = recovery.build_system(self.raw, self.dest, **self.identity)
        sent = []
        streamed = recovery.stream_system(self.dest, lambda name, data: sent.append((name, data)), **self.identity)
        self.assertEqual(streamed, report)
        self.assertEqual(sent.pop(), ("SYSTEM.IDX", self.digests))
        self.assertEqual([name for name, _ in sent], [f"SYSTEM{i // 4:02X}.BIN" for i in range(66)])
        self.assertEqual(b"".join(data for _, data in sent), self.data)
        self.assertEqual([len(data) for _, data in sent], [2 * BLOCK] * 65 + [BLOCK])
        self.assertNotIn(str(self.root), json.dumps(report))
        manifest = json.loads(json.dumps(report))
        (self.root / "SYSTEM.IDX").write_bytes(self.digests)
        for path, digests in ((self.raw, self.digests), (self.raw, None), (self.dest, None)):
            with self.subTest(source=path.name, supplied=digests is not None):
                reader = recovery.SystemReader.from_manifest(path, manifest, digests, **self.identity)
                for pos in (len(self.data) - BLOCK, 8 * BLOCK - 7, 4 * BLOCK - 9, 0, 1):
                    expected = self.data[pos:pos + 2 * BLOCK]
                    self.assertEqual(reader.read(pos, len(expected)), expected)

    def test_range_digest_allows_random_reads_without_scanning_the_image(self):
        reader = recovery.SystemReader(self.raw, **self.identity)
        with patch.object(reader, "iter_chunks", side_effect=AssertionError("unexpected full read")):
            for start in (8 * BLOCK, 10 * BLOCK):
                expected = self.data[start:start + 2 * BLOCK]
                result = reader.read(start, len(expected), digest=hashlib.sha256(expected).digest())
                self.assertEqual(result, expected)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            reader.read(0, BLOCK, digest=bytes(32))
        for offset, size in ((-1, 1), (True, BLOCK), (0, 0), (0, 2 * BLOCK + 1), (len(self.data), 1)):
            with self.subTest(offset=offset, size=size), self.assertRaises(ValueError):
                reader.read(offset, size)
        self.assertEqual(reader.read(BLOCK, 11), self.data[BLOCK:BLOCK + 11])
        self.assertEqual(reader.manifest["sha256"], self.sha)
        moved = self.root / "replaced.img"
        moved.write_bytes(self.data)
        moved.replace(self.raw)
        with self.assertRaisesRegex(ValueError, "changed"):
            reader.read(0, BLOCK)

    def test_corrupt_fat_chunk_and_wrong_index_fail_closed(self):
        report = recovery.build_system(self.raw, self.dest, **self.identity)
        for bad in (self.digests[:-1], self.digests + b"!", bytes(len(self.digests))):
            with self.assertRaises(ValueError):
                recovery.SystemReader.from_manifest(self.raw, report, bad, **self.identity)
        (self.dest / "SYSTEM01.BIN").write_bytes(bytes(8 * BLOCK))
        reader = recovery.SystemReader.from_manifest(self.dest, report, **self.identity)
        with self.assertRaisesRegex(ValueError, "chunk"):
            reader.read(8 * BLOCK - 1, 2)

    def test_manifest_rejects_different_geometry_or_reordered_segments(self):
        report = recovery.build_system(self.raw, self.dest, **self.identity)
        for key, value in (("chunk_bytes", BLOCK), ("segment_bytes", 4 * BLOCK),
                           ("bytes", BLOCK), ("sha256", "00" * 32), ("segments", []),
                           ("segments", list(reversed(report["segments"])))):
            with self.subTest(key=key), self.assertRaises(ValueError):
                recovery.SystemReader.from_manifest(
                    self.raw, {**report, key: value}, self.digests, **self.identity)
        report["segments"][0]["sha256"] = "00" * 32
        for path in (self.raw, self.dest):
            reader = recovery.SystemReader.from_manifest(path, report, self.digests, **self.identity)
            with self.subTest(source=path.name), self.assertRaisesRegex(ValueError, "SYSTEM00.BIN"):
                list(reader.iter_chunks())

    def test_exact_segment_boundary_and_abandoned_iterator(self):
        length = 2 * recovery.SYSTEM_SEGMENT_BYTES
        self.raw.write_bytes(self.data[:length])
        digest = hashlib.sha256(self.data[:length]).hexdigest()
        reader = recovery.SystemReader(self.raw, expected_sha256=digest, size=length)
        chunks = reader.iter_chunks()
        self.assertEqual(next(chunks), (0, self.data[:recovery.CHUNK]))
        chunks.close()
        self.assertIsNone(reader.manifest)
        self.assertIsNone(reader.digests)
        self.assertEqual(len(list(reader.iter_chunks())), 8)
        self.assertEqual(reader.digests, self.digests[:8 * 32])
        self.assertEqual([part["bytes"] for part in reader.manifest["segments"]],
                         [recovery.SYSTEM_SEGMENT_BYTES] * 2)

    def test_integrity_failure_never_commits_index(self):
        wrong = "00" * 32
        sent = []
        with self.assertRaisesRegex(ValueError, "SHNGROOT"):
            recovery.stream_system(self.raw, lambda name, data: sent.append(name),
                                   expected_sha256=wrong, size=len(self.data))
        self.assertEqual(sent[-1], "SYSTEM10.BIN")
        self.assertNotIn("SYSTEM.IDX", sent)
        with self.assertRaisesRegex(ValueError, "SHNGROOT"):
            recovery.build_system(self.raw, self.dest, expected_sha256=wrong, size=len(self.data))
        self.assertFalse(self.dest.exists())

    def test_corrupted_raw_preserves_publication_and_retry_removes_extra_segments(self):
        self.dest.mkdir()
        previous = {"SYSTEM.IDX": b"previous", "SYSTEM00.BIN": b"old", "SYSTEMFF.BIN": b"stale"}
        for name, data in previous.items():
            (self.dest / name).write_bytes(data)
        for damaged in (self.data + b"!", self.data[:-1], b"!" + self.data[1:], self.data[:-1] + b"!"):
            self.raw.write_bytes(damaged)
            with self.assertRaises(ValueError):
                recovery.build_system(self.raw, self.dest, **self.identity)
            self.assertEqual({p.name: p.read_bytes() for p in self.dest.iterdir()}, previous)
            self.assertFalse(list(self.root.glob(".publish-*")))
        self.raw.write_bytes(self.data)
        recovery.build_system(self.raw, self.dest, **self.identity)
        self.assertEqual((self.dest / "SYSTEM.IDX").read_bytes(), self.digests)
        self.assertFalse((self.dest / "SYSTEMFF.BIN").exists())

    def test_interrupted_consumer_and_replaced_source_allow_restart(self):
        for target in ("SYSTEM01.BIN", "SYSTEM.IDX"):
            def short_write(name, data):
                return len(data) - 1 if name == target else len(data)

            with self.assertRaisesRegex(OSError, "Short"):
                recovery.stream_system(self.raw, short_write, **self.identity)

        def replace(name, data):
            if name == "SYSTEM10.BIN":
                replacement = self.root / "replacement.img"
                replacement.write_bytes(self.data)
                replacement.replace(self.raw)

        with self.assertRaisesRegex(ValueError, "changed"):
            recovery.stream_system(self.raw, replace, **self.identity)
        with self.assertRaises(ValueError):
            recovery.build_system(self.raw, self.root, **self.identity)
        recovery.build_system(self.raw, self.dest, **self.identity)
        self.assertEqual((self.dest / "SYSTEM.IDX").read_bytes(), self.digests)


if __name__ == "__main__":
    unittest.main()
