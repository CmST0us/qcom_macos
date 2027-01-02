"""Validate a QcomMacos Recovery release and preview or write one external USB disk.

Self-contained distribution module. The only writable targets come from the
host inventory. Native discovery and locking are never replaced by file paths
or command-line overrides.
"""
from __future__ import annotations

import argparse
from collections import Counter
from contextlib import contextmanager, ExitStack
from dataclasses import dataclass
import hashlib
import io
import json
import mmap
import os
from pathlib import Path
import plistlib
import re
import stat
import struct
import subprocess
import sys
from uuid import UUID, uuid5
import zipfile
import zlib

from release_names import PREVIOUS_NAMES, RECOVERY_IMAGES, USB_WRITER


MANIFEST = "release.json"
SUMS = "SHA256SUMS"
LOADER = "EFI/BOOT/BOOTAA64.EFI"
NVME_TARGET = "J3 NVMe"
UNIVERSAL_TARGET = "UFS LUN 0 + J3 NVMe"
RECOVERY_START = "Q8B Recovery started".encode("utf-16le")
UFS_LOADER_MARKERS = (RECOVERY_START, "UFS LUN 0".encode("utf-16le"))
WIRED_UFS_MARKERS = (*UFS_LOADER_MARKERS, "--storage ufs --disk ".encode("utf-16le"))
SECTOR = 512
BLOCK = 4096
MIB = 1 << 20
CHUNK = 8 * MIB
PRIMARY = 34 * SECTOR
BACKUP = 33 * SECTOR
ROOT = Path(os.sep)

# v1 wire constants shared with build-recovery-media.py and recovery_fat.py.
DISK_ID = uuid5(UUID("8a4e5138-4200-4d41-834f-533237323032"), "recovery")
ESP_TYPE = UUID("c12a7328-f81f-11d2-ba4b-00a0c93ec93b")
SYSTEM_INDEX = "043253b8efad44296ed65cfe0b53cdc0a0363c82f80e0376470b35d08ef67178"
SYSTEM_SHA = "35b1c581c7074c626b4b3750af93901a988425e42671f1aaeafd7fd6e13de199"
SYSTEM_SIZE = 4_297_728 * BLOCK
TEMPLATE_SHA = "1c69340c75ca59a9912b96ac16112bdd37a7f602ce4b6844c22a946531f509c3"
RUNTIME = ("DARWIN.EFI", "KERNEL.BIN", "TREE.ADT", "ROOT.BIN", "TRUST.BIN", "ADDON.BIN", "SEED.DBR")
SLOT_BYTES = 192 * MIB
SLOT_INDEX = struct.Struct("<8sQ32s32s")
SLOT_HEADER = struct.Struct("<8sIIQ32sII")
SLOT_ENTRY = struct.Struct("<QQ32s")


def _require(condition, reason):
    if not condition:
        raise ValueError(reason)


def media_magic(target, *, slots):
    if target == NVME_TARGET:
        return b"Q8BMED02" if slots else b"Q8BMED01"
    _require(target == UNIVERSAL_TARGET and not slots, "Invalid Recovery installation target")
    return b"Q8BMED03"


def _unique(pairs):
    result = {}
    for key, value in pairs:
        _require(key not in result, "Duplicate JSON key")
        result[key] = value
    return result


def _revision(info):
    _require(stat.S_ISREG(info.st_mode), "Expected regular release files, without links")
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


def _read(stream, offset, size):
    stream.seek(offset)
    data = stream.read(size)
    if len(data) != size:
        raise OSError(f"Short source read at byte {offset}")
    return data


def _gpt(size, capacity):
    """Construct the canonical pair. Only the usable range and disk end grow."""
    _require(type(capacity) is int and size <= capacity < 1 << 63 and capacity % SECTOR == 0,
             "Insufficient or unaligned USB capacity")
    last = capacity // SECTOR - 1
    first = MIB // SECTOR
    table = bytearray(128 * 128)
    struct.pack_into("<16s16sQQQ72s", table, 0, ESP_TYPE.bytes_le, uuid5(DISK_ID, "esp").bytes_le,
                     first, (size - MIB) // SECTOR - 1, 0, "Q8B Recovery".encode("utf-16le"))

    def header(here, other, entries):
        block = bytearray(SECTOR)
        struct.pack_into("<8sIIIIQQQQ16sQIII", block, 0, b"EFI PART", 0x10000, 92, 0, 0,
                         here, other, first, last - first, DISK_ID.bytes_le,
                         entries, 128, 128, zlib.crc32(table))
        struct.pack_into("<I", block, 16, zlib.crc32(block[:92]))
        return bytes(block)

    mbr = bytearray(SECTOR)
    mbr[447:454] = b"\0\x02\0\xee\xff\xff\xff"
    struct.pack_into("<II", mbr, 454, 1, min(last, 0xffffffff))
    mbr[510:] = b"\x55\xaa"
    return bytes(mbr) + header(1, last, 2) + table, bytes(table) + header(last, 1, last - 32)


def _manifest(raw, sums):
    data = json.loads(raw.decode("utf-8"), object_pairs_hook=_unique)
    _require(isinstance(data, dict), "Invalid release.json")
    kind, mode = data.get("kind"), data.get("data_mode")
    _require((kind, mode) in (("minimal", "none"), ("rescue", "none"),
                              ("install", "prebuilt"), ("install", "on-board")), "Invalid Recovery kind or Data mode")
    image = data.get("image")
    name = RECOVERY_IMAGES[kind]
    _require(image in (name, *PREVIOUS_NAMES[name]), "Recovery filename does not match the image kind")
    size = data.get("bytes")
    _require(type(size) is int and 514 * MIB <= size <= (1 << 40) + 2 * MIB and size % MIB == 0,
             "Invalid Recovery size")
    fixed = dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                 layout_version=3, logical_sector_bytes=SECTOR,
                 esp_offset=MIB, esp_bytes=size - 2 * MIB)
    _require(all(type(data.get(k)) is type(v) and data[k] == v for k, v in fixed.items()),
             "Incompatible release.json or image size")
    _require(isinstance(data.get("sha256"), str) and re.fullmatch("[0-9a-f]{64}", data["sha256"]),
             "Invalid image SHA-256")
    expected = f"{data['sha256']}  {image}\n{hashlib.sha256(raw).hexdigest()}  {MANIFEST}\n"
    _require(sums == expected.encode("ascii"), "SHA256SUMS does not match release.json")
    target = data.get("installation_target")
    _require(target == NVME_TARGET or (target == UNIVERSAL_TARGET and "boot_version" not in data
                                       and (kind in ("minimal", "rescue") or mode == "on-board")),
             "Invalid Recovery installation target")
    length = data.get("data_bytes")
    _require(type(length) is int and length >= 0 and length % BLOCK == 0
             and (length > 0) == (mode == "prebuilt"), "Invalid Data length")
    _require(("runtime" in data) == (mode == "on-board"), "Invalid runtime selection")
    if kind != "minimal":
        _require(data.get("system_sha256") == SYSTEM_SHA and data.get("system_index_sha256") == SYSTEM_INDEX,
                 "Wrong System release")
    if "boot_version" in data:
        version = data["boot_version"]
        _require(kind != "minimal" and type(version) is int and 0 < version < 1 << 64 and "pins" in data,
                 "Boot slots require a positive uint64 boot_version and payload pins")
    if "pins" in data:
        pins = data["pins"]
        _require(isinstance(pins, dict) and all(isinstance(value, str) and re.fullmatch("[0-9a-f]{64}", value)
                                               for value in pins.values()), "Invalid payload pins")
    return data


def _check_chain(stream, tables, first, count):
    stop = first + count
    for index in range(first, stop, 16384):
        end = min(index + 16384, stop)
        expected = struct.pack(f"<{end - index}I", *range(index + 1, end), 0x0fffffff if end == stop else end)
        for table in tables:
            _require(_read(stream, table + index * 4, len(expected)) == expected, "Invalid FAT chain")


def _fat_files(stream, metadata):
    """Read v1 8.3 directories, following the actual UEFI path, never offsets alone.

    The four possible directories each fit one cluster. All chains in this
    release are contiguous. Reject overlapping allocations and both bad FATs.
    """
    boot = _read(stream, MIB, 3 * SECTOR)
    sectors = metadata["esp_bytes"] // SECTOR
    fat_size = struct.unpack_from("<I", boot, 36)[0] * SECTOR
    start = MIB + 32 * SECTOR
    base = start + 2 * fat_size
    end = metadata["bytes"] - MIB
    clusters = (end - base) // BLOCK
    _require(boot == _read(stream, MIB + 6 * SECTOR, len(boot)) and boot[:11] == b"\xeb\x58\x90MSWIN4.1"
             and all(boot[n - 2:n] == b"\x55\xaa" for n in (512, 1024, 1536))
             and boot[512:516] == b"RRaA" and boot[996:1000] == b"rrAa"
             and boot[71:90] == b"Q8B INSTALLFAT32   "
             and struct.unpack_from("<HBHBHHBH", boot, 11) == (SECTOR, 8, 32, 2, 0, 0, 0xf8, 0)
             and struct.unpack_from("<II", boot, 28) == (MIB // SECTOR, sectors)
             and struct.unpack_from("<HHIHH", boot, 40) == (0, 0, 2, 1, 6)
             and 65525 <= clusters <= 0x0fffffee and fat_size % BLOCK == 0 and fat_size >= (clusters + 2) * 4,
             "Invalid Recovery FAT32 boot sector or geometry")
    directories = {"": 2}
    files = {}
    allocations = [(2, 1)]
    for path in ("", "EFI", "EFI/BOOT", "Q8B", "RUNTIME"):
        if path not in directories:
            continue
        block = _read(stream, base + (directories[path] - 2) * BLOCK, BLOCK)
        for pos in range(0, BLOCK, 32):
            if not block[pos]:
                break
            short, attr, high, low, length = struct.unpack_from("<11sB8xH4xHI", block, pos)
            if (attr == 8 and not path and short == b"Q8B INSTALL") or (
                    attr == 16 and path and short in (b".          ", b"..         ")):
                continue
            stem, ext = short[:8].rstrip(b" "), short[8:].rstrip(b" ")
            name = (stem + (b"." + ext if ext else b"")).decode("ascii")
            _require(re.fullmatch(r"[A-Z0-9]{1,8}(\.[A-Z0-9]{1,3})?", name), "Invalid FAT short name")
            full = f"{path}/{name}" if path else name
            first = high << 16 | low
            count = max(1, (length + BLOCK - 1) // BLOCK)
            _require(full not in files and full not in directories and 2 <= first <= clusters + 2 - count,
                     "Invalid FAT allocation")
            allocations.append((first, count))
            if attr == 16:
                _require(not length and full in ("EFI", "EFI/BOOT", "Q8B", "RUNTIME"), "Unexpected FAT directory")
                directories[full] = first
            else:
                _require(attr == 32 and 0 < length <= 1 << 30, "Invalid FAT file")
                files[full] = (base + (first - 2) * BLOCK, length)
    _require(LOADER in files, f"Missing default boot path {LOADER}")
    offsets = metadata.get("offsets")
    _require(isinstance(offsets, dict) and all(type(value) is int for value in offsets.values())
             and offsets == {name: item[0] for name, item in files.items()}, "FAT offsets differ from release.json")
    if "pins" in metadata:
        _require(metadata["pins"].keys() == files.keys(), "Payload pins differ from FAT files")
    cursor = 2
    for table in (start, start + fat_size):
        _require(_read(stream, table, 8) == struct.pack("<II", 0x0ffffff8, 0x0fffffff),
                 "Invalid FAT reserved entries")
    for first, count in sorted(allocations):
        _require(first == cursor, "Overlapping or noncanonical FAT allocations")
        cursor += count
        _check_chain(stream, (start, start + fat_size), first, count)
    free = clusters - (cursor - 2)
    _require(struct.unpack_from("<II", boot, 1000) == (free, cursor if free else 0xffffffff),
             "FAT32 free space mismatch")
    return files


def _slot0_offset(stream, boot):
    """Follow EFI/Q8B/SLOT0.BIN inside the production FAT32 BOOT.IMG."""
    bpb = _read(stream, boot, SECTOR)
    _require(struct.unpack_from("<HBHB", bpb, 11) == (SECTOR, 8, 32, 2)
             and struct.unpack_from("<IIHHI", bpb, 32) == (512 * MIB // SECTOR, 1024, 0, 0, 2)
             and bpb[82:90] == b"FAT32   " and bpb[510:] == b"\x55\xaa"
             and bpb == _read(stream, boot + 6 * SECTOR, SECTOR), "Invalid slot ESP geometry")
    fat = boot + 32 * SECTOR
    tables = (fat, fat + 1024 * SECTOR)
    base = fat + 2048 * SECTOR
    limit = (boot + 512 * MIB - base) // BLOCK + 2
    cluster = 2
    for name in (b"EFI        ", b"Q8B        ", b"SLOT0   BIN"):
        _check_chain(stream, tables, cluster, 1)
        directory = _read(stream, base + (cluster - 2) * BLOCK, BLOCK)
        matches = []
        for pos in range(0, BLOCK, 32):
            if not directory[pos]:
                break
            short, attr, high, low, length = struct.unpack_from("<11sB8xH4xHI", directory, pos)
            if short == name:
                matches.append((high << 16 | low, attr, length))
        _require(len(matches) == 1, "Missing or ambiguous SLOT0.BIN path")
        cluster, attr, length = matches[0]
        expected = (32, SLOT_BYTES) if name == b"SLOT0   BIN" else (16, 0)
        _require((attr, length) == expected and 2 <= cluster <= limit - max(1, length // BLOCK),
                 "Invalid SLOT0.BIN allocation")
    _check_chain(stream, tables, cluster, SLOT_BYTES // BLOCK)
    return base + (cluster - 2) * BLOCK


def _check_trial_args(data):
    # BootLog.c init_health and init_slot_health must both be reachable.
    words = data.removesuffix(b"\n").split(b" ")
    keys = {word.partition(b"=")[0] for word in words}
    required = {b"q8b-disk=auto", b"log=1", b"log-display=1", b"q8b-usb=1",
                b"q8b-apfs=1", b"data-persist=2", b"data-fua=1"}
    forbidden = {b"q8b-recovery", b"q8b-ram", b"autoreset", b"q8b-boot"}
    _require(required.issubset(words) and not keys & forbidden and len(words) == len(keys)
             and all(re.fullmatch(rb"[!-~]+", word) for word in words), "Boot arguments disable QBR1")


def check_slot(stream, start, release):
    """Check Q8BSLOT1 contents, including the candidate kernel's QBR1 handoff."""
    header = _read(stream, start, BLOCK)
    limits = ((32, SLOT_BYTES), (8, 16 * MIB - 236), (32, 128 * MIB), (8, 16 * MIB),
              (24, 64 * MIB), (1, 990), (64, 16 * MIB))
    expected = (b"Q8BSLOT1", 1, BLOCK, release, bytes.fromhex(SYSTEM_SHA), len(limits), 0)
    _require(type(release) is int and 0 < release < 1 << 64 and SLOT_HEADER.unpack_from(header) == expected
             and not any(header[SLOT_HEADER.size + len(limits) * SLOT_ENTRY.size:]), "Invalid Q8BSLOT1 header")
    cursor = BLOCK
    missing = {b"q8b-boot\0", b"q8b-slot\0"}
    tail = b""
    for i, (minimum, maximum) in enumerate(limits):
        offset, length, digest = SLOT_ENTRY.unpack_from(header, SLOT_HEADER.size + i * SLOT_ENTRY.size)
        _require(offset == cursor and minimum <= length <= min(maximum, SLOT_BYTES - offset),
                 "Invalid Q8BSLOT1 component extent")
        actual = hashlib.sha256()
        for pos in range(0, length, CHUNK):
            chunk = _read(stream, start + offset + pos, min(CHUNK, length - pos))
            actual.update(chunk)
            if i == 0 and missing:
                # Restrict both markers to the kernel, even across read boundaries.
                window = tail + chunk
                missing = {marker for marker in missing if marker not in window}
                tail = window[-8:]
            if i == 5:
                _check_trial_args(chunk)
        _require(actual.digest() == digest, "Q8BSLOT1 component checksum mismatch")
        padding = -length % BLOCK
        _require(not any(_read(stream, start + offset + length, padding)), "Invalid Q8BSLOT1 padding")
        cursor += length + padding
    _require(not missing, "Kernel lacks the QBR1 slot handoff")


def _check_payload(stream, metadata, files):
    def read(name, limit):
        _require(name in files and files[name][1] <= limit, f"Missing or oversized {name}")
        return _read(stream, *files[name])

    loader = read(LOADER, CHUNK)
    pe = int.from_bytes(loader[60:64], "little")
    markers = ("Wired install", "Wired update", "Q8B listening 54572")
    target = metadata["installation_target"]
    loader_markers = UFS_LOADER_MARKERS if target == UNIVERSAL_TARGET else (RECOVERY_START,)
    if metadata["kind"] == "minimal" and target == UNIVERSAL_TARGET:
        loader_markers = WIRED_UFS_MARKERS
    _require(hashlib.sha256(loader).hexdigest() == metadata.get("firmware_sha256")
             and loader.startswith(b"MZ") and pe >= 64 and loader[pe:pe + 6] == b"PE\0\0\x64\xaa"
             and loader[pe + 24:pe + 26] == b"\x0b\x02" and loader[pe + 92:pe + 94] == b"\x0a\0"
             and all(marker in loader for marker in loader_markers)
             and all(marker.encode("utf-16le") in loader for marker in markers)
             and bytes.fromhex(SYSTEM_INDEX) in loader, "Invalid AArch64 Recovery firmware")
    if metadata["kind"] == "minimal":
        _require(set(files) == {LOADER}, "Unexpected files on minimal media")
        return
    names = {LOADER, "Q8B/BOOT.IMG", "Q8B/BOOT.IDX", "Q8B/SYSTEM.IDX", "Q8B/MEDIA.BIN"}
    mode = metadata["data_mode"]
    if metadata["kind"] == "install":
        for offset in range(0, SYSTEM_SIZE, 1 << 30):
            name = f"Q8B/SYSTEM{offset >> 30:02X}.BIN"
            names.add(name)
            _require(name in files and files[name][1] == min(1 << 30, SYSTEM_SIZE - offset),
                     f"Invalid System segment {name}")
    index = read("Q8B/SYSTEM.IDX", MIB)
    _require(hashlib.sha256(index).hexdigest() == SYSTEM_INDEX, "System index checksum mismatch")
    boot_index = read("Q8B/BOOT.IDX", MIB)
    _require("Q8B/BOOT.IMG" in files and files["Q8B/BOOT.IMG"][1] == 512 * MIB
             and len(boot_index) == 64 * 32, "Invalid boot payload")
    slot_pin = b""
    if "boot_version" in metadata:
        names.update(("Q8B/UPDATE.BIN", "Q8B/SLOTS.IDX"))
        version = metadata["boot_version"]
        _require("Q8B/UPDATE.BIN" in files and files["Q8B/UPDATE.BIN"][1] == SLOT_BYTES,
                 "Missing or invalid UPDATE.BIN")
        slot_index = SLOT_INDEX.pack(b"Q8BUPD01", version, bytes.fromhex(metadata["pins"]["Q8B/UPDATE.BIN"]),
                                     hashlib.sha256(boot_index).digest())
        _require(read("Q8B/SLOTS.IDX", SLOT_INDEX.size) == slot_index, "Invalid SLOTS.IDX")
        slot_pin = hashlib.sha256(slot_index).digest()
        check_slot(stream, files["Q8B/UPDATE.BIN"][0], version)
    extra = b""
    if mode == "prebuilt":
        names.update(("Q8B/DATA.BIN", "Q8B/DATA.IDX"))
        extra = read("Q8B/DATA.IDX", 8192 * 48)
        _require(len(extra) >= 96 and not len(extra) % 48, "Invalid Data index")
    if mode == "on-board":
        names.add("RUNTIME/FILES.IDX")
        runtime = metadata["runtime"]
        _require(isinstance(runtime, dict) and runtime.get("format") == "q8b-recovery-runtime-v1"
                 and runtime.get("board") == metadata["board"]
                 and runtime.get("system_build") == metadata["system_build"]
                 and runtime.get("template_sha256") == TEMPLATE_SHA
                 and set(runtime["files"]) == set(RUNTIME), "Invalid board runtime")
        for name in RUNTIME:
            path = "RUNTIME/" + name
            names.add(path)
            item = runtime["files"][name]
            _require(path in files and files[path][1] == item["bytes"] <= 256 * MIB, "Invalid runtime length")
            extra += struct.pack("<Q32s", item["bytes"], bytes.fromhex(item["sha256"]))
        _require(extra == read("RUNTIME/FILES.IDX", MIB), "Runtime index mismatch")
    _require(set(files) == names, "Recovery contents differ from the declared mode")
    prefix = struct.pack("<8sIIQQQII32s32s32s", media_magic(target, slots=bool(slot_pin)),
                         3, ("none", "prebuilt", "on-board").index(mode),
                         SYSTEM_SIZE, 512 * MIB, metadata["data_bytes"] // BLOCK,
                         len(extra) // 48 if mode == "prebuilt" else 0, files.get("Q8B/DATA.BIN", (0, 0))[1],
                         bytes.fromhex(SYSTEM_INDEX), hashlib.sha256(boot_index).digest(),
                         hashlib.sha256(extra).digest())
    header = read("Q8B/MEDIA.BIN", MIB)
    _require(header == prefix + hashlib.sha256(prefix + slot_pin).digest(), "Wrong Recovery media header")


@dataclass(frozen=True)
class Release:
    image: io.FileIO
    metadata: dict
    revisions: dict
    chunks: tuple

    def check(self):
        for path, revision in self.revisions.items():
            _require(_revision(path.lstat()) == revision, f"Release changed: {path.name}")
        _require(_revision(os.fstat(self.image.fileno())) == self.revisions[Path(self.image.name)],
                 "Open image changed")


def _hash_image(stream, metadata, files):
    size = metadata["bytes"]
    primary, backup = _gpt(size, size)
    _require(_read(stream, 0, PRIMARY) == primary and _read(stream, size - BACKUP, BACKUP) == backup,
             "Invalid protective MBR, primary GPT or backup GPT")
    # Keep only one digest per chunk. Bind each later write to bytes verified
    # before opening the target, even when the open file changes in place.
    digest = hashlib.sha256(primary)
    chunks = []
    pins = {}
    if metadata["kind"] != "minimal":
        pins["Q8B/BOOT.IMG"] = metadata["boot_sha256"]
    if metadata["kind"] == "install":
        pins["Q8B/SYSTEM"] = SYSTEM_SHA
    if "runtime" in metadata:
        pins.update({"RUNTIME/" + name: item["sha256"] for name, item in metadata["runtime"]["files"].items()})
    for name, expected in metadata.get("pins", {}).items():
        _require(name not in pins or pins[name] == expected, f"Conflicting checksum for {name}")
        pins[name] = expected
    if "boot_version" in metadata:
        start = _slot0_offset(stream, files["Q8B/BOOT.IMG"][0])
        files = {**files, "EFI/Q8B/SLOT0.BIN": (start, SLOT_BYTES)}
        pins["EFI/Q8B/SLOT0.BIN"] = pins["Q8B/UPDATE.BIN"]
    hashes = {name: hashlib.sha256() for name in pins}
    ranges = []
    for name, (offset, length) in sorted(files.items(), key=lambda pair: pair[1]):
        if name in hashes:
            ranges.append((offset, offset + length, hashes[name]))
        if name.startswith("Q8B/SYSTEM") and name.endswith(".BIN"):
            ranges.append((offset, offset + length, hashes["Q8B/SYSTEM"]))
        if name == "Q8B/BOOT.IMG":
            index = _read(stream, *files["Q8B/BOOT.IDX"])
            for i, pos in enumerate(range(offset, offset + length, CHUNK)):
                key = f"BOOT.IDX chunk {i}"
                pins[key] = index[i * 32:(i + 1) * 32].hex()
                hashes[key] = hashlib.sha256()
                ranges.append((pos, pos + CHUNK, hashes[key]))
    for offset in range(PRIMARY, size - BACKUP, CHUNK):
        length = min(CHUNK, size - BACKUP - offset)
        data = _read(stream, offset, length)
        digest.update(data)
        chunks.append((offset, length, hashlib.sha256(data).digest()))
        for start, end, file_digest in ranges:
            if start < offset + length and end > offset:
                file_digest.update(memoryview(data)[max(0, start - offset):end - offset])
    digest.update(backup)
    _require(digest.hexdigest() == metadata["sha256"], "Image SHA-256 mismatch")
    for name, expected in pins.items():
        _require(hashes[name].hexdigest() == expected, f"Checksum mismatch for {name}")
    return tuple(chunks)


@contextmanager
def open_release(directory):
    directory = Path(directory).resolve(strict=True)
    revisions = {}
    with ExitStack() as stack:
        def source(name):
            path = directory / name
            revisions[path] = _revision(path.lstat())
            stream = stack.enter_context(path.open("rb", buffering=0))
            _require(_revision(os.fstat(stream.fileno())) == revisions[path], f"Release changed: {name}")
            return stream

        raw = source(MANIFEST).read(MIB + 1)
        _require(len(raw) <= MIB, "Oversized release.json")
        metadata = _manifest(raw, source(SUMS).read(4096))
        image = source(metadata["image"])
        _require(revisions[directory / metadata["image"]][2] == metadata["bytes"], "Recovery image size mismatch")
        files = _fat_files(image, metadata)
        _check_payload(image, metadata, files)
        release = Release(image, metadata, revisions, _hash_image(image, metadata, files))
        release.check()
        yield release


@dataclass(frozen=True)
class Disk:
    name: str
    model: str
    serial: str
    capacity: int
    connection: tuple

    def identity(self, release):
        fields = (self.name, self.model, self.serial, self.capacity, self.connection, release.metadata["sha256"])
        return hashlib.sha256(json.dumps(fields).encode("ascii")).hexdigest()[:32]


def _usable(disks):
    # No guessing when different devices claim the same serial or slot.
    disks = list(disks)
    names = Counter(d.name for d in disks)
    serials = Counter(d.serial.casefold() for d in disks if isinstance(d.serial, str))
    return [d for d in disks if names[d.name] == 1 and type(d.capacity) is int
            and 0 < d.capacity < 1 << 63 and d.capacity % SECTOR == 0
            and isinstance(d.model, str) and d.model.strip() and d.model.isprintable()
            and isinstance(d.serial, str) and d.serial.strip() and d.serial.isprintable()
            and d.serial.casefold() not in ("unknown", "none", "n/a", "default")
            and len(set(d.serial)) > 1 and serials[d.serial.casefold()] == 1
            and d.connection and all(d.connection)]


def _dev(number):
    return f"{os.major(number)}:{os.minor(number)}"


def _linux_disks(paths, sysfs=ROOT / "sys", proc=ROOT / "proc"):
    busy = {_dev(path.stat().st_dev) for path in (*paths, ROOT)}
    for number in busy:
        _require((sysfs / "dev/block" / number).is_dir(), "Cannot resolve the host or source block device")
    mounts = (proc / "self/mountinfo").read_bytes().splitlines()
    _require(mounts and any(row.split()[4] == b"/" for row in mounts), "Missing host mount table")
    busy.update(row.split()[2].decode("ascii") for row in mounts)
    # A mounted Btrfs filesystem can have a synthetic st_dev and multiple
    # backing devices. sysfs exposes the actual members of each live volume.
    btrfs = sysfs / "fs/btrfs"
    if btrfs.is_dir():
        for volume in btrfs.iterdir():
            members = volume / "devices"
            if members.is_dir():
                busy.update((member / "dev").read_text().strip() for member in members.iterdir())
    swaps = (proc / "swaps").read_bytes().splitlines()
    _require(swaps and swaps[0].startswith(b"Filename"), "Missing swap information")
    for row in swaps[1:]:
        device = Path(os.fsdecode(row.split()[0])).stat()
        busy.add(_dev(device.st_rdev if stat.S_ISBLK(device.st_mode) else device.st_dev))
    boot = (proc / "sys/kernel/random/boot_id").read_text().strip()
    for link in (sysfs / "block").iterdir():
        if not re.fullmatch(r"sd[a-z]+", link.name):
            continue
        disk = link.resolve(strict=True)
        if (disk / "removable").read_text().strip() != "1" or (disk / "ro").read_text().strip() != "0":
            continue
        if (disk / "queue/logical_block_size").read_text().strip() != "512":
            continue
        usb = next((p for p in disk.parents if (p / "idVendor").is_file()), None)
        if not usb or (usb / "subsystem").resolve(strict=True) != sysfs / "bus/usb":
            continue
        if not (usb / "serial").is_file() or not (disk / "diskseq").is_file():
            continue
        if not (usb / "removable").is_file() or (usb / "removable").read_text().strip() != "removable":
            continue
        parts = [p for p in disk.iterdir() if re.fullmatch(link.name + r"[0-9]+", p.name)]
        if any((p / "dev").read_text().strip() in busy or any((p / "holders").iterdir()) for p in [disk, *parts]):
            continue
        sequence = int((disk / "diskseq").read_text())
        number = (disk / "dev").read_text().strip()
        yield Disk(link.name, (disk / "device/model").read_text().strip(), (usb / "serial").read_text().strip(),
                   int((disk / "size").read_text()) * SECTOR, (number, sequence, boot, usb.name,
                                                              (usb / "devnum").read_text().strip()))


def _mac_media():
    # IOMedia's registry entry ID changes on re-attachment, unlike its BSD name.
    tree = plistlib.loads(subprocess.check_output(
        [ROOT / "usr/sbin/ioreg", "-a", "-r", "-l", "-c", "IOUSBHostDevice"], timeout=30))

    def walk(nodes, usb=None):
        for node in nodes:
            # Interfaces also report idVendor and idProduct. Only device
            # nodes own a serial. Never inherit a hub's ID for a serial-less stick.
            parent = node if "bDeviceClass" in node or "USB Serial Number" in node else usb
            name = node.get("BSD Name", "")
            if (parent and re.fullmatch(r"disk[0-9]+", name) and node.get("Whole") is True
                    and node.get("Writable") is True and node.get("Removable") is True
                    and node.get("Preferred Block Size") == SECTOR and parent.get("USB Serial Number")):
                yield Disk(name, parent.get("USB Product Name"), parent["USB Serial Number"], node["Size"],
                           (node["IORegistryEntryID"], parent["IORegistryEntryID"], parent["locationID"],
                            str(node["BSD Minor"])))
            yield from walk(node.get("IORegistryEntryChildren", []), parent)

    return list(walk(tree))


def _diskutil(*args):
    return plistlib.loads(subprocess.check_output([ROOT / "usr/sbin/diskutil", *args], timeout=30))


def _mac_disks(paths):
    protected = {p.stat().st_dev for p in (*paths, ROOT)}
    mounts = subprocess.check_output([ROOT / "sbin/mount"], timeout=30).splitlines()
    _require(any(b" on / (" in row for row in mounts), "Missing macOS mount table")
    mounted = {os.fsdecode(row.split(b" on ", 1)[0]) for row in mounts}
    listing = _diskutil("list", "-plist", "external", "physical")["AllDisksAndPartitions"]
    for disk in _mac_media():
        rows = [row for row in listing if row["DeviceIdentifier"] == disk.name]
        if len(rows) != 1 or any(re.fullmatch(disk.name + r"(s[0-9]+)*", Path(p).name) for p in mounted):
            continue
        info = _diskutil("info", "-plist", disk.name)
        if (info.get("DeviceIdentifier") != disk.name or info.get("Whole") is not True
                or info.get("Internal") is not False or info.get("BusProtocol") != "USB"
                or info.get("RemovableMedia") is not True or info.get("DeviceBlockSize") != SECTOR
                or info.get("TotalSize") != disk.capacity or info.get("Writable") is not True
                or info.get("VirtualOrPhysical") != "Physical"):
            continue
        # Composite containers may be mounted under other BSD names.
        for part in [rows[0], *rows[0].get("Partitions", [])]:
            name = part["DeviceIdentifier"]
            if (not re.fullmatch(disk.name + r"(s[0-9]+)?", name) or part.get("MountPoint")
                    or part.get("Content") in ("Apple_APFS", "Apple_CoreStorage", "Apple_RAID", "Apple_RAID_Offline")
                    or (ROOT / "dev" / name).stat().st_rdev in protected):
                break
            volume = info if name == disk.name else _diskutil("info", "-plist", name)
            if (volume.get("DeviceIdentifier") != name or volume.get("Mounted") or volume.get("MountPoint")
                    or volume.get("APFSContainerReference") or volume.get("ParentWholeDisk") != disk.name):
                break
        else:
            yield disk


# A drive letter is neither a disk identifier nor proof of dismount. Windows
# accepts only RAW media with no partitions or volumes to lock. Compare this
# inventory with the physical drive descriptor after opening it with share=0.
_WINDOWS_SCAN = r"""
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = [Text.UTF8Encoding]::new($false)
$protected = @(
    foreach ($file in (ConvertFrom-Json $env:QCOM_MACOS_USB_INPUTS)) {
        $volume = Get-Volume -FilePath $file
        $part = @(Get-Partition -Volume $volume)
        if ($part.Count -ne 1 -or $null -eq $part[0].DiskNumber) { throw 'Cannot resolve input disk' }
        $part[0].DiskNumber
    }
)
$drives = @(Get-CimInstance Win32_DiskDrive)
$partitions = @(Get-CimInstance -Namespace root/Microsoft/Windows/Storage -ClassName MSFT_Partition)
$results = @(foreach ($disk in (Get-CimInstance -Namespace root/Microsoft/Windows/Storage -ClassName MSFT_Disk)) {
    if ($disk.BusType -ne 7 -or $disk.Number -in $protected -or $disk.Number -in $partitions.DiskNumber) { continue }
    $device = @($drives | Where-Object Index -eq $disk.Number)
    if ($device.Count -ne 1 -or 7 -notin $device[0].Capabilities -or $device[0].Partitions -ne 0) { continue }
    $id = $device[0].PNPDeviceID
    $parent = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_Parent).Data
    if ($parent -notlike 'USB\VID_*') { continue }
    $caps = (Get-PnpDeviceProperty -InstanceId $parent -KeyName DEVPKEY_Device_Capabilities).Data
    if (($caps -band 4) -ne 4) { continue }
    $arrival = (Get-PnpDeviceProperty -InstanceId $id -KeyName DEVPKEY_Device_LastArrivalDate).Data
    [pscustomobject]@{
        number=$disk.Number
        usb=$disk.BusType
        model=$disk.FriendlyName
        serial=$disk.SerialNumber
        size=$disk.Size
        sector=$disk.LogicalSectorSize
        style=$disk.PartitionStyle
        partitions=$disk.NumberOfPartitions
        boot=$disk.IsBoot
        system=$disk.IsSystem
        startup=$disk.BootFromDisk
        cluster=$disk.IsClustered
        offline=$disk.IsOffline
        readonly=$disk.IsReadOnly
        pnp=$id
        parent=$parent
        arrival=$arrival.ToFileTimeUtc()
    }
})
ConvertTo-Json -InputObject $results -Compress
"""


def _powershell(command, **values):
    shell = Path(os.environ["SystemRoot"]) / "System32/WindowsPowerShell/v1.0/powershell.exe"
    return subprocess.check_output([str(shell), "-NoProfile", "-NonInteractive", "-Command", command],
                                   env={**os.environ, **values}, timeout=60).decode("utf-8-sig").strip()


def _windows_disks(paths):
    rows = json.loads(_powershell(_WINDOWS_SCAN, QCOM_MACOS_USB_INPUTS=json.dumps([str(p) for p in paths])),
                      object_pairs_hook=_unique)
    _require(isinstance(rows, list), "Missing Windows inventory")
    for row in rows:
        if (row["usb"] != 7 or row["sector"] != SECTOR or row["style"] != 0 or row["partitions"] != 0
                or any(row[key] is not False for key in ("boot", "system", "startup", "cluster", "offline", "readonly"))
                or type(row["number"]) is not int or row["number"] < 0
                or not isinstance(row["serial"], str) or not row["pnp"] or not row["parent"]
                or type(row["arrival"]) is not int or row["arrival"] <= 0):
            continue
        yield Disk(f"PhysicalDrive{row['number']}", row["model"], row["serial"].strip(), row["size"],
                   (row["pnp"], row["parent"], row["arrival"]))


def inventory(release=None):
    """List candidates before media selection. The writer supplies its verified release on every scan."""
    entry = Path(sys.argv[0]).resolve(strict=True)
    module = Path(getattr(__loader__, "archive", __file__)).resolve(strict=True)
    paths = {entry, module, Path(sys.executable).resolve(strict=True)}
    if release is not None:
        paths.update(release.revisions)
    if sys.platform == "win32":
        return _usable(_windows_disks(paths))
    paths.add(Path.cwd())
    if sys.platform == "darwin":
        return _usable(_mac_disks(paths))
    if sys.platform == "linux":
        return _usable(_linux_disks(paths))
    raise ValueError("Supported hosts are Windows, macOS and Linux")


def _unix_check(fd, disk):
    import fcntl

    def ioctl(code, size):
        return int.from_bytes(fcntl.ioctl(fd, code, bytes(size)), sys.byteorder)

    opened = os.fstat(fd)
    if sys.platform == "linux":
        # linux/fs.h: BLKGETDISKSEQ, BLKSSZGET, BLKGETSIZE64, BLKROGET.
        _require(stat.S_ISBLK(opened.st_mode) and _dev(opened.st_rdev) == disk.connection[0]
                 and ioctl(0x80081280, 8) == disk.connection[1] and ioctl(0x1268, 4) == SECTOR
                 and ioctl(0x80001272 | (struct.calcsize("P") << 16), 8) == disk.capacity and ioctl(0x125e, 4) == 0,
                 "Linux USB identity or geometry changed")
    else:
        # Darwin sys/disk.h: DKIOCGETBLOCKSIZE, BLOCKCOUNT, LOCATION, ISWRITABLE.
        _require(stat.S_ISCHR(opened.st_mode) and str(os.minor(opened.st_rdev)) == disk.connection[3]
                 and ioctl(0x40046418, 4) == SECTOR and ioctl(0x40086419, 8) * SECTOR == disk.capacity
                 and ioctl(0x40086421, 8) == 1 and ioctl(0x4004641d, 4) == 1,
                 "macOS USB identity or geometry changed")


class _UnixDevice:
    def __init__(self, fd, disk):
        self.fd = fd
        self.disk = disk

    def transfer(self, offset, view, write):
        if sys.platform == "linux" and write:
            # A card reader can outlive a media change on the same descriptor.
            import fcntl
            sequence = fcntl.ioctl(self.fd, 0x80081280, bytes(8))
            _require(int.from_bytes(sequence, sys.byteorder) == self.disk.connection[1], "USB media changed")
        if os.lseek(self.fd, offset, os.SEEK_SET) != offset:
            raise OSError("USB seek failed")
        if write:
            return os.write(self.fd, view)
        return os.readv(self.fd, [view])

    def flush(self):
        if sys.platform == "darwin":
            import fcntl
            fcntl.ioctl(self.fd, 0x20006416)  # DKIOCSYNCHRONIZECACHE on raw media.
        else:
            os.fsync(self.fd)


class _WindowsDevice:
    """Synchronous, unbuffered physical drive I/O on a single exclusive HANDLE."""

    def __init__(self, kernel, handle):
        self.kernel = kernel
        self.handle = handle

    def ioctl(self, code, size, request=b""):
        import ctypes as ct
        result = ct.create_string_buffer(size)
        count = ct.c_uint32()
        if not self.kernel.DeviceIoControl(self.handle, code, request, len(request),
                                           result, size, ct.byref(count), None):
            raise ct.WinError(ct.get_last_error())
        return result.raw[:count.value]

    def check(self, disk):
        # winioctl.h: STORAGE_DEVICE_DESCRIPTOR, STORAGE_HOTPLUG_INFO,
        # STORAGE_DEVICE_NUMBER, DISK_GEOMETRY_EX and DRIVE_LAYOUT_INFORMATION_EX.
        desc = self.ioctl(0x2d1400, 4096, bytes(12))
        serial, bus = struct.unpack_from("<II", desc, 24)
        _require(bus == 7 and desc[10] == 1 and 36 <= serial < len(desc) and b"\0" in desc[serial:]
                 and desc[serial:].split(b"\0", 1)[0].decode("ascii").strip() == disk.serial,
                 "Windows USB descriptor mismatch")
        hotplug = self.ioctl(0x2d0c14, 8)
        device, number, partition = struct.unpack("<III", self.ioctl(0x2d1080, 12))
        sector, capacity = struct.unpack_from("<IQ", self.ioctl(0x700a0, 4096), 20)
        _require(hotplug[4] and hotplug[6] and device == 7 and partition == 0
                 and f"PhysicalDrive{number}" == disk.name and (sector, capacity) == (SECTOR, disk.capacity)
                 and struct.unpack_from("<II", self.ioctl(0x70050, 4096)) == (2, 0),
                 "Windows target must be the selected removable RAW disk without partitions")
        arrival = _powershell("$ErrorActionPreference='Stop'\n"
                              "$present = @(Get-PnpDevice -PresentOnly -InstanceId $env:QCOM_MACOS_USB_INSTANCE)\n"
                              "if ($present.Count -ne 1) {throw 'USB disconnected'}\n"
                              "(Get-PnpDeviceProperty -InstanceId $env:QCOM_MACOS_USB_INSTANCE "
                              "-KeyName DEVPKEY_Device_LastArrivalDate).Data.ToFileTimeUtc()",
                              QCOM_MACOS_USB_INSTANCE=disk.connection[0])
        _require(arrival == str(disk.connection[2]), "Windows USB reconnected")

    def transfer(self, offset, view, write):
        import ctypes as ct
        count = ct.c_uint32()
        buffer = ct.c_void_p(ct.addressof(ct.c_char.from_buffer(view)))
        operation = self.kernel.WriteFile if write else self.kernel.ReadFile
        if (not self.kernel.SetFilePointerEx(self.handle, ct.c_int64(offset), None, 0)
                or not operation(self.handle, buffer, len(view), ct.byref(count), None)):
            raise ct.WinError(ct.get_last_error())
        return count.value

    def flush(self):
        import ctypes as ct
        if not self.kernel.FlushFileBuffers(self.handle):
            raise ct.WinError(ct.get_last_error())


@contextmanager
def _exclusive(disk, release):
    if sys.platform == "win32":
        import ctypes as ct
        kernel = ct.WinDLL("kernel32", use_last_error=True)
        kernel.CreateFileW.argtypes = [ct.c_wchar_p, ct.c_uint32, ct.c_uint32, ct.c_void_p,
                                       ct.c_uint32, ct.c_uint32, ct.c_void_p]
        kernel.CreateFileW.restype = ct.c_void_p
        # GENERIC_READ | GENERIC_WRITE, no sharing, OPEN_EXISTING,
        # FILE_FLAG_WRITE_THROUGH | FILE_FLAG_NO_BUFFERING.
        handle = ct.c_void_p(kernel.CreateFileW("\\\\.\\" + disk.name, 0xc0000000, 0, None, 3, 0xa0000000, None))
        if handle.value in (None, ct.c_void_p(-1).value):
            raise ct.WinError(ct.get_last_error())
        try:
            device = _WindowsDevice(kernel, handle)
            device.check(disk)
            yield device
        finally:
            if not kernel.CloseHandle(handle):
                raise ct.WinError(ct.get_last_error())
        return

    flags = os.O_RDWR | os.O_NOFOLLOW
    if sys.platform == "linux":
        name = disk.name
        flags |= os.O_EXCL | os.O_DIRECT
    else:
        name = "r" + disk.name
        flags |= os.O_EXLOCK | os.O_NONBLOCK
    fd = os.open(ROOT / "dev" / name, flags)
    try:
        if sys.platform == "linux":
            import fcntl
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        _unix_check(fd, disk)
        # diskutil may need to open the device. Under O_EXLOCK, query IOKit
        # only. Reject removed/re-enumerated media even if the size agrees.
        current = inventory(release) if sys.platform == "linux" else _usable(_mac_media())
        _require(disk in current, "USB reconnected or became busy")
        yield _UnixDevice(fd, disk)
    finally:
        os.close(fd)


def _write(device, disk, release):
    size = release.metadata["bytes"]
    primary, backup = _gpt(size, disk.capacity)
    with mmap.mmap(-1, CHUNK) as buffer:
        # Page-aligned storage for O_DIRECT and FILE_FLAG_NO_BUFFERING.
        def transfer(offset, length, data=None):
            _require(0 <= offset <= disk.capacity - length and offset % SECTOR == length % SECTOR == 0,
                     "USB I/O outside the selected disk")
            with memoryview(buffer)[:length] as view:
                if data is not None:
                    view[:] = data
                if device.transfer(offset, view, data is not None) != length:
                    raise OSError(f"Short USB transfer at byte {offset}")
                return hashlib.sha256(view).digest() if data is None else None

        def commit(offset, data):
            release.check()
            transfer(offset, len(data), data)
            device.flush()
            if transfer(offset, len(data)) != hashlib.sha256(data).digest():
                raise OSError(f"GPT readback mismatch at byte {offset}")

        release.check()
        for offset, length, expected in release.chunks:
            data = _read(release.image, offset, length)
            _require(hashlib.sha256(data).digest() == expected, f"Source changed at byte {offset}")
            transfer(offset, length, data)
        # Even one extra sector can make the old and relocated tables overlap.
        stale = bytes(min(BACKUP, disk.capacity - size))
        if stale:
            transfer(size - BACKUP, len(stale), stale)
        device.flush()
        for offset, length, expected in release.chunks:
            if transfer(offset, length) != expected:
                raise OSError(f"USB readback mismatch at byte {offset}")
        if stale and transfer(size - BACKUP, len(stale)) != hashlib.sha256(stale).digest():
            raise OSError("Stale GPT readback mismatch")
        commit(disk.capacity - BACKUP, backup)
        commit(0, primary)
        release.check()


def _release_details(info):
    version = f"  boot_version={info['boot_version']}" if "boot_version" in info else ""
    return f"  installation_target={info['installation_target']}{version}"


def deploy(release, *, target=None, write=False, confirm_id=None, confirm_bytes=None):
    info = release.metadata
    print(f"Verified {info['image']}  {info['kind']}  Data={info['data_mode']}  {info['bytes']} bytes  "
          f"sha256={info['sha256']}{_release_details(info)}", flush=True)
    disks = inventory(release)
    if target is not None:
        disks = [disk for disk in disks if disk.name == target]
        _require(len(disks) == 1, "Target missing, ambiguous, in use or ineligible")
    if not disks:
        print("No eligible unmounted removable USB disks")
    for disk in disks:
        print(f"{disk.name}  {disk.model!r}  serial={disk.serial!r}  bytes={disk.capacity}  sector=512")
        if disk.capacity < info["bytes"]:
            _require(target is None, "Insufficient USB capacity")
            print("  Insufficient capacity")
            continue
        print(f"  id={disk.identity(release)}  ESP bytes={info['esp_bytes']}  "
              f"backup GPT LBA={disk.capacity // SECTOR - 1}", flush=True)
    if not write:
        print("Read-only preview")
        return
    _require(target is not None and len(disks) == 1, "Select exactly one target")
    disk = disks[0]
    _require(confirm_bytes == disk.capacity and confirm_id == disk.identity(release),
             "Confirm the exact byte count and ID from a fresh preview")
    release.check()
    _require(disk in inventory(release), "USB reconnected or became busy")
    with _exclusive(disk, release) as device:
        print(f"Replacing {disk.name} with {info['image']}", flush=True)
        _write(device, disk, release)
    print(f"Verified all written bytes and both GPTs on {disk.name}")


def _package(output):
    _require(output.suffix == ".zip" and not getattr(__loader__, "archive", None),
             "Build a new .zip from the source or extracted writer")
    if os.name == "nt":
        reserved = os.path.isreserved(output) if hasattr(os.path, "isreserved") else output.is_reserved()
        _require(not reserved and not output.drive.startswith(("\\\\.\\", "\\\\?\\")), "Reserved ZIP path")
    bundle = io.BytesIO()
    module = Path(__file__).resolve()
    wrapper = module.with_name("write-recovery-usb.py")
    if not wrapper.is_file():
        wrapper = module.parent.parent / "40-deploy" / wrapper.name
    with zipfile.ZipFile(bundle, "w") as archive:
        entry = "from recovery_usb import main\nraise SystemExit(main())\n"
        archive.writestr(zipfile.ZipInfo("__main__.py"), entry)
        archive.writestr(zipfile.ZipInfo("release_names.py"), module.with_name("release_names.py").read_bytes())
        archive.writestr(zipfile.ZipInfo("recovery_usb.py"), module.read_bytes())
        archive.writestr(zipfile.ZipInfo(wrapper.name), wrapper.read_bytes())
    stream = output.open("xb")
    created = os.fstat(stream.fileno())
    try:
        with stream:
            stream.write(bundle.getvalue())
            stream.flush()
            os.fsync(stream.fileno())
    except BaseException:
        if output.exists() and os.path.samestat(created, output.lstat()):
            output.unlink()
        raise


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False, epilog=(
        "Linux requires block-backed host/input paths, diskseq and a removable USB port. "
        "macOS requires a physical external disk with a USB serial and IOKit identity. "
        "Windows requires a RAW disk without partitions and Storage/PnP PowerShell cmdlets. "
        "Ambiguous, mounted, internal, fixed and non-512-byte disks are excluded. "
        "Native device access requires existing OS permissions."))
    parser.add_argument("--release", type=Path, help="Three-file release directory (default: beside this entry point)")
    parser.add_argument("--target", help="Exact USB disk name from the read-only preview")
    parser.add_argument("--confirm-id", help="Preview ID bound to the USB connection and image")
    parser.add_argument("--confirm-bytes", type=int, help="Exact USB capacity in bytes")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--package", type=Path, metavar="WRITER.zip", help="Package the standalone writer in a ZIP or output directory")
    mode.add_argument("--verify-only", action="store_true", help="Verify all release files without device discovery")
    mode.add_argument("--dry-run", action="store_true", help="List or preview only (default)")
    mode.add_argument("--write", action="store_true", help="Destroy the selected disk's contents after confirmation")
    args = parser.parse_args(argv)
    confirmation = (args.confirm_id, args.confirm_bytes)
    if args.write and (not args.target or None in confirmation):
        parser.error("--write requires --target, --confirm-id and --confirm-bytes")
    if not args.write and confirmation != (None, None):
        parser.error("Confirmations require --write")
    if ((args.package or args.verify_only) and args.target is not None) or (args.package and args.release):
        parser.error("Choose packaging, release-only verification, or a USB target")
    try:
        if args.package:
            target = args.package
            if target.is_dir() and not target.is_symlink():
                target = target / USB_WRITER
            _package(target)
            return 0
        with open_release(args.release or Path(sys.argv[0]).resolve().parent) as release:
            if args.verify_only:
                info = release.metadata
                print(f"Verified {info['image']}  sha256={info['sha256']}{_release_details(info)}")
            else:
                deploy(release, target=args.target, write=args.write, confirm_id=args.confirm_id,
                       confirm_bytes=args.confirm_bytes)
    except (OSError, ValueError, KeyError, TypeError, RuntimeError, struct.error, IndexError, OverflowError,
            plistlib.InvalidFileException, subprocess.SubprocessError) as exc:
        print(f"[Recovery USB] {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
