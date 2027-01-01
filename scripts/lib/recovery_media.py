"""Build an external Recovery disk without attaching or writing a host device."""
from __future__ import annotations

from collections.abc import Iterable
from functools import partial
import hashlib
import mmap
from pathlib import Path
from struct import Struct

from nvme_install import _check_inputs, _data_runs, _open_input, _revision
from recovery_content import CHUNK, INDEX, SYSTEM_BYTES, SystemReader
from recovery_fat import StreamFile, write_image
from recovery_usb import NVME_TARGET, UNIVERSAL_TARGET, UFS_LOADER_MARKERS, media_magic
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, EFI_BLOCKS, LAYOUT_VERSION
from ufs_sparse import CHUNK as FILE_BYTES


LOADER = "EFI/BOOT/BOOTAA64.EFI"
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


def _boot(source, revision, start, length, digests=None):
    with _open_input(source, revision) as stream:
        stream.seek(start)
        for offset in range(0, length, CHUNK):
            size = min(CHUNK, length - offset)
            chunk = stream.read(size)
            if len(chunk) != size:
                raise ValueError("Truncated boot image")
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
    add_stream("Q8B/UPDATE.BIN", SLOT_BYTES, partial(_boot, boot, revision, start, SLOT_BYTES))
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


def _payload_digest(path, revision, markers=()):
    """Check capability markers in the same file used for the payload pin."""
    with _open_input(path, revision) as stream:
        if not markers or not revision[2]:
            return hashlib.file_digest(stream, "sha256").digest(), False
        with mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as data:
            return hashlib.sha256(data).digest(), all(data.find(marker) >= 0 for marker in markers)


def make_image(output: Path, *, loader: Path, boot: Path, system: Path,
               data: Path | None = None, data_blocks: int = 0, expected_sha256: str = IMAGE_SHA256,
               repair_only: bool = False, runtime: dict[str, Path] | None = None,
               verified_inputs: dict | None = None, slots: dict | None = None,
               ufs_esp: bool = False, require_ufs: bool = False) -> dict:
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

    add_stream("Q8B/BOOT.IMG", BOOT_BYTES, partial(_boot, boot, inputs[boot], 0, BOOT_BYTES, boot_index))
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
            inputs[source] = _revision(source)
            length = inputs[source][2]
            if not 0 < length <= 256 << 20:
                raise ValueError(f"Invalid Recovery runtime length: {name}")
            if universal and name == "KERNEL.BIN":
                digest, universal = _payload_digest(source, inputs[source], (b"q8b-ufs-lun",))
                if require_ufs and not universal:
                    raise ValueError(UFS_REQUIREMENT)
            else:
                digest, _ = _payload_digest(source, inputs[source])
            data_index.extend(RUNTIME_ENTRY.pack(length, digest))
            files["RUNTIME/" + name] = source
            pins["RUNTIME/" + name] = digest.hex()
        files["RUNTIME/FILES.IDX"] = bytes(data_index)
        pins["RUNTIME/FILES.IDX"] = hashlib.sha256(data_index).hexdigest()

    target = UNIVERSAL_TARGET if universal else NVME_TARGET
    magic = media_magic(target, slots=slots is not None)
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
