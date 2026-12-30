#!/usr/bin/env python3
"""Build the portable Q8B installation core. The OS media is shared across board releases."""
import argparse
import fcntl
import hashlib
import importlib
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path[:0] = [str(ROOT / "scripts" / name) for name in ("lib", "30-storage", "50-verify")]
from ufs_layout import BLOCK, FULL, PACKAGE_FILES  # noqa: E402
from ufs_sparse import Media  # noqa: E402
from mk_esp_image import run_mtools, sha256_file  # noqa: E402

KIT_FILES = (
    "scripts/40-deploy/os-install.py",
    "third_party/UniXNU/LICENSE",
    "third_party/UniXNU/drivers/DarwinBoot/LICENSE",
)


def add(kit, name, source):
    entry = zipfile.ZipInfo(name)
    entry.compress_type = zipfile.ZIP_DEFLATED
    if isinstance(source, bytes):
        kit.writestr(entry, source)
        return
    info = source.lstat()
    if stat.S_ISDIR(info.st_mode):
        entry.filename += "/"
        kit.writestr(entry, b"")
    elif stat.S_ISREG(info.st_mode):
        with source.open("rb") as stream, kit.open(entry, "w") as target:
            shutil.copyfileobj(stream, target, 1 << 20)
    else:
        raise ValueError("Only files and directories may enter the installation kit")


def build(release, out, *, pack=False):
    if release.resolve() == out.resolve():
        raise ValueError("Choose a separate installer output directory to preserve the release manifest")
    out.mkdir(exist_ok=True, parents=True)
    directory = os.open(out, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(directory, fcntl.LOCK_EX)
        publish(release, out, pack)
    finally:
        os.close(directory)


def publish(release, out, pack):
    info, health = importlib.import_module("verify-resident-release").verify_release(release)
    if not health or info.get("layout_version") != 2:
        raise ValueError("Rebuild the Q8B GPT v2 release before packaging")
    root = release / "userdata-root.img"
    sha = info["sha256"][root.name]
    path = out / f"macos-system-{sha}.simg.xz"
    with root.open("rb") as source:
        header = source.read(BLOCK)
    seed = run_mtools(["mcopy", "-i", str(release / "esp.img"), "::/EFI/Q8B/scratch-data.img", "-"], binary=True)
    if hashlib.sha256(seed).hexdigest() != info["storage"]["data_sha256"]:
        raise ValueError("Installation seed changed during packaging")
    del seed
    dest = out / "Q8B-Install.zip"
    with tempfile.TemporaryDirectory(dir=out) as scratch:
        candidate = Path(scratch) / dest.name
        with zipfile.ZipFile(candidate, "x", compression=zipfile.ZIP_DEFLATED) as kit:
            add(kit, "__main__.py", Path(__file__).with_name("installer-main.py"))
            if pack:
                index = importlib.import_module("pack-system").build(root, out, sha, None)
            else:
                index = json.loads(path.with_suffix(".json").read_bytes())
                Media(path, index, FULL.root_blocks * BLOCK, sha).verify()
            index["header_sha256"] = hashlib.sha256(header).hexdigest()
            encoded_index = json.dumps(index, sort_keys=True).encode("ascii")
            info["system_index_sha256"] = hashlib.sha256(encoded_index).hexdigest()
            for name in (*PACKAGE_FILES, "SHA256SUMS"):
                if name != "userdata-root.img":
                    add(kit, f"package/{name}", release / name)
            add(kit, "package/build-info.json", json.dumps(info, sort_keys=True).encode("ascii"))
            add(kit, "package/system-index.json", encoded_index)
            add(kit, "package/system-header.bin", header)
            for name in KIT_FILES:
                add(kit, name, ROOT / name)
        subprocess.run([sys.executable, "-I", "-B", candidate, "--install", "--dry-run"], check=True)
        sums = Path(scratch) / "SHA256SUMS"
        sums.write_text(f"{sha256_file(candidate)}  {dest.name}\n{index['compressed_sha256']}  {path.name}\n")
        candidate.replace(dest)
        sums.replace(out / sums.name)
    print(f"[install-kit] PASS  {dest} {dest.stat().st_size} B  {path.name} {path.stat().st_size} B")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--pack", action="store_true", help="Build missing or invalid compressed system media")
    args = parser.parse_args()
    build(args.release, args.out, pack=args.pack)


if __name__ == "__main__":
    main()
