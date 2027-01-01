"""Q8B Recovery 共用的 SHNGROOT 内容、分片校验及离线发布。

build_system 和 stream_system 返回可嵌入发布清单的字典。segments 逐项给出
文件名、原始偏移、长度和 SHA-256。index 绑定 SYSTEM.IDX 的长度和摘要，
第 n 个 32 字节摘要对应原始偏移 n * chunk_bytes。sparse 可直接复用 UFS
的独立 XZ 帧索引。调用方负责将清单与指定系统版本一起发布。
"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import stat
from typing import Callable, Iterator
import zlib

from artifact_publish import file_revision, media_writer, publication
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, ROOT_BLOCKS
import ufs_sparse as sparse


CHUNK = 8 << 20
INDEX = "SYSTEM.IDX"
FORMAT = "q8b-recovery-system-v1"
SYSTEM_BYTES = ROOT_BLOCKS * BLOCK


def _name(offset: int) -> str:
    return f"SYSTEM{offset // sparse.CHUNK:02X}.BIN"


def _segment(offset: int, size: int, sha256: str) -> dict:
    return dict(path=_name(offset), offset=offset, bytes=min(sparse.CHUNK, size - offset), sha256=sha256)


def _index_entry(digests: bytes) -> dict:
    return dict(path=INDEX, bytes=len(digests), sha256=hashlib.sha256(digests).hexdigest())


def _read_index(path: Path, limit: int) -> bytes:
    if not stat.S_ISREG(path.lstat().st_mode):
        raise ValueError(f"Invalid system index file: {path.name}")
    with path.open("rb") as stream:
        data = stream.read(limit + 1)
    if len(data) > limit:
        raise ValueError(f"Oversized system index: {path.name}")
    return data


def _sparse_media(source, index, size, expected):
    if index is None:
        index = json.loads(_read_index(source.with_suffix(".json"), 1 << 20))
    # 仅复制发布格式定义的字段。ZIP 索引还附带首个 SHNGROOT 块的摘要。
    media = sparse.Media(source, index, size, expected)
    fields = ("format", "bytes", "sha256", "compressed_bytes", "compressed_sha256",
              "zero_bytes", "crc32", "records", "header_bytes", "frame_bytes")
    clean = {key: index[key] for key in fields}
    clean.update(lengths=list(index["lengths"]), segments=list(index["segments"]))
    if "header_sha256" in index:
        if not isinstance(index["header_sha256"], str) or not re.fullmatch("[0-9a-f]{64}", index["header_sha256"]):
            raise ValueError("Invalid SHNGROOT header SHA-256")
        clean["header_sha256"] = index["header_sha256"]
    media.index = clean
    return media


def _sparse_frames(media, stream):
    """复用 UFS 的有界并行解码，在同一遍读取中核验完整 XZ 和稀疏记录。"""
    index = media.index
    prefix = stream.read(index["header_bytes"])
    header = sparse.sparse_header(index["bytes"], index["records"], index["crc32"])
    if sparse.expand(prefix, sparse.HEADER.size) != header:
        raise ValueError("Sparse header differs from the release")
    packed = hashlib.sha256(prefix)
    crc = records = empty = 0
    for frame, count, zeros in media._frames(stream, packed):
        records += count
        empty += zeros
        crc = zlib.crc32(frame, crc)
        yield frame
    if packed.hexdigest() != index["compressed_sha256"]:
        raise ValueError("Compressed system SHA-256 mismatch")
    if (crc, records, empty) != (index["crc32"], index["records"], index["zero_bytes"]):
        raise ValueError("Sparse system accounting mismatch")


class SystemReader:
    """通过同一原始字节地址读取镜像、UFS XZ 或离线分段目录。"""

    def __init__(self, source: Path, *, expected_sha256: str = IMAGE_SHA256,
                 size: int = SYSTEM_BYTES, index: dict | None = None):
        if (type(size) is not int or not 0 < size <= 256 * sparse.CHUNK
                or not isinstance(expected_sha256, str) or not re.fullmatch("[0-9a-f]{64}", expected_sha256)):
            raise ValueError("Invalid SHNGROOT identity or size")
        self.source = source
        self.size = size
        self.sha256 = expected_sha256
        self.media = None
        self.manifest = None
        self.digests = None
        self._segment_digests = None
        self._cached_frame = None
        self._directory = source.is_dir()
        if index is not None or source.suffix == ".xz":
            self.media = _sparse_media(source, index, size, expected_sha256)
            self._segment_digests = tuple(self.media.index["segments"])
        if self._directory and self.media is None:
            self._inputs = {source / _name(pos): min(sparse.CHUNK, size - pos)
                            for pos in range(0, size, sparse.CHUNK)}
        else:
            self._inputs = {source: self.media.index["compressed_bytes"] if self.media else size}
        self._revision = self._versions()

    def _versions(self):
        revisions = {}
        for path, size in self._inputs.items():
            info = path.lstat()
            if not stat.S_ISREG(info.st_mode) or info.st_size != size:
                raise ValueError(f"Invalid system file or length: {path.name}")
            revisions[path] = file_revision(path)
        return revisions

    def _check_inputs(self):
        if self._versions() != self._revision:
            raise ValueError("System source changed during recovery")

    @classmethod
    def from_manifest(cls, source: Path, manifest: dict, digests: bytes | None = None, *,
                      expected_sha256: str = IMAGE_SHA256, size: int = SYSTEM_BYTES) -> SystemReader:
        """用已获信任的发布清单绑定 SYSTEM.IDX，按需读取时仅解码命中的帧。"""
        if not isinstance(manifest, dict):
            raise ValueError("Invalid recovery manifest")
        index = manifest.get("sparse") if source.suffix == ".xz" else None
        reader = cls(source, expected_sha256=expected_sha256, size=size, index=index)
        count = (size + CHUNK - 1) // CHUNK
        if digests is None:
            directory = source if reader._directory else source.parent
            digests = _read_index(directory / INDEX, count * 32)
        if (not isinstance(digests, bytes) or len(digests) != count * 32
                or manifest.get("format") != FORMAT or manifest.get("sha256") != expected_sha256
                or manifest.get("bytes") != size or manifest.get("chunk_bytes") != CHUNK
                or manifest.get("segment_bytes") != sparse.CHUNK or manifest.get("chunks") != count
                or manifest.get("index") != _index_entry(digests)):
            raise ValueError("Recovery index differs from the release")
        segments = manifest.get("segments")
        if not isinstance(segments, list) or len(segments) != (size + sparse.CHUNK - 1) // sparse.CHUNK:
            raise ValueError("Invalid system segment count")
        for number, entry in enumerate(segments):
            digest = entry.get("sha256") if isinstance(entry, dict) else None
            if (not isinstance(digest, str) or not re.fullmatch("[0-9a-f]{64}", digest)
                    or entry != _segment(number * sparse.CHUNK, size, digest)
                    or (reader.media and digest != reader.media.index["segments"][number])):
                raise ValueError(f"Invalid system segment {number}")
        reader.digests = digests
        reader._segment_digests = tuple(entry["sha256"] for entry in segments)
        return reader

    def _chunks(self):
        for path in self._inputs:
            with path.open("rb") as stream:
                if self.media:
                    for frame in _sparse_frames(self.media, stream):
                        view = memoryview(frame)
                        for start in range(0, len(view), CHUNK):
                            yield bytes(view[start:start + CHUNK])
                else:
                    yield from iter(lambda: stream.read(CHUNK), b"")
                if stream.read(1):
                    raise ValueError("Trailing system data")

    def _chunk_digest(self, offset, data):
        digest = hashlib.sha256(data).digest()
        pos = offset // CHUNK * 32
        if self.digests is not None and digest != self.digests[pos:pos + 32]:
            raise ValueError(f"System chunk SHA-256 mismatch at {offset}")
        return digest

    def iter_chunks(self) -> Iterator[tuple[int, bytes]]:
        """按顺序产出 (原始偏移, 数据)。迭代成功结束后才可发布写入结果。"""
        self._check_inputs()
        whole = hashlib.sha256()
        part = hashlib.sha256()
        segments = []
        digests = bytearray()
        offset = 0
        for data in self._chunks():
            if len(data) != min(CHUNK, self.size - offset):
                raise ValueError("Invalid system chunk length")
            if offset == 0 and self.media and "header_sha256" in self.media.index:
                if hashlib.sha256(data[:BLOCK]).hexdigest() != self.media.index["header_sha256"]:
                    raise ValueError("SHNGROOT header SHA-256 mismatch")
            whole.update(data)
            part.update(data)
            digests.extend(self._chunk_digest(offset, data))
            end = offset + len(data)
            if end % sparse.CHUNK == 0 or end == self.size:
                number = offset // sparse.CHUNK
                if self._segment_digests is not None and part.hexdigest() != self._segment_digests[number]:
                    raise ValueError(f"System segment SHA-256 mismatch: {_name(offset)}")
                segments.append(_segment(number * sparse.CHUNK, self.size, part.hexdigest()))
                part = hashlib.sha256()
            yield offset, data
            offset = end
        self._check_inputs()
        if offset != self.size or whole.hexdigest() != self.sha256:
            raise ValueError("SHNGROOT size or SHA-256 mismatch")
        self.digests = bytes(digests)
        self.manifest = dict(format=FORMAT, bytes=self.size, sha256=self.sha256,
                             chunk_bytes=CHUNK, chunks=len(digests) // 32, segment_bytes=sparse.CHUNK,
                             segments=segments, index=_index_entry(self.digests))
        if self.media:
            self.manifest["sparse"] = self.media.index

    def _chunk(self, offset: int) -> bytes:
        length = min(CHUNK, self.size - offset)
        if self.media:
            number, start = divmod(offset, sparse.FRAME)
            cached = self._cached_frame
            if cached is None or cached[0] != number:
                with self.source.open("rb") as stream:
                    stream.seek(self.media.offsets[number])
                    packed = stream.read(self.media.index["lengths"][number])
                size = min(sparse.FRAME, self.size - number * sparse.FRAME)
                frame, _, _ = sparse.decode(packed, size)
                cached = (number, frame)
                self._cached_frame = cached
            return bytes(memoryview(cached[1])[start:start + length])
        path = self.source / _name(offset) if self._directory else self.source
        with path.open("rb") as stream:
            stream.seek(offset % sparse.CHUNK if self._directory else offset)
            return stream.read(length)

    def read(self, offset: int, size: int, *, digest: bytes | None = None) -> bytes:
        """读取最多 8 MiB。传入该范围的 32 B 摘要或用 from_manifest 可直接按需读片。

        仅有整镜摘要时，首次读取先流式验证整个输入并建立分片表。
        """
        if (type(offset) is not int or type(size) is not int or offset < 0
                or not 0 < size <= CHUNK or offset + size > self.size):
            raise ValueError("Invalid system read range")
        if digest is None and self.digests is None:
            # 原始 UFS 索引只含大段摘要，首次读取先建立完整的小片索引。
            for _ in self.iter_chunks():
                pass
        self._check_inputs()
        result = bytearray()
        end = offset + size
        for base in range(offset - offset % CHUNK, end, CHUNK):
            data = self._chunk(base)
            if self.digests is not None:
                self._chunk_digest(base, data)
            result.extend(data[max(0, offset - base):end - base])
        self._check_inputs()
        if len(result) != size or (digest is not None and hashlib.sha256(result).digest() != digest):
            raise ValueError("System range SHA-256 mismatch")
        return bytes(result)


def stream_system(source: Path, write: Callable[[str, bytes], int | None], *,
                  expected_sha256: str, size: int, index: dict | None = None) -> dict:
    """顺序追加到调用方的暂存介质。完整核验后发送 SYSTEM.IDX，返回可移植清单。"""
    def emit(name, data):
        written = write(name, data)
        if written is not None and written != len(data):
            raise OSError(f"Short recovery write: {name}")

    reader = SystemReader(source, expected_sha256=expected_sha256, size=size, index=index)
    for offset, data in reader.iter_chunks():
        emit(_name(offset), data)
    emit(INDEX, reader.digests)
    return reader.manifest


def build_system(source: Path, destination: Path, *, expected_sha256: str,
                 size: int, index: dict | None = None) -> dict:
    """发布到独立目录，回滚失败的更新并清退上一版多出的系统段。"""
    if destination.is_symlink() or source.resolve().is_relative_to(destination.resolve()):
        raise ValueError("Choose a separate recovery system directory")
    with media_writer(destination):
        owned = [path.name for path in destination.glob("SYSTEM??.BIN")
                 if re.fullmatch(r"SYSTEM[0-9A-F]{2}\.BIN", path.name)]
        with publication(destination, commit_last=(INDEX,), optional=owned) as staged:
            def append(name, data):
                with (staged / name).open("ab") as output:
                    return output.write(data)

            return stream_system(source, append, expected_sha256=expected_sha256, size=size, index=index)
