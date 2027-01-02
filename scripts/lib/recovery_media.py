"""Build an external Recovery disk without attaching or writing a host device."""
from __future__ import annotations

from collections.abc import Iterable
from dataclasses import dataclass
from functools import partial
import hashlib
import json
import mmap
from pathlib import Path
from struct import Struct

from apfs_partition import TEMPLATE_DIGEST
from artifact_publish import media_writer, publication, write_receipt
from nvme_install import _check_inputs, _data_runs, _digest, _open_input, _revision
from recovery_content import CHUNK, INDEX, SYSTEM_BYTES, SystemReader
from recovery_fat import SECTOR, StreamFile, write_image
from recovery_usb import (LOADER, MANIFEST, NVME_TARGET, SUMS, UNIVERSAL_TARGET, UFS_LOADER_MARKERS,
                          WIRED_UFS_MARKERS, media_magic)
from release_names import RECOVERY_IMAGES, previous_names
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, EFI_BLOCKS, LAYOUT_VERSION
from ufs_sparse import CHUNK as FILE_BYTES


SYSTEM_INDEX_SHA256 = "043253b8efad44296ed65cfe0b53cdc0a0363c82f80e0376470b35d08ef67178"
BOOT_BYTES = EFI_BLOCKS * BLOCK
INDEX_BYTES = (SYSTEM_BYTES + CHUNK - 1) // CHUNK * 32
HEADER = Struct("<8sIIQQQII32s32s32s")
EXTENT = Struct("<QII32s")
MAX_EXTENTS = 8192
REPAIR = 0
PREBUILT_DATA = 1
BOARD_DATA = 2
RUNTIME_FILES = ("DARWIN.EFI", "KERNEL.BIN", "TREE.ADT", "ROOT.BIN", "TRUST.BIN", "ADDON.BIN", "SEED.DBR")
RUNTIME_ENTRY = Struct("<Q32s")
SLOT_INDEX = Struct("<8sQ32s32s")
UFS_REQUIREMENT = ("--require-ufs needs a current universal single-slot ESP, UFS-capable Recovery firmware "
                   "and, for installation, a current on-board Data creation runtime (--runtime)")


@dataclass(frozen=True)
class RuntimeExtent:
    """A runtime file stored in a verified input, optionally pinned by its embedded entry."""

    path: Path
    offset: int
    size: int
    digest: bytes | None = None


def check_runtime(metadata):
    if (not isinstance(metadata, dict) or metadata.get("format") != "q8b-recovery-runtime-v1"
            or metadata.get("system_build") != "26C5035r" or metadata.get("board") != "Radxa Dragon Q8B"
            or metadata.get("template_sha256") != TEMPLATE_DIGEST or not isinstance(metadata.get("files"), dict)
            or set(metadata["files"]) != set(RUNTIME_FILES)):
        raise ValueError("Incompatible Recovery runtime")


def sha(path):
    revision = _revision(path)
    with _open_input(path, revision) as stream:
        return _digest(stream, revision[2])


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


def _read_range(source, revision, start, length, digests=None):
    with _open_input(source, revision) as stream:
        stream.seek(start)
        for offset in range(0, length, CHUNK):
            size = min(CHUNK, length - offset)
            chunk = stream.read(size)
            if len(chunk) != size:
                raise ValueError(f"Truncated Recovery payload: {source.name}")
            if digests is not None:
                digests.extend(hashlib.sha256(chunk).digest())
            yield chunk


def _add_update(add_stream, pins, boot, revision, slots):
    from boot_slot_media import SLOT_BYTES, SLOTS
    from recovery_usb import check_slot

    slot = slots["slot"]
    start = slots["offsets"][SLOTS[0]]
    if (slots["bytes"] != BOOT_BYTES or slot["bytes"] != SLOT_BYTES or type(start) is not int
            or start % BLOCK or not 0 < start <= BOOT_BYTES - SLOT_BYTES):
        raise ValueError("Invalid SLOT0.BIN extent")
    with _open_input(boot, revision) as stream:
        check_slot(stream, start, slot["release"])

    def index():
        if pins["Q8B/BOOT.IMG"] != slots["sha256"] or pins["Q8B/UPDATE.BIN"] != slot["sha256"]:
            raise ValueError("Boot ESP or SLOT0.BIN differs from the verified slot image")
        yield SLOT_INDEX.pack(b"Q8BUPD01", slot["release"], bytes.fromhex(slot["sha256"]),
                              bytes.fromhex(pins["Q8B/BOOT.IDX"]))

    # FAT chains cannot overlap. Stream the verified extent directly into its own chain.
    add_stream("Q8B/UPDATE.BIN", SLOT_BYTES, partial(_read_range, boot, revision, start, SLOT_BYTES))
    add_stream("Q8B/SLOTS.IDX", SLOT_INDEX.size, index)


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


def _payload_digest(path, revision, markers=(), *, start=0, size=None):
    """Check capability markers in the same file used for the payload pin."""
    if size is None:
        size = revision[2]
    with _open_input(path, revision) as stream:
        if not markers or not size:
            stream.seek(start)
            return bytes.fromhex(_digest(stream, size)), False
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            end = start + size
            with memoryview(data)[start:end] as payload:
                return hashlib.sha256(payload).digest(), all(data.find(marker, start, end) >= 0 for marker in markers)


def make_minimal(output: Path, *, loader: Path, require_ufs: bool = False) -> dict:
    digest, wired_ufs = _payload_digest(loader, _revision(loader), WIRED_UFS_MARKERS)
    if require_ufs and not wired_ufs:
        raise ValueError("The minimal disk requires a UFS-capable TCP4 receiver")
    info = write_image(output, {LOADER: loader})
    info["pins"] = {LOADER: digest.hex()}
    info["installation_target"] = UNIVERSAL_TARGET if wired_ufs else NVME_TARGET
    return info


def make_image(output: Path, *, loader: Path, boot: Path, system: Path,
               data: Path | None = None, data_blocks: int = 0, expected_sha256: str = IMAGE_SHA256,
               repair_only: bool = False, runtime: dict[str, Path | RuntimeExtent] | None = None,
               verified_inputs: dict | None = None, slots: dict | None = None,
               ufs_esp: bool = False, require_ufs: bool = False, index: dict | None = None,
               index_only: bool = False) -> dict:
    """Build a full disk or a smaller same-version repair disk.

    Consume the source once in insertion order, including the last generator
    resume that verifies the whole image. Publish the header last. All LBAs
    inside DATA.IDX are relative to the validated native Data partition.
    For dual-slot media, boot and slots are the output and receipt of build_slot_esp.
    ufs_esp identifies a verified automatic ESP with the LUN 0 layout kernel.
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
    candidate = ufs_esp and slots is None and data is None
    digest, universal = _payload_digest(loader, inputs[loader], UFS_LOADER_MARKERS if candidate else ())
    if require_ufs and not universal:
        raise ValueError(UFS_REQUIREMENT)
    pins = {LOADER: digest.hex()}
    boot_index = bytearray()
    data_index = bytearray()
    ranges = []
    data_bytes = 0
    files = {LOADER: loader}

    def add_stream(name, size, chunks):
        def pinned():
            digest = hashlib.sha256()
            for chunk in chunks():
                digest.update(chunk)
                yield chunk
            pins[name] = digest.hexdigest()

        files[name] = StreamFile(size, pinned)

    add_stream("Q8B/BOOT.IMG", BOOT_BYTES, partial(_read_range, boot, inputs[boot], 0, BOOT_BYTES, boot_index))
    add_stream("Q8B/BOOT.IDX", BOOT_BYTES // CHUNK * 32, lambda: (bytes(boot_index),))
    if slots is not None:
        _add_update(add_stream, pins, boot, inputs[boot], slots)
    flags = REPAIR
    if data is not None:
        flags = PREBUILT_DATA
        inputs[data] = _revision(data)
        ranges = _extents(data, data_blocks, inputs[data])
        data_bytes = sum(length for _, length, _ in ranges)
        add_stream("Q8B/DATA.BIN", data_bytes, partial(_data, data, inputs[data], ranges, data_index))
        add_stream("Q8B/DATA.IDX", len(ranges) * EXTENT.size, lambda: (bytes(data_index),))
    if runtime:
        flags = BOARD_DATA
        if set(runtime) != set(RUNTIME_FILES):
            raise ValueError("Incomplete board-side Recovery runtime")
        for name in RUNTIME_FILES:
            source = runtime[name]
            if isinstance(source, Path):
                inputs[source] = _revision(source)
                source = RuntimeExtent(source, 0, inputs[source][2])
            revision = inputs[source.path]
            if not 0 < source.size <= 256 << 20 or not 0 <= source.offset <= revision[2] - source.size:
                raise ValueError(f"Invalid Recovery runtime length: {name}")
            markers = (b"q8b-ufs-lun",) if universal and name == "KERNEL.BIN" else ()
            digest, supported = _payload_digest(source.path, revision, markers, start=source.offset, size=source.size)
            if source.digest is not None and digest != source.digest:
                raise ValueError(f"Recovery runtime digest mismatch: {name}")
            if markers:
                universal = supported
                if require_ufs and not universal:
                    raise ValueError(UFS_REQUIREMENT)
            data_index.extend(RUNTIME_ENTRY.pack(source.size, digest))
            read = partial(_read_range, source.path, revision, source.offset, source.size)
            files["RUNTIME/" + name] = StreamFile(source.size, read)
            pins["RUNTIME/" + name] = digest.hex()
        files["RUNTIME/FILES.IDX"] = bytes(data_index)
        pins["RUNTIME/FILES.IDX"] = hashlib.sha256(data_index).hexdigest()

    target = UNIVERSAL_TARGET if universal else NVME_TARGET
    magic = media_magic(target, slots=slots is not None)
    index_only = repair_only and (index_only or system.name == INDEX)
    if index_only:
        inputs[system] = _revision(system, INDEX_BYTES)
        system_index = system.read_bytes()
        if hashlib.sha256(system_index).hexdigest() != SYSTEM_INDEX_SHA256:
            raise ValueError("Wrong system release index")
        files["Q8B/" + INDEX] = system_index
    else:
        reader = SystemReader(system, expected_sha256=expected_sha256, size=SYSTEM_BYTES, index=index)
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
            # SystemReader already hashes each segment while verifying the complete System.
            if not repair_only:
                for entry in reader.manifest["segments"]:
                    pins["Q8B/" + entry["path"]] = entry["sha256"]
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
        pins["Q8B/" + INDEX] = digest.hexdigest()
        if pins.keys() != files.keys() - {"Q8B/MEDIA.BIN"}:
            raise ValueError("Incomplete Recovery payload pins")
        slot_pin = bytes.fromhex(pins["Q8B/SLOTS.IDX"]) if slots is not None else b""
        prefix = HEADER.pack(magic, LAYOUT_VERSION, flags, SYSTEM_BYTES, BOOT_BYTES,
                             data_blocks, len(ranges), data_bytes, digest.digest(),
                             hashlib.sha256(boot_index).digest(), hashlib.sha256(data_index).digest())
        # A missing slot index must never turn a dual-slot installation
        # into a single-slot one and skip the firmware identity preflight.
        yield prefix + hashlib.sha256(prefix + slot_pin).digest()

    add_stream("Q8B/MEDIA.BIN", HEADER.size + 32, header)
    _separate(output, [*inputs, system])
    if not index_only:
        _separate(output, reader._inputs)
    try:
        info = write_image(output, files)
        info["pins"] = pins
        info["installation_target"] = target
        if slots is not None:
            info["boot_version"] = slots["slot"]["release"]
        return info
    finally:
        if not index_only:
            chunks.close()


def publish(kind, out, build_image, *, inputs, system=None, runtime=None, data_blocks=0):
    """Publish an image and its receipts together, after the final input checks."""
    sources = [*inputs, system] if system is not None else inputs
    destination = out.resolve()
    if out.is_symlink() or any(path.resolve().is_relative_to(destination) for path in sources):
        raise ValueError("Choose a separate Recovery destination")
    name = RECOVERY_IMAGES[kind]
    retired = previous_names((name,))
    with media_writer(out), publication(out, commit_last=(MANIFEST, SUMS), optional=retired) as staged:
        image = staged / name
        info = build_image(image)
        digest = sha(image)
        mode = "on-board" if runtime is not None else "prebuilt" if data_blocks else "none"
        metadata = dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                        layout_version=LAYOUT_VERSION, kind=kind, logical_sector_bytes=SECTOR,
                        data_mode=mode, data_bytes=data_blocks * BLOCK, firmware_sha256=info["pins"][LOADER],
                        image=name, sha256=digest, **info)
        if kind != "minimal":
            metadata.update(system_sha256=IMAGE_SHA256, system_index_sha256=SYSTEM_INDEX_SHA256,
                            boot_sha256=info["pins"]["Q8B/BOOT.IMG"])
        if runtime is not None:
            metadata["runtime"] = runtime
        manifest = json.dumps(metadata, ensure_ascii=False, sort_keys=True, indent=2) + "\n"
        write_receipt(staged / MANIFEST, manifest)
        write_receipt(staged / SUMS, f"{digest}  {name}\n{sha(staged / MANIFEST)}  {MANIFEST}\n")
        _check_inputs(inputs)
    return metadata
