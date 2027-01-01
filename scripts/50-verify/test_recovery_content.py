"""用正式 UFS 编解码器核验 Recovery 文件、按需读片和失败重试。"""
from contextlib import redirect_stdout
import hashlib
import io
import json
import lzma
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import recovery_content as recovery  # noqa: E402
from ufs_layout import BLOCK  # noqa: E402
import ufs_sparse as sparse  # noqa: E402


class ProductionDimensions(unittest.TestCase):
    def test_release_geometry_and_unpadded_last_chunk(self):
        self.assertEqual((recovery.CHUNK, sparse.FRAME, sparse.CHUNK), (8 << 20, 64 << 20, 1 << 30))
        self.assertEqual(divmod(recovery.SYSTEM_BYTES, sparse.CHUNK), (16, 423624704))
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

    def test_scaled_release_keeps_all_frame_segment_and_digest_boundaries(self):
        # 缩小 1024 倍，保留正式版的每个边界，独立构造 2099 个已知答案。
        with tempfile.TemporaryDirectory() as folder, patch.object(recovery, "CHUNK", 8 << 10), \
                patch.multiple(sparse, FRAME=64 << 10, CHUNK=1 << 20):
            source = Path(folder) / "system.img"
            packed = Path(folder) / "system.simg.xz"
            dest = Path(folder) / "output"
            whole = hashlib.sha256()
            digests = bytearray()
            with source.open("xb") as stream:
                for number in range(2099):
                    length = 4096 if number == 2098 else 8192
                    data = number.to_bytes(4, "little").ljust(length, b"\0")
                    stream.write(data)
                    whole.update(data)
                    digests.extend(hashlib.sha256(data).digest())
            with redirect_stdout(io.StringIO()):
                index = sparse.pack(source, packed, whole.hexdigest(), workers=2)
            self.assertEqual(len(index["lengths"]), 263)
            report = recovery.build_system(packed, dest, expected_sha256=whole.hexdigest(),
                                           size=recovery.SYSTEM_BYTES // 1024, index=index)
            self.assertEqual(report["chunks"], 2099)
            self.assertEqual(report["index"]["bytes"], 67168)
            self.assertEqual((dest / "SYSTEM.IDX").read_bytes(), digests)
            self.assertEqual(len(report["segments"]), 17)
            self.assertEqual((dest / "SYSTEM10.BIN").stat().st_size, 423624704 // 1024)
            self.assertEqual([item["sha256"] for item in report["segments"]], index["segments"])


class RecoveryContent(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.raw = self.root / "userdata-root.img"
        self.packed = self.root / "system.simg.xz"
        self.dest = self.root / "system"
        # 保留两个分片一帧、两帧一文件和 17 个文件，末帧只含三个块。
        dims = patch.multiple(sparse, FRAME=4 * BLOCK, CHUNK=8 * BLOCK)
        dims.start()
        self.addCleanup(dims.stop)
        chunk = patch.object(recovery, "CHUNK", 2 * BLOCK)
        chunk.start()
        self.addCleanup(chunk.stop)
        self.data = b"".join(bytes([0 if i % 3 == 1 else i + 1]) * BLOCK for i in range(16 * 8 + 3))
        self.raw.write_bytes(self.data)
        self.sha = hashlib.sha256(self.data).hexdigest()
        self.identity = dict(expected_sha256=self.sha, size=len(self.data))
        with redirect_stdout(io.StringIO()):
            self.index = sparse.pack(self.raw, self.packed, self.sha, workers=1)
        self.packed.with_suffix(".json").write_text(json.dumps(self.index))
        self.index["header_sha256"] = hashlib.sha256(self.data[:BLOCK]).hexdigest()
        self.digests = b"".join(hashlib.sha256(self.data[i:i + 2 * BLOCK]).digest()
                                for i in range(0, len(self.data), 2 * BLOCK))

    def test_raw_and_both_ufs_indexes_publish_the_same_content(self):
        raw_report = recovery.build_system(self.raw, self.dest, **self.identity)
        cached = recovery.build_system(self.packed, self.dest, **self.identity)
        report = recovery.build_system(self.packed, self.dest, index=self.index, **self.identity)
        self.assertEqual(report.pop("sparse"), self.index)
        self.assertEqual(cached.pop("sparse"), json.loads(self.packed.with_suffix(".json").read_bytes()))
        self.assertEqual(raw_report, cached)
        self.assertEqual(raw_report, report)
        self.assertEqual(report["sha256"], self.sha)
        self.assertEqual(report["bytes"], len(self.data))
        self.assertEqual(report["chunks"], 66)
        self.assertEqual(report["index"], dict(path="SYSTEM.IDX", bytes=66 * 32,
                                                sha256=hashlib.sha256(self.digests).hexdigest()))
        self.assertEqual((self.dest / "SYSTEM.IDX").read_bytes(), self.digests)
        names = [f"SYSTEM{digit}.BIN" for digit in "00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F 10".split()]
        self.assertEqual(sorted(p.name for p in self.dest.iterdir()), ["SYSTEM.IDX", *names])
        self.assertEqual(len(report["segments"]), len(names))
        for i, name in enumerate(names):
            offset = i * 8 * BLOCK
            payload = self.data[offset:offset + 8 * BLOCK]
            self.assertEqual((self.dest / name).read_bytes(), payload)
            self.assertEqual(report["segments"][i], dict(path=name, offset=offset, bytes=len(payload),
                                                          sha256=hashlib.sha256(payload).hexdigest()))

    def test_stream_order_and_portable_random_reads(self):
        sent = []
        report = recovery.stream_system(self.packed, lambda name, data: sent.append((name, data)),
                                        index=self.index, **self.identity)
        self.assertEqual(sent.pop(), ("SYSTEM.IDX", self.digests))
        self.assertEqual([name for name, _ in sent], [f"SYSTEM{i // 4:02X}.BIN" for i in range(66)])
        self.assertEqual(b"".join(data for _, data in sent), self.data)
        self.assertEqual([len(data) for _, data in sent], [2 * BLOCK] * 65 + [BLOCK])
        self.assertNotIn(str(self.root), json.dumps(report))
        manifest = json.loads(json.dumps(report))
        recovery.build_system(self.raw, self.dest, **self.identity)
        moved = self.root / "moved.simg.xz"
        self.packed.rename(moved)
        (self.root / "SYSTEM.IDX").write_bytes(self.digests)
        for path in (moved, self.raw, self.dest):
            with self.subTest(source=path.name):
                reader = recovery.SystemReader.from_manifest(
                    path, manifest, self.digests if path == self.raw else None, **self.identity)
                for pos in (len(self.data) - BLOCK, 8 * BLOCK - 7, 4 * BLOCK - 9, 0, 1):
                    expected = self.data[pos:pos + 2 * BLOCK]
                    self.assertEqual(reader.read(pos, len(expected)), expected)

    def test_random_reads_validate_digests_and_decode_only_requested_frame(self):
        reader = recovery.SystemReader(self.packed, index=self.index, **self.identity)
        with patch.object(sparse, "decode", wraps=sparse.decode) as decode:
            for start in (8 * BLOCK, 10 * BLOCK):
                expected = self.data[start:start + 2 * BLOCK]
                result = reader.read(start, len(expected), digest=hashlib.sha256(expected).digest())
                self.assertEqual(result, expected)
            self.assertEqual(decode.call_count, 1)
        with self.assertRaisesRegex(ValueError, "SHA-256"):
            reader.read(0, BLOCK, digest=bytes(32))
        for offset, size in ((-1, 1), (True, BLOCK), (0, 0), (0, 2 * BLOCK + 1), (len(self.data), 1)):
            with self.subTest(offset=offset, size=size), self.assertRaises(ValueError):
                reader.read(offset, size)
        self.assertEqual(reader.read(BLOCK, 11), self.data[BLOCK:BLOCK + 11])
        self.assertEqual(reader.manifest["sha256"], self.sha)
        moved = self.root / "replaced.simg.xz"
        moved.write_bytes(self.packed.read_bytes())
        moved.replace(self.packed)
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
        report = recovery.build_system(self.packed, self.dest, index=self.index, **self.identity)
        for key, value in (("chunk_bytes", BLOCK), ("segment_bytes", 4 * BLOCK),
                           ("bytes", BLOCK), ("sha256", "00" * 32), ("segments", []),
                           ("segments", list(reversed(report["segments"])))):
            with self.subTest(key=key), self.assertRaises(ValueError):
                recovery.SystemReader.from_manifest(
                    self.packed, {**report, key: value}, self.digests, **self.identity)
        report["segments"][0]["sha256"] = "00" * 32
        with self.assertRaisesRegex(ValueError, "segment"):
            recovery.SystemReader.from_manifest(self.packed, report, self.digests, **self.identity)
        reader = recovery.SystemReader.from_manifest(self.dest, report, **self.identity)
        with self.assertRaisesRegex(ValueError, "SYSTEM00.BIN"):
            list(reader.iter_chunks())

    def test_exact_segment_boundary_and_abandoned_iterator(self):
        length = 2 * sparse.CHUNK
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
        self.assertEqual([part["bytes"] for part in reader.manifest["segments"]], [sparse.CHUNK] * 2)

    def test_integrity_failure_never_commits_index(self):
        wrong = "00" * 32
        body_hash = hashlib.sha256(self.packed.read_bytes()[self.index["header_bytes"]:]).hexdigest()
        for field, value in (("compressed_sha256", body_hash), ("header_sha256", wrong),
                             ("sha256", wrong), ("zero_bytes", 0), ("lengths", []),
                             ("records", self.index["records"] - 1), ("crc32", 0),
                             ("segments", [*self.index["segments"][:-1], wrong])):
            with self.subTest(field=field):
                index = {**self.index, field: value}
                sent = []
                with self.assertRaises(ValueError):
                    recovery.stream_system(self.packed, lambda name, data: sent.append(name),
                                           index=index, expected_sha256=index["sha256"], size=len(self.data))
                self.assertNotIn("SYSTEM.IDX", sent)
        with self.assertRaisesRegex(ValueError, "SHNGROOT"):
            recovery.build_system(self.raw, self.dest, expected_sha256=wrong, size=len(self.data))
        self.assertFalse(self.dest.exists())

    def test_corrupted_xz_preserves_previous_publication_and_retry_retires_stale_parts(self):
        self.dest.mkdir()
        previous = {"SYSTEM.IDX": b"previous", "SYSTEM00.BIN": b"old", "SYSTEMFF.BIN": b"stale"}
        for name, data in previous.items():
            (self.dest / name).write_bytes(data)
        packed = self.packed.read_bytes()
        for damaged in (packed + b"!", packed[:-1], b"!" + packed[1:], packed[:-1] + b"!"):
            self.packed.write_bytes(damaged)
            with self.assertRaises((ValueError, lzma.LZMAError)):
                recovery.build_system(self.packed, self.dest, **self.identity)
            self.assertEqual({p.name: p.read_bytes() for p in self.dest.iterdir()}, previous)
            self.assertFalse(list(self.root.glob(".publish-*")))
        self.packed.write_bytes(packed)
        recovery.build_system(self.packed, self.dest, **self.identity)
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
