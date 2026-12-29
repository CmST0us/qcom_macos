"""Lossless Android sparse v1 (RAW + zero FILL), split into independently readable XZ streams."""
from collections import deque
from concurrent.futures import ThreadPoolExecutor
import hashlib
import lzma
import os
from pathlib import Path
import re
import struct
import tempfile
import zlib

from ufs_layout import BLOCK

FRAME = 64 << 20
CHUNK = 1 << 30
HEADER = struct.Struct("<I4H4I")
RECORD = struct.Struct("<2H2I")
MAGIC = 0xED26FF3A
RAW, FILL = 0xCAC1, 0xCAC2
ZERO = bytes(BLOCK)
FORMAT = "android-sparse-v1-xz"
DECODE_LIMIT = 64 << 20


def runs(buffer):
    """Split only at block boundaries. Zeroes must also be restored on previously used media."""
    start = 0
    zero = buffer[:BLOCK] == ZERO
    for offset in range(BLOCK, len(buffer), BLOCK):
        empty = buffer[offset:offset + BLOCK] == ZERO
        if empty != zero:
            yield start, offset, zero
            start, zero = offset, empty
    yield start, len(buffer), zero


def encode(data):
    encoded = bytearray()
    count = empty = 0
    for start, end, zero in runs(data):
        length = end - start
        count += 1
        if zero:
            empty += length
            encoded.extend(RECORD.pack(FILL, 0, length // BLOCK, RECORD.size + 4))
            encoded.extend(bytes(4))
        else:
            encoded.extend(RECORD.pack(RAW, 0, length // BLOCK, RECORD.size + length))
            encoded.extend(memoryview(data)[start:end])
    return lzma.compress(encoded, preset=4), count, empty


def sparse_header(size, chunks, crc):
    return HEADER.pack(MAGIC, 1, 0, HEADER.size, RECORD.size, BLOCK, size // BLOCK, chunks, crc)


def pack(image, target, expected, *, workers=None):
    """Build with bounded parallelism and a deterministic frame order."""
    size = image.stat().st_size
    if not size or size % BLOCK or size // BLOCK > 0xffffffff:
        raise ValueError("Invalid sparse source size")
    if workers is None:
        workers = min(6, os.cpu_count() or 1)
    if not 1 <= workers <= 8:
        raise ValueError("Use one to eight compression workers")
    target.parent.mkdir(parents=True, exist_ok=True)
    raw = hashlib.sha256()
    segments = []
    lengths = []
    crc = records = empty = 0
    with tempfile.TemporaryDirectory(prefix="sparse-", dir=target.parent) as folder:
        body = Path(folder) / "frames"
        with image.open("rb") as source, body.open("xb") as output, ThreadPoolExecutor(workers) as pool:
            pending = deque()

            def publish():
                compressed, count, zeros = pending.popleft().result()
                lengths.append(len(compressed))
                output.write(compressed)
                return count, zeros

            for offset in range(0, size, FRAME):
                data = source.read(min(FRAME, size - offset))
                if len(data) != min(FRAME, size - offset):
                    raise ValueError("Truncated sparse source")
                if offset % CHUNK == 0:
                    part = hashlib.sha256()
                raw.update(data)
                part.update(data)
                crc = zlib.crc32(data, crc)
                if (offset + len(data)) % CHUNK == 0 or offset + len(data) == size:
                    segments.append(part.hexdigest())
                pending.append(pool.submit(encode, data))
                if len(pending) == workers + 1:
                    count, zeros = publish()
                    records += count
                    empty += zeros
                if offset and offset % CHUNK == 0:
                    print(f"[sparse] {offset // CHUNK}/{(size + CHUNK - 1) // CHUNK} GiB", flush=True)
            while pending:
                count, zeros = publish()
                records += count
                empty += zeros
            if source.read(1) or raw.hexdigest() != expected:
                raise ValueError("System image identity changed during compression")
        # A concatenation of XZ streams is a standard XZ file. A normal xz
        # decoder followed by simg2img reconstructs the exact input image.
        prefix = lzma.compress(sparse_header(size, records, crc), preset=4)
        packed = hashlib.sha256()
        candidate = Path(folder) / "system.simg.xz"
        with candidate.open("xb") as stream, body.open("rb") as source:
            stream.write(prefix)
            packed.update(prefix)
            for data in iter(lambda: source.read(4 << 20), b""):
                packed.update(data)
                stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        report = dict(format=FORMAT, bytes=size, sha256=expected, compressed_bytes=candidate.stat().st_size,
                      compressed_sha256=packed.hexdigest(), zero_bytes=empty, crc32=crc, records=records,
                      header_bytes=len(prefix), frame_bytes=FRAME, lengths=lengths, segments=segments)
        Media(candidate, report, size, expected).verify()
        candidate.replace(target)
    return report


def check_index(index, size, expected):
    if not isinstance(index, dict) or not size or size % BLOCK or not re.fullmatch("[0-9a-f]{64}", expected):
        raise ValueError("Invalid sparse media identity")
    count = (size + FRAME - 1) // FRAME
    sizes = index["lengths"]
    pieces = index["segments"]
    if (index["format"] != FORMAT or index["bytes"] != size or index["sha256"] != expected
            or index["frame_bytes"] != FRAME or not isinstance(sizes, list) or len(sizes) != count
            or any(type(length) is not int or not 0 < length <= FRAME + (1 << 20) for length in sizes)
            or not isinstance(pieces, list) or len(pieces) != (size + CHUNK - 1) // CHUNK
            or any(not isinstance(item, str) or not re.fullmatch("[0-9a-f]{64}", item)
                   for item in [*pieces, index["compressed_sha256"]])
            or any(type(index[key]) is not int for key in
                   ("bytes", "frame_bytes", "compressed_bytes", "header_bytes", "crc32", "zero_bytes", "records"))
            or not 0 < index["header_bytes"] <= 512 or index["compressed_bytes"] != sum(sizes) + index["header_bytes"]
            or not 0 <= index["crc32"] <= 0xffffffff or not 0 <= index["zero_bytes"] <= size
            or index["zero_bytes"] % BLOCK or not count <= index["records"] <= size // BLOCK):
        raise ValueError("Invalid sparse media index")


def expand(data, limit):
    decoder = lzma.LZMADecompressor(format=lzma.FORMAT_XZ, memlimit=DECODE_LIMIT)
    output = decoder.decompress(data, max_length=limit + 1)
    if len(output) > limit or not decoder.eof or decoder.unused_data:
        raise ValueError("Truncated or oversized XZ stream")
    return output


def decode(data, size):
    stream = memoryview(expand(data, size + RECORD.size * (size // BLOCK)))
    buf = bytearray(size)
    cursor = pos = count = empty = 0
    while cursor < len(stream):
        if len(stream) - cursor < RECORD.size:
            raise ValueError("Truncated sparse record")
        kind, reserved, blocks, length = RECORD.unpack_from(stream, cursor)
        end = pos + blocks * BLOCK
        if (not blocks or reserved or end > size or length < RECORD.size
                or length > len(stream) - cursor):
            raise ValueError("Invalid sparse block range")
        body = stream[cursor + RECORD.size:cursor + length]
        if kind == RAW and len(body) == end - pos:
            buf[pos:end] = body
        elif kind == FILL and body == bytes(4):
            empty += end - pos
        else:
            raise ValueError("Unsupported or malformed sparse record")
        pos = end
        cursor += length
        count += 1
    if pos != size:
        raise ValueError("Incomplete sparse image frame")
    return buf, count, empty


class Media:
    """A seekable sparse image. The compressed file is optional if the board has the same system."""
    def __init__(self, path, index, size, expected):
        try:
            check_index(index, size, expected)
        except KeyError as exc:
            raise ValueError(f"Missing sparse media field: {exc}") from None
        self.path = path
        self.index = index
        self.offsets = []
        pos = index["header_bytes"]
        for length in index["lengths"]:
            self.offsets.append(pos)
            pos += length

    def _frames(self, stream, checksum):
        """Decode a bounded number of frames concurrently, yielding in disk order."""
        with ThreadPoolExecutor(3) as pool:
            pending = deque()
            for frame, length in enumerate(self.index["lengths"]):
                data = stream.read(length)
                if len(data) != length:
                    raise ValueError("Truncated XZ frame")
                checksum.update(data)
                size = min(FRAME, self.index["bytes"] - frame * FRAME)
                pending.append(pool.submit(decode, data, size))
                if len(pending) == 4:
                    yield pending.popleft().result()
            while pending:
                yield pending.popleft().result()

    def verify(self):
        index = self.index
        checksum = hashlib.sha256()
        raw = hashlib.sha256()
        crc = records = empty = 0
        with self.path.open("rb") as stream:
            prefix = stream.read(index["header_bytes"])
            if expand(prefix, HEADER.size) != sparse_header(index["bytes"], index["records"], index["crc32"]):
                raise ValueError("Sparse header differs from the release")
            checksum.update(prefix)
            for frame, (buf, count, zeros) in enumerate(self._frames(stream, checksum)):
                offset = frame * FRAME
                if offset % CHUNK == 0:
                    part = hashlib.sha256()
                part.update(buf)
                raw.update(buf)
                crc = zlib.crc32(buf, crc)
                records += count
                empty += zeros
                if (offset + len(buf)) % CHUNK == 0 or offset + len(buf) == index["bytes"]:
                    if part.hexdigest() != index["segments"][offset // CHUNK]:
                        raise ValueError("Sparse segment digest mismatch")
            if stream.read(1) or (raw.hexdigest(), checksum.hexdigest(), crc, records, empty) != (
                    index["sha256"], index["compressed_sha256"], index["crc32"], index["records"], index["zero_bytes"]):
                raise ValueError("Sparse media checksum or accounting mismatch")

    def extract(self, offset, size, dest):
        if (offset % CHUNK or offset < 0 or size <= 0 or size != min(CHUNK, self.index["bytes"] - offset)):
            raise ValueError("Invalid system segment")
        checksum = hashlib.sha256()
        with self.path.open("rb") as stream, dest.open("xb") as output:
            stream.seek(self.offsets[offset // FRAME])
            for base in range(offset, offset + size, FRAME):
                data = stream.read(self.index["lengths"][base // FRAME])
                buf, _, _ = decode(data, min(FRAME, offset + size - base))
                checksum.update(buf)
                output.write(buf)
        if checksum.hexdigest() != self.index["segments"][offset // CHUNK]:
            raise ValueError("Damaged sparse media segment")
