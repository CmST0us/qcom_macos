#!/usr/bin/env python3
"""Install macOS on Q8B with the owner's local administrator chosen at installation."""
import argparse
import importlib
import json
import lzma
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zlib
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts" / name) for name in ("lib", "30-storage", "40-deploy")]
from ufs_layout import BLOCK, FULL  # noqa: E402
from ufs_sparse import Media  # noqa: E402

install = importlib.import_module("install-ufs")
growth = importlib.import_module("grow-data-seed")
ZERO = bytes(BLOCK)
# Merge nearby changes into one Firehose transfer, keeping all unmarked pages on the seed.
MAX_GAP = (2 << 20) // BLOCK
MAX_RUN = (32 << 20) // BLOCK


def pages(extents):
    return {offset // BLOCK + pos // BLOCK: buf[pos:pos + BLOCK]
            for offset, buf in extents for pos in range(0, len(buf), BLOCK)}


def ranges(indices):
    start = last = indices[0]
    for index in indices[1:]:
        if index - last > MAX_GAP or index - start >= MAX_RUN:
            yield start, last + 1
            start = index
        last = index
    yield start, last + 1


class FirstAccount:
    """The public seed stays immutable. Only the board gets these initial Data writes."""
    def __init__(self, base, private, data):
        original, original_extents = growth.read_seed(base)
        personal, personal_extents = growth.read_seed(private)
        if (original.sha256 != data["data_sha256"] or original.identity != data["seed_identity"]
                or original.volume != data["data_volume_uuid"] or personal.volume != original.volume
                or personal.size != original.size or original.size != FULL.data_bytes
                or personal.identity == original.identity):
            raise ValueError("Installation Data identity or capacity mismatch")
        before = pages(original_extents)
        after = pages(personal_extents)
        self.identity = original.identity
        self.changes = {i: after.get(i, ZERO) for i in sorted(before.keys() | after.keys())
                        if before.get(i, ZERO) != after.get(i, ZERO)}
        if not self.changes:
            raise ValueError("No account changes to install")

    def __call__(self, installer, identity):
        if identity != self.identity:
            raise ValueError("Installation seed changed during account preparation")
        # A partial account installation must never mount as a blank or a committed volume.
        installer.put("Data pending", FULL.store_first, b"Q8BPEND1".ljust(BLOCK, b"\0"))
        bits = bytearray((FULL.metadata_blocks - 1) * BLOCK)
        for index in self.changes:
            bits[index // 8] |= 1 << (index % 8)
        for first, end in ranges(list(self.changes)):
            chunk = bytearray((end - first) * BLOCK)
            for index in range(first, end):
                page = self.changes.get(index)
                if page is not None:
                    pos = (index - first) * BLOCK
                    chunk[pos:pos + BLOCK] = page
            installer.put("Data pages", FULL.page_first + first, chunk)
        installer.put("Data bitmap", FULL.store_first + 1, bits)
        header = bytearray(BLOCK)
        struct.pack_into("<8sIIQ32sI", header, 0, b"SHNGDATA", 1, 64, FULL.data_pages, bytes.fromhex(identity), 1)
        struct.pack_into("<I", header, 60, zlib.crc32(header[:60]))
        installer.put("Data commit", FULL.store_first, header)
        if installer.read(FULL.store_first, FULL.metadata_blocks) != header + bits:
            raise ValueError("Committed Data differs from the selected installation")
        print(f"[UFS] Personal Data committed: {len(self.changes)} pages, native password login", flush=True)


def prepare(base, image, data, user, template=None):
    if sys.platform != "darwin":
        raise ValueError("Personalization needs a macOS installation host")
    if install.digest(base) != data["data_sha256"]:
        raise ValueError("The local Data seed differs from the release")
    if not template and install.digest(image) != data["os_sha256"]:
        raise ValueError("Choose the original OS disk image for this macOS release")
    with tempfile.TemporaryDirectory(prefix="q8b-install-") as directory:
        private = Path(directory) / "account.dbr"
        command = [sys.executable, "-I", "-B", ROOT / "scripts/30-storage/install-account.py",
                   "--base", base, "--output", private]
        command += ["--template", template] if template else ["--os", image]
        if user:
            command += ["--user", user]
        if os.geteuid():
            command = ["sudo", *command]
        if subprocess.run(command).returncode:
            raise RuntimeError("Account preparation did not complete")
        return FirstAccount(base, private, data)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, default=ROOT / "package")
    parser.add_argument("--base", type=Path, default=ROOT / "dl/q8b-install/data.dbr")
    parser.add_argument("--os", type=Path, default=ROOT / "third_party/UniXNU/out/ipsw/26C5035r/141-22233-021.dmg")
    parser.add_argument("--user", help="Optional short name, password is always requested interactively")
    parser.add_argument("--location", help="Expected physical USB location")
    parser.add_argument("--media", type=Path, help="Optional macos-system-*.simg.xz for an empty or different disk")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--install", action="store_true", help="Initialize this board with a new local administrator")
    mode.add_argument("--update", action="store_true", help="Update a matching installation without changing Data")
    parser.add_argument("--yes", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)
    os.umask(0o077)
    write = args.yes and not args.dry_run
    if write and not (args.install or args.update):
        parser.error("Choose --install or --update with --yes")
    if args.user and not args.install:
        parser.error("--user only applies to a new installation")
    try:
        package = args.release.resolve(strict=True)
        port = int(args.location, 0) if args.location and sys.platform == "darwin" else args.location
        info = json.loads((package / "build-info.json").read_bytes(), object_pairs_hook=install.unique_fields)
        media = None
        index_path = package / "system-index.json"
        if index_path.exists():
            index = json.loads(index_path.read_bytes(), object_pairs_hook=install.unique_fields)
            checksum = info["sha256"]["userdata-root.img"]
            path = args.media or Path(sys.argv[0]).resolve().parent / f"macos-system-{checksum}.simg.xz"
            if args.media and not path.is_file():
                raise ValueError("The requested --media file is missing")
            media = Media(path, index, FULL.root_blocks * BLOCK, checksum)
            print("[UFS] System source:", path.name if args.install and path.is_file() else "on-board segments only", flush=True)
        elif args.media:
            raise ValueError("Specify compressed media only with a compact installation kit")
        personal = None
        if write and args.install:
            template = ROOT / "template"
            personal = prepare(args.base, args.os, info["m3b"], args.user, template if template.is_dir() else None)
        install.run(package, install=args.install, write=write, location=port, personalize=personal, media=media)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, lzma.LZMAError, zipfile.BadZipFile) as exc:
        print(f"[UFS] Install failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
