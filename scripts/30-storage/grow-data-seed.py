#!/usr/bin/env python3
"""Grow a Q8B Data seed on macOS or verify a copied DBRDISK1 and its <output>.json receipt offline."""
import argparse
from contextlib import contextmanager, redirect_stdout
import ctypes
import errno
import fcntl
import hashlib
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import stat
import struct
import subprocess
import sys
import tempfile
from typing import NamedTuple
from uuid import UUID


def data_ranges(stream, logical):
    """Only ENXIO from SEEK_DATA means that the rest of the image is a hole."""
    fd = stream.fileno()
    position = 0
    while position < logical:
        try:
            start = os.lseek(fd, position, os.SEEK_DATA)
        except OSError as error:
            if error.errno == errno.ENXIO:
                return
            raise
        end = min(os.lseek(fd, start, os.SEEK_HOLE), logical)
        if not position <= start < end:
            raise ValueError("Invalid sparse Data extent")
        yield start, end
        position = end


def load_grow():
    # The upstream CLI rounds to GiB. Use its attachment helpers and DBR codec
    # without invoking size selection or importing the rest of the build system.
    scripts = Path(__file__).resolve().parents[2] / "third_party/UniXNU/scripts"
    saved_path, saved_flag = sys.path.copy(), sys.dont_write_bytecode
    try:
        sys.dont_write_bytecode = True
        grow = runpy.run_path(str(scripts / "seed-data-grow.py"))
        # The pinned packer catches all SEEK_DATA errors. Override its iterator
        # in a private module so other users of packed_ramdisk are unaffected.
        spec = importlib.util.spec_from_file_location("q8b_packed_ramdisk", grow["packed_ramdisk"].__file__)
        codec = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(codec)
        codec.data_ranges = data_ranges
        return grow, codec
    finally:
        sys.path[:] = saved_path
        sys.dont_write_bytecode = saved_flag


GROW, packed_ramdisk = load_grow()
PAGE = packed_ramdisk.PAGE


class Seed(NamedTuple):
    size: int
    container: str
    volume: str
    identity: str
    sha256: str
    path: Path
    info: os.stat_result


def check_unchanged(path, info):
    current = path.lstat()
    if not os.path.samestat(info, current) or current.st_ctime_ns != info.st_ctime_ns:
        raise ValueError("Seed or receipt changed during verification")


def container_uuid(header, size):
    if (len(header) < PAGE or struct.unpack_from("<4sI", header, 32) != (b"NXSB", PAGE)
            or not any(header[72:88]) or sum(bool(oid) for oid in struct.unpack_from("<100Q", header, 184)) != 1):
        raise ValueError("Require a 4096-byte APFS container with one volume")
    blocks, = struct.unpack_from("<Q", header, 40)
    if blocks * PAGE != size:
        raise ValueError(f"APFS NXSB holds {blocks} blocks, expected {size // PAGE}")
    return str(UUID(bytes=bytes(header[72:88]))).upper()


def read_regular(path, limit):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or not 0 < info.st_size <= limit:
        raise ValueError("Require a single-link regular file within the size limit")
    with open(path, "rb", opener=lambda name, flags: os.open(name, flags | os.O_NOFOLLOW)) as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError("File changed while opening")
        blob = stream.read(info.st_size)
    if len(blob) != info.st_size:
        raise ValueError("File changed while reading")
    check_unchanged(path, info)
    return blob, info


def read_seed(path):
    blob, info = read_regular(path, packed_ramdisk.MAX_INPUT)
    size, extents = packed_ramdisk.regions(blob)
    if not extents or extents[0][0]:
        raise ValueError("Missing APFS container superblock")
    container = container_uuid(extents[0][1], size)
    # Match UniXNU runtime.seed_uuid, including older copies of the APSB.
    volumes = {bytes(data[i + 240:i + 256]) for _, data in extents for i in range(0, len(data), PAGE)
               if data[i + 32:i + 36] == b"APSB"}
    if len(volumes) != 1 or bytes(16) in volumes:
        raise ValueError("Require exactly one Data volume UUID")
    volume = str(UUID(bytes=volumes.pop())).upper()
    identity = packed_ramdisk.seed_identity(size, extents)
    return Seed(size, container, volume, identity, hashlib.sha256(blob).hexdigest(), path, info), extents


def unpack(raw, size, extents):
    with raw.open("xb") as stream:
        stream.truncate(size)
        for offset, data in extents:
            stream.seek(offset)
            stream.write(data)


def query(*args):
    return plistlib.loads(subprocess.check_output(list(args), timeout=60))


def image_records(raw):
    return [image for image in query("hdiutil", "info", "-plist")["images"]
            if image.get("image-path") == str(raw)]


def check_image(raw, store, writable):
    image, = image_records(raw)
    actual, _ = GROW["attached_devices"](image)
    if store and actual != store:
        raise ValueError("Temporary image changed physical store")
    media = query("diskutil", "info", "-plist", actual)
    if (media["DeviceIdentifier"] != actual or media["ParentWholeDisk"] != actual
            or media["VirtualOrPhysical"] != "Virtual" or media["BusProtocol"] != "Disk Image"
            or media.get("Mounted") or media.get("MountPoint") != ""
            or any(item.get("mount-point") for item in image["system-entities"])):
        raise ValueError("Require the unmounted temporary disk image")
    if writable is not None and (image.get("writeable") is not writable or media.get("Writable") is not writable
                                 or media["Size"] != raw.stat().st_size or media["TotalSize"] != media["Size"]):
        raise ValueError("Wrong temporary image size or access mode")
    return actual


@contextmanager
def attach(raw, expected, *, writable):
    args = ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-nobrowse", "-plist"]
    if not writable:
        args.append("-readonly")
    store = None
    try:
        attached = query(*args, str(raw))
        store, hint = GROW["attached_devices"](attached)
        if any(item.get("mount-point") for item in attached["system-entities"]):
            raise ValueError("Unexpected mounted attachment")
        check_image(raw, store, writable)
        with redirect_stdout(sys.stderr):
            reference = GROW["wait_for_container"](store, expected.container, reference=hint)
        if not re.fullmatch(r"disk[0-9]+", reference) or reference == store or (hint and reference != hint):
            raise ValueError("Unexpected APFS container reference")
        container, = query("diskutil", "apfs", "list", "-plist", reference)["Containers"]
        physical, = container["PhysicalStores"]
        volume, = container["Volumes"]
        if (container["ContainerReference"] != reference or physical["DeviceIdentifier"] != store
                or container["APFSContainerUUID"].upper() != expected.container
                or volume["APFSVolumeUUID"].upper() != expected.volume or volume["Name"] != "Data"
                or not re.fullmatch(reference + r"s[1-9][0-9]*", volume["DeviceIdentifier"])
                or volume.get("MountPoint") or volume.get("Locked") or volume.get("Encryption")
                or volume.get("CryptoMigrationOn")):
            raise ValueError("Unexpected APFS container or Data volume")
        if not writable and container["CapacityCeiling"] != expected.size:
            raise ValueError("Restored APFS capacity differs from target")
        check_image(raw, store, writable)
        yield store, reference
    finally:
        # A device number alone can be recycled. Rebind to our private path
        # even when attachment or parsing the original plist failed.
        if store or image_records(raw):
            verified = check_image(raw, store, None)
            subprocess.check_output(["hdiutil", "detach", verified], timeout=60)
            if image_records(raw):
                raise ValueError("Temporary image still attached")


def inputs(source, target):
    return dict(format="q8b-grown-data-v1", bytes=target, blocks=target // PAGE,
                container_uuid=source.container, volume_uuid=source.volume, base_bytes=source.size,
                base_sha256=source.sha256, base_seed_identity=source.identity)


def check_result(source, result, target):
    if (result.size != target or result.container != source.container or result.volume != source.volume
            or result.identity == source.identity):
        raise ValueError("Wrong grown seed size, APFS UUIDs or seed identity")
    return dict(inputs(source, target), encoded_sha256=result.sha256, seed_identity=result.identity)


def encode(report):
    return (json.dumps(report, sort_keys=True, indent=2) + "\n").encode("ascii")


def read_receipt(receipt, source, target):
    data, info = read_regular(receipt, 4096)
    try:
        saved = json.loads(data)
    except (json.JSONDecodeError, RecursionError) as error:
        raise ValueError("Invalid Data seed receipt") from error
    # Only a complete receipt for these inputs can be recovered after a crash.
    if not isinstance(saved, dict):
        raise ValueError("Invalid Data seed receipt")
    expected = inputs(source, target)
    for key in ("encoded_sha256", "seed_identity"):
        value = saved.get(key)
        if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value):
            raise ValueError(f"Invalid receipt field {key}")
        expected[key] = value
    # Compare canonical bytes to reject duplicate keys, extra fields and floats.
    if data != encode(expected) or saved["seed_identity"] == source.identity:
        raise ValueError("Receipt does not match the verified base and target")
    return saved, info


def rename_exclusive(source, destination, directory):
    """Commit within the locked or private directory without a two-link window."""
    libc = ctypes.CDLL(None, use_errno=True)
    if hasattr(libc, "renameatx_np"):
        rename, flag = libc.renameatx_np, 0x04  # Darwin RENAME_EXCL
    else:
        rename, flag = libc.renameat2, 1  # Linux RENAME_NOREPLACE
    rename.argtypes = [ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_char_p, ctypes.c_uint]
    relative = os.fsencode(source.relative_to(destination.parent))
    if rename(directory, relative, directory, os.fsencode(destination.name), flag):
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error), destination)


def sync_file(path):
    with path.open("rb") as stream:
        os.fsync(stream.fileno())


def publish(candidate, output, report, receipt, previous, directory):
    candidate.chmod(0o600)
    sync_file(candidate)
    data = encode(report)
    if previous is None:
        staged = candidate.with_suffix(".json")
        staged.write_bytes(data)
        staged.chmod(0o600)
        sync_file(staged)
        published = staged.lstat()
        rename_exclusive(staged, receipt, directory)
    else:
        check_unchanged(receipt, previous)
        published = previous
    # The DBR commits the pair. An orphan receipt pins the exact original
    # encoding and logical seed identity even if APFS produces a new image.
    try:
        os.fsync(directory)
        current, info = read_regular(receipt, 4096)
        if not os.path.samestat(published, info) or current != data:
            raise ValueError("Data seed does not match the existing receipt. Restore the original DBR.")
        rename_exclusive(candidate, output, directory)
    except BaseException:
        if (previous is None and candidate.exists() and os.path.lexists(receipt)
                and os.path.samestat(published, receipt.lstat())):
            receipt.unlink()
            os.fsync(directory)
        raise
    os.fsync(directory)


@contextmanager
def destination(output):
    if sys.platform != "darwin":
        # Linux builds can verify a pair even on read-only media.
        yield None
        return
    output.parent.mkdir(parents=True, exist_ok=True)
    directory = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        # Serialize builders through publication without a persistent lock file.
        fcntl.flock(directory, fcntl.LOCK_EX)
        yield directory
    finally:
        os.close(directory)


def grow(base, target, output):
    if type(target) is not int or not 0 < target <= packed_ramdisk.MAX_LOGICAL or target % PAGE:
        raise ValueError("Require a positive 4096-byte multiple up to 1 TiB")
    source, extents = read_seed(base)
    if target <= source.size:
        raise ValueError("Target must be larger than the base seed")
    output = output.parent.resolve() / output.name
    receipt = output.with_name(output.name + ".json")
    with destination(output) as directory:
        previous = None
        if os.path.lexists(receipt):
            saved, previous = read_receipt(receipt, source, target)
        if os.path.lexists(output):
            del extents
            if previous is None:
                raise ValueError("Existing Data seed requires its .json receipt")
            result, _ = read_seed(output)
            report = check_result(source, result, target)
            if report != saved:
                raise ValueError("Existing output does not match the verified receipt")
            check_unchanged(source.path, source.info)
            check_unchanged(result.path, result.info)
            check_unchanged(receipt, previous)
            return dict(report, reused=True)
        if directory is None:
            raise ValueError("Growing a new Data seed requires macOS. Copy both the DBR and its .json receipt.")
        with tempfile.TemporaryDirectory(prefix="q8b-grow-", dir=output.parent) as scratch:
            candidate = Path(scratch) / "data.dbr"
            raw = Path(scratch) / "seed.raw"
            unpack(raw, target, extents)
            del extents
            report = grow_image(source, target, raw, candidate)
            check_unchanged(source.path, source.info)
            publish(candidate, output, report, receipt, previous, directory)
    return dict(report, reused=False)


def grow_image(source, target, raw, candidate):
    with attach(raw, source, writable=True) as (_, reference):
        # The raw media is exactly target bytes. Grow to its last block.
        subprocess.check_output(["diskutil", "apfs", "resizeContainer", reference, "0"], timeout=180)
    with raw.open("rb") as stream:
        if raw.stat().st_size != target or container_uuid(stream.read(PAGE), target) != source.container:
            raise ValueError("Grown APFS container size or UUID changed")
    print(f"Verified APFS NXSB: {target // PAGE} blocks ({target} bytes)", file=sys.stderr, flush=True)
    metadata = packed_ramdisk.pack(raw, candidate)
    result, extents = read_seed(candidate)
    if (metadata["encoded_sha256"] != result.sha256 or
            (target > packed_ramdisk.PLAIN_HASH_LIMIT and metadata["sha256"] != result.identity)):
        raise ValueError("Packed Data seed changed after encoding")
    report = check_result(source, result, target)
    # Verify the actual packed payload, including all sparse regions.
    restored = raw.parent / "restored.raw"
    unpack(restored, target, extents)
    del extents
    with attach(restored, result, writable=False) as (store, _):
        subprocess.check_output(["fsck_apfs", "-n", "/dev/r" + store], timeout=180)
    check_unchanged(result.path, result.info)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--base", required=True, type=Path)
    parser.add_argument("--bytes", required=True, type=int)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(grow(args.base, args.bytes, args.output), indent=2))
    except (OSError, ValueError, KeyError, subprocess.SubprocessError, plistlib.InvalidFileException) as error:
        sys.exit(str(error))
