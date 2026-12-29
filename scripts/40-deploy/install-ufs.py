#!/usr/bin/env python3
"""Install a Q8B release on a dedicated LUN 0, or update only its ESP."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import shutil
import stat
import struct
import sys
import tempfile
import zipfile
import zlib

HERE = Path(__file__).resolve().parent
if HERE.name == "40-deploy":
    sys.path.insert(0, str(HERE.parent / "lib"))
from q8b_edl import Firehose  # noqa: E402
from ufs_layout import ARCHIVE, BLOCK, FULL, INIT_DATA, LOADER, NO_PATCH, PACKAGE_FILES, TOOL_PINS  # noqa: E402
from ufs_sparse import CHUNK  # noqa: E402

BUFFER = 4 << 20


def unique_fields(pairs):
    obj = dict(pairs)
    if len(pairs) != len(obj):
        raise ValueError("Duplicate package field")
    return obj


def digest(path, aggregate=None):
    checksum = hashlib.sha256()
    with path.open("rb") as source:
        for block in iter(lambda: source.read(BUFFER), b""):
            checksum.update(block)
            if aggregate is not None:
                aggregate.update(block)
    return checksum.hexdigest()


def check_regular(path, size=None):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or (size is not None and info.st_size != size):
        raise ValueError(f"Invalid install file: {path.name}")
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


def verify(package, media=None):
    files = tuple(name for name in PACKAGE_FILES if not media or name != "userdata-root.img")
    names = (*files, "build-info.json", "SHA256SUMS")
    if media:
        names += ("system-index.json", "system-header.bin")
    before = {name: check_regular(package / name) for name in names}
    info = json.loads((package / "build-info.json").read_bytes(), object_pairs_hook=unique_fields)
    data = info["m3b"]
    if (info["layout_version"] != 2 or info["layout"] != "standalone" or info["boot_mode"] != "auto"
            or info["boot_profile"] != "m5-init" or info["userdata_linked"] is not False
            or type(info["lun"]) is not int or info["lun"] != 0
            or info["sector_size"] != BLOCK or info["total_sectors"] != FULL.total
            or info["partitions"] != FULL.partitions()
            or any(data[key] != value for key, value in FULL.store().items())
            or not re.fullmatch("[0-9a-f]{64}", data["seed_identity"])):
        raise ValueError("Package is not a matching Q8B GPT v2 release")
    hashes = info["sha256"]
    if hashes.keys() != set(PACKAGE_FILES) or any(hashes[name] != sha for name, sha in TOOL_PINS.items()):
        raise ValueError("Installation file list or tool identity mismatch")
    sums = (package / "SHA256SUMS").read_text(encoding="ascii").splitlines()
    if sorted(sums) != sorted(f"{sha}  {name}" for name, sha in hashes.items()):
        raise ValueError("Checksum manifest mismatch")
    main, mirror = FULL.gpt()
    expected = {"gpt_main0.bin": main, "gpt_backup0.bin": mirror, "zero_4k.bin": bytes(BLOCK),
                "init-data-v2.bin": INIT_DATA,
                "rawprogram0.xml": FULL.xml(first_install=False),
                "rawprogram-install.xml": FULL.xml(first_install=True), "patch0.xml": NO_PATCH}
    for name, content in expected.items():
        if (package / name).read_bytes() != content:
            raise ValueError(f"Package plan mismatch: {name}")
    for _, name, _, blocks in FULL.programs(first_install=True):
        if name in files:
            check_regular(package / name, blocks * BLOCK)
    if media:
        check_regular(package / "system-header.bin", BLOCK)
        header = (package / "system-header.bin").read_bytes()
        index = (package / "system-index.json").read_bytes()
        if (hashlib.sha256(index).hexdigest() != info["system_index_sha256"] or
                json.loads(index, object_pairs_hook=unique_fields) != media.index or
                media.index["sha256"] != hashes["userdata-root.img"] or
                hashlib.sha256(header).hexdigest() != media.index["header_sha256"]):
            raise ValueError("System index does not match the installer")
    else:
        with (package / "userdata-root.img").open("rb") as stream:
            header = stream.read(BLOCK)
    magic, version, count, size = struct.unpack_from("<8sIIQ", header)
    if ((magic, version, size) != (b"SHNGROOT", 2, FULL.root_blocks * BLOCK)
            or not 1 <= count <= 8 or hashlib.sha256(header[:-32]).digest() != header[-32:]
            or header[24:56] != b"OS".ljust(32, b"\0") or header[80:112].hex() != data["os_sha256"]):
        raise ValueError("Invalid SHNGROOT manifest")
    with (package / "esp.img").open("rb") as stream:
        bpb = stream.read(512)
    if (bpb[82:90] != b"FAT32   " or bpb[510:] != b"\x55\xaa"
            or struct.unpack_from("<H", bpb, 11)[0] != 512
            or struct.unpack_from("<I", bpb, 32)[0] * 512 != FULL.efi_blocks * BLOCK):
        raise ValueError("Invalid Q8B EFI system partition")
    pieces = {}
    if media:
        for number, sha in enumerate(media.index["segments"]):
            pieces["userdata-root.img", number * CHUNK] = sha
    for name in files:
        checksum = hashlib.sha256()
        with (package / name).open("rb") as source:
            for offset in range(0, before[name][2], CHUNK):
                part = hashlib.sha256()
                remaining = min(CHUNK, before[name][2] - offset)
                while remaining:
                    block = source.read(min(BUFFER, remaining))
                    if not block:
                        raise ValueError(f"Truncated package: {name}")
                    remaining -= len(block)
                    checksum.update(block)
                    part.update(block)
                pieces[name, offset] = part.hexdigest()
        if checksum.hexdigest() != hashes[name]:
            raise ValueError(f"Invalid SHA-256: {name}")
    if before != {name: check_regular(package / name) for name in names}:
        raise ValueError("Package changed during verification")
    return info, pieces


def tools(package, work):
    system = {"darwin": "macos", "linux": "linux"}.get(sys.platform)
    arch = {"arm64": "arm64", "aarch64": "arm64", "x86_64": "x64", "amd64": "x64"}.get(platform.machine().lower())
    if not system or not arch:
        raise RuntimeError("The installer requires macOS or Linux on arm64 or x86_64")
    for name, expected in TOOL_PINS.items():
        shutil.copyfile(package / name, work / name)
        if digest(work / name) != expected:
            raise ValueError(f"Installer tool changed: {name}")
    with zipfile.ZipFile(work / ARCHIVE) as archive:
        filenames = ["edl-ng", "libusb-1.0.dylib"] if system == "macos" else ["edl-ng"]
        for filename in filenames:
            (work / filename).write_bytes(archive.read(f"edl-ng-{system}-{arch}/{filename}"))
    edl = work / "edl-ng"
    edl.chmod(0o700)
    return edl, work / LOADER


def check_store(metadata, identity):
    if len(metadata) != FULL.metadata_blocks * BLOCK:
        raise ValueError("Data metadata length mismatch")
    magic, version, size, pages, seed, generation, crc = struct.unpack_from("<8sIIQ32sII", metadata)
    if ((magic, version, size, pages) != (b"SHNGDATA", 1, 64, FULL.data_pages)
            or seed.hex() != identity or not generation or crc != zlib.crc32(metadata[:60])
            or any(metadata[64:BLOCK]) or not 0 < int.from_bytes(metadata[BLOCK:], "little").bit_length() <= pages):
        raise ValueError("Incompatible Data seed, header, bitmap or capacity. ESP update refused.")


class Installer:
    def __init__(self, session, work, media=None):
        self.media = media
        self.session = session
        self.work = work
        self.written = 0
        self.verified = 0

    def read(self, lba, blocks):
        if not 0 < blocks <= FULL.metadata_blocks:
            raise ValueError("Only metadata can be read into memory")
        with tempfile.TemporaryDirectory(dir=self.work) as folder:
            path = Path(folder) / "read.bin"
            self.session.read(lba, blocks, path)
            check_regular(path, blocks * BLOCK)
            return path.read_bytes()

    def matches(self, lba, blocks, expected, aggregate=None):
        with tempfile.TemporaryDirectory(dir=self.work) as folder:
            path = Path(folder) / "read.bin"
            self.session.read(lba, blocks, path)
            check_regular(path, blocks * BLOCK)
            return digest(path, aggregate) == expected

    def program(self, label, lba, path, expected, *, verify_only=False, compare=False, aggregate=None):
        blocks = check_regular(path)[2] // BLOCK
        if not blocks or blocks > CHUNK // BLOCK or lba < 0 or lba + blocks > FULL.total:
            raise ValueError("Invalid installation range")
        check_regular(path, blocks * BLOCK)
        print(f"[UFS] {label}  LBA {lba}..{lba + blocks - 1}", flush=True)
        if (compare or verify_only) and self.matches(lba, blocks, expected):
            result = "verified in place"
        else:
            if verify_only:
                raise ValueError(f"Installed {label} differs from the selected release")
            if digest(path) != expected:
                raise ValueError(f"Source changed before programming {label}")
            self.session.write(lba, path)
            if not self.matches(lba, blocks, expected, aggregate):
                raise ValueError(f"Readback failed for {label} at LBA {lba}")
            self.written += blocks
            result = "written and verified"
        self.verified += blocks
        print(f"[UFS] {label}  {result}", flush=True)

    def put(self, label, lba, content):
        # Used for the device-local installation transaction, never included in the release.
        if not content or len(content) % BLOCK or not FULL.store_first <= lba < FULL.log_first:
            raise ValueError("Invalid Data payload")
        if lba + len(content) // BLOCK > FULL.log_first:
            raise ValueError("Data payload overlaps the log")
        with tempfile.TemporaryDirectory(dir=self.work) as folder:
            path = Path(folder) / "data.bin"
            path.write_bytes(content)
            self.program(label, lba, path, hashlib.sha256(content).hexdigest())

    def image(self, package, pieces, op, *, verify_only=False):
        label, name, start, count = op
        if name == "userdata-root.img" and self.media:
            # Include every verified board byte, even when there is no host OS image.
            # Discard a mismatched trial digest and hash the subsequent readback instead.
            installed = hashlib.sha256()
            for offset in range(0, count * BLOCK, CHUNK):
                length = min(CHUNK, count * BLOCK - offset)
                lba = start + offset // BLOCK
                expected = pieces[name, offset]
                trial = installed.copy()
                if self.matches(lba, length // BLOCK, expected, trial):
                    installed = trial
                    self.verified += length // BLOCK
                    print(f"[UFS] {label}  LBA {lba}  verified in place", flush=True)
                    continue
                if verify_only:
                    raise ValueError(f"System differs at LBA {lba}. Update requires a ZIP matching the installed OS.")
                if not self.media.path.is_file():
                    raise ValueError(f"System differs at LBA {lba}. Install with matching .simg.xz media.")
                with tempfile.TemporaryDirectory(dir=self.work) as folder:
                    path = Path(folder) / "system.bin"
                    self.media.extract(offset, length, path)
                    self.program(label, lba, path, expected, aggregate=installed)
            if installed.hexdigest() != self.media.index["sha256"]:
                raise ValueError("Installed system digest differs from the release")
            print(f"[UFS] Full system SHA-256 verified: {installed.hexdigest()}", flush=True)
            return
        source = package / name
        check_regular(source, count * BLOCK)
        with source.open("rb") as stream:
            for offset in range(0, count * BLOCK, CHUNK):
                size = min(CHUNK, count * BLOCK - offset)
                with tempfile.TemporaryDirectory(dir=self.work) as folder:
                    path = Path(folder) / "payload.bin"
                    with path.open("xb") as out:
                        remaining = size
                        while remaining:
                            buf = stream.read(min(remaining, BUFFER))
                            if not buf:
                                raise ValueError("Truncated installation input")
                            out.write(buf)
                            remaining -= len(buf)
                    check_regular(path, size)
                    self.program(label, start + offset // BLOCK, path, pieces[name, offset],
                                 verify_only=verify_only, compare=label == "macos-system")

    def deploy(self, package, info, pieces, *, install, personalize=None):
        # The first two read-only transfers establish physical identity and exact LUN geometry.
        primary = self.read(0, 6)
        secondary = self.read(FULL.total - 5, 5)
        expected = FULL.gpt()
        identity = info["m3b"]["seed_identity"]
        if not install:
            if personalize or (primary, secondary) != expected:
                raise ValueError("ESP update requires the installed GPT v2 pair")
            metadata = self.read(FULL.store_first, FULL.metadata_blocks)
            check_store(metadata, identity)
        for op in FULL.programs(first_install=install):
            label = op[0]
            if not install and label not in ("macos-system", "efi"):
                continue
            if label == "DataInit" and personalize:
                personalize(self, identity)
            else:
                self.image(package, pieces, op, verify_only=not install and label == "macos-system")
        if (self.read(0, 6), self.read(FULL.total - 5, 5)) != expected:
            raise ValueError("Installed GPT readback failed")
        if not install:
            if self.read(FULL.store_first, FULL.metadata_blocks) != metadata:
                raise ValueError("Data metadata changed during ESP update")
        elif personalize:
            check_store(self.read(FULL.store_first, FULL.metadata_blocks), identity)
        elif self.read(FULL.store_first, 1) != INIT_DATA:
            raise ValueError("Missing first-boot Data initialization request")
        print(f"[UFS] PASS  {self.verified} blocks verified, {self.written} written, GPT v2, "
              f"Data {FULL.data_bytes} bytes", flush=True)


def run(package, *, install, write, location=None, personalize=None, media=None):
    info, pieces = verify(package, media)
    if media and media.path.exists() and install:
        check_regular(media.path, media.index["compressed_bytes"])
        if digest(media.path) != media.index["compressed_sha256"]:
            raise ValueError("Compressed system media SHA-256 mismatch")
        print("[UFS] Sparse system media SHA-256 verified", flush=True)
    mode = "install and initialize Data" if install else "ESP update preserving Data"
    print(f"[UFS] {mode}  LUN 0  {FULL.total} × {BLOCK}  "
          f"{len(info['sha256']) - int(media is not None)} local files verified", flush=True)
    if media:
        print(f"[UFS] {len(media.index['segments'])} system segments and full SHA-256 to verify on board", flush=True)
    if not write:
        print("[UFS] Dry run. Select --install or --update with --yes to write.")
        return
    with tempfile.TemporaryDirectory(prefix="q8b-edl-") as directory:
        work = Path(directory)
        if shutil.disk_usage(work).free < 2 * CHUNK + (128 << 20):
            raise OSError("Insufficient temporary space for readback")
        edl, loader = tools(package, work)
        with Firehose(edl, loader, location=location) as session:
            Installer(session, work, media).deploy(package, info, pieces, install=install, personalize=personalize)
    print("[UFS] EDL completed. Cold-start Q8B to boot macOS.")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--install", action="store_true", help="Replace the OS and initialize a fresh blank Data volume")
    mode.add_argument("--update", action="store_true", help="Write only the ESP of a compatible installation")
    parser.add_argument("--yes", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--no-reset", action="store_true", help="EDL always ends with a manual cold start")
    parser.add_argument("--verify-all", action="store_true", help="Always enabled")
    parser.add_argument("--location", help="Expected USB port (macOS locationID or Linux sysfs port)")
    args = parser.parse_args(argv)
    write = args.yes and not args.dry_run
    if write and not (args.install or args.update):
        parser.error("Choose --install or --update")
    os.umask(0o077)
    try:
        port = int(args.location, 0) if args.location and sys.platform == "darwin" else args.location
        run(HERE, install=args.install, write=write, location=port)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, zipfile.BadZipFile) as error:
        print(f"[UFS] FAIL  {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
