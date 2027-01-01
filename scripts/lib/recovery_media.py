"""Build an external Recovery disk without attaching or writing a host device."""
from __future__ import annotations

from collections.abc import Iterable
from functools import partial
import hashlib
from pathlib import Path
from struct import Struct

from nvme_install import _check_inputs, _data_runs, _open_input, _revision
from recovery_content import CHUNK, INDEX, SYSTEM_BYTES, SystemReader
from recovery_fat import StreamFile, write_image
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, FULL, LAYOUT_VERSION
from ufs_sparse import CHUNK as FILE_BYTES


LOADER = "EFI/BOOT/BOOTAA64.EFI"
SYSTEM_INDEX_SHA256 = "043253b8efad44296ed65cfe0b53cdc0a0363c82f80e0376470b35d08ef67178"
BOOT_BYTES = FULL.efi_blocks * BLOCK
INDEX_BYTES = (SYSTEM_BYTES + CHUNK - 1) // CHUNK * 32
HEADER = Struct("<8sIIQQQII32s32s32s")
EXTENT = Struct("<QII32s")
MAX_EXTENTS = 8192
REPAIR = 0
PREBUILT_DATA = 1
BOARD_DATA = 2
RUNTIME_FILES = ("DARWIN.EFI", "KERNEL.BIN", "TREE.ADT", "ROOT.BIN", "TRUST.BIN", "ADDON.BIN", "SEED.DBR")
RUNTIME_ENTRY = Struct("<Q32s")


def _separate(output: Path, paths: Iterable[Path]) -> None:
    if output.is_symlink():
        raise ValueError("Recovery output is a symbolic link")
    for source in paths:
        if output.resolve() == source.resolve() or (output.exists() and output.samefile(source)):
            raise ValueError(f"Recovery output aliases its input: {source.name}")


def _extents(data, blocks, revision):
    """Keep block zero separate so firmware can publish NXSB after its contents."""
    runs = _data_runs(data, blocks, revision[2])
    ranges = []
    for block, count, offset in runs:
        while count:
            length = 1 if block == 0 else min(count, CHUNK // BLOCK)
            ranges.append((block, length * BLOCK, offset))
            if len(ranges) > MAX_EXTENTS:
                raise ValueError("Too many Recovery Data extents")
            block += length
            count -= length
            offset += length * BLOCK
    if len(ranges) < 2:
        raise ValueError("Missing APFS contents after NXSB")
    return ranges


def _boot(source, revision, digests):
    with _open_input(source, revision) as stream:
        for offset in range(0, BOOT_BYTES, CHUNK):
            chunk = stream.read(min(CHUNK, BOOT_BYTES - offset))
            if len(chunk) != min(CHUNK, BOOT_BYTES - offset):
                raise ValueError("Truncated boot image")
            digests.extend(hashlib.sha256(chunk).digest())
            yield chunk


def _data(source, revision, ranges, index):
    with _open_input(source, revision) as stream:
        for start, length, offset in ranges:
            stream.seek(offset)
            chunk = stream.read(length)
            if len(chunk) != length:
                raise ValueError("Truncated APFS extent")
            index.extend(EXTENT.pack(start, length, 0, hashlib.sha256(chunk).digest()))
            yield chunk


def _system_file(chunks, start, length):
    for offset in range(start, start + length, CHUNK):
        actual, contents = next(chunks)
        if actual != offset or len(contents) != min(CHUNK, start + length - offset):
            raise ValueError("Recovery System segment out of sequence")
        yield contents


def make_image(output: Path, *, loader: Path, boot: Path, system: Path,
               data: Path | None = None, data_blocks: int = 0, expected_sha256: str = IMAGE_SHA256,
               repair_only: bool = False, runtime: dict[str, Path] | None = None,
               verified_inputs: dict | None = None) -> dict:
    """Build a full disk or a smaller same-version repair disk.

    Consume the source once in insertion order, including the last generator
    resume that verifies the whole image. Publish the header last. All LBAs
    inside DATA.IDX are relative to the validated native Data partition.
    """
    if repair_only and (data is not None or runtime) or data is not None and runtime:
        raise ValueError("Choose one Recovery installation method")
    if not repair_only and data is None and not runtime:
        raise ValueError("Installation needs the board runtime or a matching blank APFS volume")
    if type(data_blocks) is not int or (data is None and data_blocks):
        raise ValueError("Unexpected APFS block count")
    inputs = dict(verified_inputs or {})
    _check_inputs(inputs)
    inputs[loader] = _revision(loader)
    inputs[boot] = _revision(boot, BOOT_BYTES)
    boot_index = bytearray()
    data_index = bytearray()
    ranges = []
    data_bytes = 0
    files = {LOADER: loader,
             "Q8B/BOOT.IMG": StreamFile(BOOT_BYTES, partial(_boot, boot, inputs[boot], boot_index)),
             "Q8B/BOOT.IDX": StreamFile(BOOT_BYTES // CHUNK * 32, lambda: (bytes(boot_index),))}
    flags = REPAIR
    if data is not None:
        flags = PREBUILT_DATA
        inputs[data] = _revision(data)
        ranges = _extents(data, data_blocks, inputs[data])
        data_bytes = sum(length for _, length, _ in ranges)
        files["Q8B/DATA.BIN"] = StreamFile(data_bytes, partial(_data, data, inputs[data], ranges, data_index))
        files["Q8B/DATA.IDX"] = StreamFile(len(ranges) * EXTENT.size, lambda: (bytes(data_index),))
    if runtime:
        flags = BOARD_DATA
        if set(runtime) != set(RUNTIME_FILES):
            raise ValueError("Incomplete board-side Recovery runtime")
        for name in RUNTIME_FILES:
            source = runtime[name]
            inputs[source] = _revision(source)
            length = inputs[source][2]
            if not 0 < length <= 256 << 20:
                raise ValueError(f"Invalid Recovery runtime length: {name}")
            with _open_input(source, inputs[source]) as stream:
                digest = hashlib.file_digest(stream, "sha256").digest()
            data_index.extend(RUNTIME_ENTRY.pack(length, digest))
            files["RUNTIME/" + name] = source
        files["RUNTIME/FILES.IDX"] = bytes(data_index)

    index_only = repair_only and system.name == INDEX
    if index_only:
        inputs[system] = _revision(system, INDEX_BYTES)
        system_index = system.read_bytes()
        if hashlib.sha256(system_index).hexdigest() != SYSTEM_INDEX_SHA256:
            raise ValueError("Wrong system release index")
        files["Q8B/" + INDEX] = system_index
    else:
        reader = SystemReader(system, expected_sha256=expected_sha256, size=SYSTEM_BYTES)
        chunks = reader.iter_chunks()
        if not repair_only:
            for offset in range(0, SYSTEM_BYTES, FILE_BYTES):
                length = min(FILE_BYTES, SYSTEM_BYTES - offset)
                files[f"Q8B/SYSTEM{offset // FILE_BYTES:02X}.BIN"] = StreamFile(
                    length, partial(_system_file, chunks, offset, length))

        def finish_system():
            nonlocal system_index
            for _ in chunks:
                if not repair_only:
                    raise ValueError("Unconsumed bytes after last System segment")
            system_index = reader.digests
            yield system_index

        system_index = b""
        files["Q8B/" + INDEX] = StreamFile(INDEX_BYTES, finish_system)

    def header():
        _check_inputs(inputs)
        if len(system_index) != INDEX_BYTES or len(boot_index) != BOOT_BYTES // CHUNK * 32:
            raise ValueError("Incomplete Recovery indexes")
        digest = hashlib.sha256(system_index)
        if expected_sha256 == IMAGE_SHA256 and digest.hexdigest() != SYSTEM_INDEX_SHA256:
            raise ValueError("System index differs from the pinned firmware release")
        prefix = HEADER.pack(b"Q8BMED01", LAYOUT_VERSION, flags, SYSTEM_BYTES, BOOT_BYTES,
                             data_blocks, len(ranges), data_bytes, digest.digest(),
                             hashlib.sha256(boot_index).digest(), hashlib.sha256(data_index).digest())
        yield prefix + hashlib.sha256(prefix).digest()

    files["Q8B/MEDIA.BIN"] = StreamFile(HEADER.size + 32, header)
    _separate(output, [*inputs, system])
    if not index_only:
        _separate(output, reader._inputs)
    try:
        return write_image(output, files)
    finally:
        if not index_only:
            chunks.close()
