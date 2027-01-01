#!/usr/bin/env python3
"""Install macOS on Q8B with native APFS Data for on-device Setup Assistant, or update its ESP."""
import argparse
import importlib
import json
import lzma
import os
from pathlib import Path
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [
    str(path)
    for path in (ROOT / "scripts/lib", ROOT / "scripts/40-deploy", ROOT / "package")
    if path.is_dir()
]
from legacy_ufs import FULL
from ufs_layout import BLOCK  # noqa: E402
from ufs_sparse import Media  # noqa: E402

install = importlib.import_module("install-ufs")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, default=ROOT / "package")
    parser.add_argument("--location", help="Expected physical USB location")
    parser.add_argument("--media", type=Path, help="Optional macos-system-*.simg.xz for an empty or different disk")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--install", action="store_true",
                      help="Install macOS and replace Data with a fresh native APFS volume for on-device Setup Assistant")
    mode.add_argument("--update", action="store_true",
                      help="Update a matching installation's ESP without changing Data")
    parser.add_argument("--yes", action="store_true")
    parser.add_argument("--dry-run", action="store_true")
    args = parser.parse_args(argv)
    os.umask(0o077)
    write = args.yes and not args.dry_run
    if write and not (args.install or args.update):
        parser.error("Choose --install or --update with --yes")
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
            print("[UFS] System source:", path.name if args.install and path.is_file() else "on-board segments only",
                  flush=True)
        elif args.media:
            raise ValueError("Specify compressed media only with a compact installation kit")
        install.run(package, install=args.install, write=write, location=port, media=media)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, lzma.LZMAError, zipfile.BadZipFile) as exc:
        print(f"[UFS] Install failed: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
