#!/usr/bin/env python3
"""Build the full native APFS Data partition for a Q8B first installation."""
import argparse
from contextlib import contextmanager
import errno
import hashlib
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import zlib

ROOT = Path(__file__).resolve().parents[2]
UNIXNU = ROOT / "third_party/UniXNU"
OS_IMAGE = UNIXNU / "out/ipsw/26C5035r/141-22233-021.dmg"
OS_DIGEST = "40d8282eb8650da9b4d7437a981764c48d47ee4bdc5b8b362248f25ecbce0e70"
TEMPLATE = Path("System/Library/Templates/Data")
# Preserve the 26C5035r template layout. Signed bundles need one link at the
# directory boundary so their contents stay together on the system volume.
SYSTEM_DIRECTORIES = {"Library/Apple", "Library/Application Support/Apple",
                      "Library/Documentation", "Library/WebServer"}
LOCAL_FILES = ("private/", "Users/", "Library/Preferences/", "Library/Keychains/")

sys.path.insert(0, str(ROOT / "scripts/lib"))
import apfs_partition as apfs  # noqa: E402
from ufs_layout import BLOCK, DATA_IMAGE, FULL  # noqa: E402


def _check_inputs():
    if sys.platform != "darwin":
        raise ValueError("Creating APFS Data requires macOS")
    if FULL.page_first != FULL.store_first or FULL.data_pages != FULL.log_first - FULL.store_first:
        raise ValueError("Expected the full native Data partition")
    if not OS_IMAGE.is_file() or OS_IMAGE.is_symlink():
        raise ValueError(f"Missing regular 26C5035r OS image at {OS_IMAGE}")
    digest = hashlib.sha256()
    with OS_IMAGE.open("rb") as source:
        for chunk in iter(lambda: source.read(4 << 20), b""):
            digest.update(chunk)
    if digest.hexdigest() != OS_DIGEST:
        raise ValueError("Expected the pinned 26C5035r OS DMG")


def _query(*args):
    return plistlib.loads(subprocess.check_output(args, timeout=90))


def _store(info):
    # hdiutil can report the synthesized APFS container before the backing image.
    devices = set()
    for item in info["system-entities"]:
        device = Path(item.get("dev-entry", ""))
        if device.parent != Path(os.devnull).parent or not re.fullmatch(r"disk[0-9]+", device.name):
            continue
        if item.get("content-hint", "").upper() != "EF57347C-0000-11AA-AA11-00306543ECAC":
            devices.add(device.name)
    if len(devices) != 1:
        raise ValueError("Ambiguous raw disk image attachment")
    return devices.pop()


def _images(raw):
    return [entry for entry in _query("hdiutil", "info", "-plist")["images"]
            if entry.get("image-path") == str(raw)]


@contextmanager
def _template(point):
    """Read the pinned system image. Detach only our own private mount."""
    existing = _images(OS_IMAGE)
    try:
        if existing:
            image, = existing
            if image["writeable"]:
                raise ValueError("OS image already mounted writable")
            system, = (Path(item["mount-point"]) for item in image["system-entities"]
                       if "mount-point" in item and (Path(item["mount-point"]) / TEMPLATE).is_dir())
        else:
            point.mkdir()
            _query("hdiutil", "attach", "-readonly", "-nobrowse", "-owners", "on",
                   "-mountpoint", str(point), "-plist", str(OS_IMAGE))
            system = point
        source = system / TEMPLATE
        if (not system.is_mount() or not os.statvfs(system).f_flag & os.ST_RDONLY
                or not (system / "sbin/launchd").is_file() or not (system / "usr/share/firmlinks").is_file()
                or not source.is_dir()):
            raise ValueError("Missing read-only macOS Data template")
        yield source
    finally:
        if not existing and point.is_mount():
            subprocess.check_output(["hdiutil", "detach", point], timeout=90)


def _template_entries(source):
    """Collect the local copy list and the links without traversing symlinks."""
    local = ["."]
    links = []
    pending = [source]
    while pending:
        for path in sorted(pending.pop().iterdir()):
            relative = path.relative_to(source).as_posix()
            if "\n" in relative or "\r" in relative:
                raise ValueError("Invalid filename in template copy list")
            info = path.lstat()
            directory = stat.S_ISDIR(info.st_mode)
            if ((directory and relative in SYSTEM_DIRECTORIES)
                    or (stat.S_ISREG(info.st_mode) and not relative.startswith(LOCAL_FILES))):
                links.append((relative, info.st_uid, info.st_gid))
                continue
            local.append("./" + relative)
            if directory:
                pending.append(path)
    return local, links


def _populate(source, mount):
    # Copy only the mutable files and original links, preserving modes, owners,
    # extended attributes and ACLs. No deleted file data enters the sparse image.
    local, links = _template_entries(source)
    listing = mount.parent / "files.txt"
    bom = mount.parent / "files.bom"
    listing.write_text("\n".join(local) + "\n", encoding="utf-8")
    subprocess.run(["mkbom", "-s", "-i", listing, bom], check=True, timeout=60)
    subprocess.run(["ditto", "--preserveHFSCompression", "--bom", bom, source, mount],
                   check=True, timeout=600)
    previous = os.umask(0o022)
    try:
        for relative, uid, gid in links:
            path = mount / relative
            path.symlink_to(Path("/") / TEMPLATE / relative)
            os.lchown(path, uid, gid)
    finally:
        os.umask(previous)

    # Host indexing services can race the final unmount.
    for name in (".fseventsd", ".Spotlight-V100"):
        path = mount / name
        for attempt in range(10):
            if not path.is_dir():
                break
            if name == ".fseventsd":
                (path / "no_log").touch()
            try:
                shutil.rmtree(path)
                break
            except OSError as error:
                if error.errno not in (errno.ENOTEMPTY, errno.ENOENT) or attempt == 9:
                    raise
                time.sleep(0.1)


def _check_store(raw, store, image, writable):
    if _store(image) != store:
        raise ValueError("Temporary APFS disk image binding changed")
    info = _query("diskutil", "info", "-plist", store)
    if (info["DeviceIdentifier"] != store or info["ParentWholeDisk"] != store
            or info["VirtualOrPhysical"] != "Virtual" or info["BusProtocol"] != "Disk Image"
            or info.get("Mounted") or info.get("MountPoint") or info["Size"] != FULL.data_bytes
            or info["TotalSize"] != raw.stat().st_size or info["TotalSize"] != info["Size"]
            or info["Writable"] is not writable or image["writeable"] is not writable):
        raise ValueError("Expected a private full-length raw disk image")


def _check_mount(mount, store):
    info = _query("diskutil", "info", "-plist", str(mount))
    ref = info["ParentWholeDisk"]
    container, = _query("diskutil", "apfs", "list", "-plist", ref)["Containers"]
    physical, = container["PhysicalStores"]
    volume, = container["Volumes"]
    if (not re.fullmatch(r"disk[0-9]+", ref) or ref == store
            or not re.fullmatch(ref + r"s[1-9][0-9]*", info["DeviceIdentifier"])
            or container["ContainerReference"] != ref or physical["DeviceIdentifier"] != store
            or container["CapacityCeiling"] != FULL.data_bytes or volume["Name"] != "Data"
            or info["DeviceIdentifier"] != volume["DeviceIdentifier"] or volume.get("Encryption")
            or volume.get("Locked") or volume.get("Roles") or info["MountPoint"] != str(mount)
            or not mount.is_mount() or info.get("GlobalPermissionsEnabled") is False):
        raise ValueError("Unexpected APFS physical store, capacity, volume or mount")


@contextmanager
def _attach(raw, *, mount=None, readonly=False):
    args = ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nobrowse", "-plist"]
    if readonly:
        args.append("-readonly")
    if mount is None:
        args.append("-nomount")
    else:
        mount.mkdir(exist_ok=True)
        args.extend(("-owners", "on", "-mountpoint", str(mount)))
    store = None
    try:
        store = _store(_query(*args, str(raw)))
        image, = _images(raw)
        _check_store(raw, store, image, not readonly)
        if mount is not None:
            _check_mount(mount, store)
            if bool(os.statvfs(mount).f_flag & os.ST_RDONLY) != readonly:
                raise ValueError("Unexpected APFS mount access")
        elif any(entity.get("mount-point") for entity in image["system-entities"]):
            raise ValueError("Unexpected mounted volume on the raw image")
        yield store
    finally:
        # Resolve the private image path again, even after a failed attach.
        images = _images(raw)
        if images:
            image, = images
            current = _store(image)
            if store is not None and store != current:
                raise ValueError("Temporary image changed before detach")
            subprocess.check_output(["hdiutil", "detach", current], timeout=90)
            if _images(raw):
                raise ValueError("Temporary disk image still attached")


def _runs(source, size, descriptors):
    """Include the complete checkpoint ring, even where the backing file has holes."""
    fd = source.fileno()
    position = 0
    runs = []
    used = 0
    while position < size:
        try:
            start = os.lseek(fd, position, os.SEEK_DATA)
        except OSError as error:
            if error.errno == errno.ENXIO:
                break
            raise
        end = os.lseek(fd, start, os.SEEK_HOLE)
        if not position <= start < end <= size or (start | end) % BLOCK:
            raise ValueError("Invalid sparse filesystem extent")
        for base in range(start, end, 1 << 20):
            length = min(1 << 20, end - base)
            chunk = os.pread(fd, length, base)
            if len(chunk) != length:
                raise ValueError("Raw APFS volume changed during packing")
            for offset in range(0, length, BLOCK):
                if chunk[offset:offset + BLOCK] == apfs.ZERO:
                    continue
                block = (base + offset) // BLOCK
                if runs and runs[-1][1] == block:
                    runs[-1][1] += 1
                else:
                    runs.append([block, block + 1])
                used += BLOCK
                if used > apfs.MAX_IMAGE:
                    raise ValueError("APFS template is unexpectedly large")
        position = end
    if not runs or runs[0][0] or used == size:
        raise ValueError("Require a sparse APFS container beginning at block zero")
    # A previous installation may have newer, valid checkpoints in slots
    # that are empty on this volume. APFS examines the entire descriptor area.
    runs.append(list(descriptors))
    merged = []
    for start, end in sorted(runs):
        if merged and start <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], end)
        else:
            merged.append([start, end])
    return merged


def _chunks(source, length):
    while length:
        chunk = source.read(min(length, 1 << 20))
        if not chunk:
            raise ValueError("Truncated APFS RAW run")
        yield chunk
        length -= len(chunk)


def pack_image(raw, output, blocks):
    """Write standard Android sparse v1 with a CRC of the expanded partition."""
    size = blocks * BLOCK
    if raw.stat().st_size != size:
        raise ValueError("Raw APFS size differs from the partition")
    with raw.open("rb", buffering=0) as source, output.open("xb") as dest:
        nx = source.read(BLOCK)
        apfs.validate_superblock(nx, blocks)
        runs = _runs(source, size, apfs.checkpoint_descriptors(nx, blocks))
        dest.write(bytes(apfs.HEADER.size))
        position = crc = count = 0
        for start, end in runs:
            if start > position:
                gap = start - position
                dest.write(apfs.CHUNK.pack(apfs.DONT_CARE, 0, gap, apfs.CHUNK.size))
                crc = apfs.crc_zeros(crc, gap)
                count += 1
            length = (end - start) * BLOCK
            dest.write(apfs.CHUNK.pack(apfs.RAW, 0, end - start, apfs.CHUNK.size + length))
            source.seek(start * BLOCK)
            for chunk in _chunks(source, length):
                dest.write(chunk)
                crc = zlib.crc32(chunk, crc)
            position = end
            count += 1
        if position < blocks:
            gap = blocks - position
            dest.write(apfs.CHUNK.pack(apfs.DONT_CARE, 0, gap, apfs.CHUNK.size))
            crc = apfs.crc_zeros(crc, gap)
            count += 1
        dest.seek(0)
        dest.write(apfs.HEADER.pack(apfs.MAGIC, 1, 0, apfs.HEADER.size, apfs.CHUNK.size,
                                    BLOCK, blocks, count, crc))


def _restore(image, raw):
    # Reuse the detached backing file to check the exact bytes shipped to the installer.
    extents = apfs.validate_image(image, FULL.data_pages)
    with image.open("rb") as source, raw.open("wb") as dest:
        dest.truncate(FULL.data_bytes)
        for first, count, offset in extents:
            source.seek(offset)
            dest.seek(first * BLOCK)
            for chunk in _chunks(source, count * BLOCK):
                dest.write(chunk)


def _produce(dest):
    if os.geteuid() != 0 or sys.platform != "darwin":
        raise ValueError("The template copy requires macOS filesystem ownership privileges")
    work = Path(tempfile.mkdtemp(prefix="q8b-apfs-")).resolve()
    raw = work / "partition.raw"
    system = work / "system"
    mount = work / "mount"
    image = work / DATA_IMAGE
    try:
        with _template(system) as template:
            with raw.open("xb") as disk:
                disk.truncate(FULL.data_bytes)
            with _attach(raw) as store:
                subprocess.check_output(["newfs_apfs", "-b", str(BLOCK), "-i", "-v", "Data", store], timeout=180)
            with _attach(raw, mount=mount):
                _populate(template, mount)
        pack_image(raw, image, FULL.data_pages)
        _restore(image, raw)
        with _attach(raw, readonly=True) as store:
            device = Path(os.devnull).with_name("r" + store)
            subprocess.run(["fsck_apfs", "-n", str(device)], check=True, stdout=sys.stderr, timeout=300)
        with _attach(raw, readonly=True, mount=mount):
            if not (mount / "Users/Shared").is_dir():
                raise ValueError("Missing Users/Shared on restored APFS Data")
        with image.open("rb") as source:
            shutil.copyfileobj(source, dest, 1 << 20)
    finally:
        if mount.is_mount() or system.is_mount() or (raw.exists() and _images(raw)):
            raise RuntimeError(f"Temporary image is still attached at {work}")
        shutil.rmtree(work)


def build(output):
    output = Path(output)
    if os.path.lexists(output):
        return apfs.validate_image(output, FULL.data_pages)
    _check_inputs()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix=".apfs-", dir=output.parent) as folder:
        candidate = Path(folder) / DATA_IMAGE
        # Only the caller opens and publishes the destination. The privileged
        # process receives a stream, never a path to chown or replace as root.
        with candidate.open("xb") as dest:
            if os.geteuid() == 0:
                _produce(dest)
                if "SUDO_UID" in os.environ and "SUDO_GID" in os.environ:
                    os.fchown(dest.fileno(), int(os.environ["SUDO_UID"]), int(os.environ["SUDO_GID"]))
            else:
                subprocess.run(["sudo", "--", sys.executable, "-I", "-B", str(Path(__file__).resolve()),
                                "--emit"], stdout=dest, check=True)
            dest.flush()
            os.fsync(dest.fileno())
        extents = apfs.validate_image(candidate, FULL.data_pages)
        try:
            os.link(candidate, output)
        except FileExistsError:
            return apfs.validate_image(output, FULL.data_pages)
        return extents


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    options = parser.add_mutually_exclusive_group(required=True)
    options.add_argument("--output", type=Path)
    options.add_argument("--emit", action="store_true", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.emit:
        if os.geteuid() != 0 or sys.stdout.isatty():
            parser.error("Internal APFS worker requires a privileged output stream")
        # Reserve the inherited stream exclusively for the checked sparse image.
        with os.fdopen(os.dup(sys.stdout.fileno()), "wb") as dest:
            os.dup2(sys.stderr.fileno(), sys.stdout.fileno())
            _produce(dest)
        return
    runs = build(args.output)
    print(f"[APFS Data] {args.output}  {FULL.data_pages} blocks  "
          f"{len(runs)} RAW runs  {args.output.stat().st_size} bytes")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, KeyError, RuntimeError, plistlib.InvalidFileException,
            subprocess.SubprocessError) as exc:
        sys.exit(f"[APFS Data] {exc}")
