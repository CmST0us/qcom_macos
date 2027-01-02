#!/usr/bin/env python3
"""Extract pinned IPSW windows, restore VerifiedRoot tables or build Q8B SHNGROOT v2."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace

LIB = Path(__file__).resolve().parent
PROJECT = LIB.parents[1]
UNIXNU = PROJECT / "third_party/UniXNU"
BOARD = PROJECT / "board"
sys.path[:0] = [str(LIB), str(UNIXNU / "scripts")]
import shngroot  # noqa: E402
from ufs_layout import ALIGN, EFI_BLOCKS, ROOT_GUARD  # noqa: E402
from unixnu import ipsw, root_policies, udif  # noqa: E402
from unixnu.util import Error, sha256_file  # noqa: E402

if sys.version_info >= (3, 11):
    from unixnu.config import load_toml
else:
    # The archive and validation helpers also run on Apple's Python 3.9.
    try:
        import tomli
    except ImportError:
        try:
            from pip._vendor import tomli
        except ImportError:
            sys.exit("Use Python 3.11+ or install tomli for the Q8B builder")

    def load_toml(path):
        return tomli.loads(path.read_text(encoding="utf-8"))

PROFILE = "macos-27.3-26C5035r"
CACHE = UNIXNU / "out/ipsw/26C5035r"
DMGS = {"OS": "141-22233-021.dmg", "SystemOS": "141-22145-021.dmg", "App": "141-22106-021.dmg"}
DESTINATIONS = {
    "windows": PROJECT / "build/raw-windows",
    "policies": PROJECT / "build/root-policies" / PROFILE,
    "userdata": UNIXNU / "out/RadxaQ8B" / PROFILE / "RadxaQ8B_macos/userdata",
}


def inputs():
    # config.Context saves state.json for build commands, and resolves unrelated SoC feeds.
    board = load_toml(BOARD / "board.toml")
    profile = load_toml(UNIXNU / "profiles/os" / PROFILE / "profile.toml")
    names = tuple(w["name"] for w in profile["userdata"]["windows"])
    if board["board"]["os_profile"] != PROFILE or names != shngroot.WINDOWS:
        raise ValueError("Expected the QcomMacos 26C5035r OS, SystemOS and App windows")
    windows = []
    policies = {}
    for name in names:
        digest = profile["root"][name.lower() + "_image_sha256"]
        volume = profile["root"][name.lower() + "_volume_uuid"]
        files = root_policies.validate(BOARD / "scripts/policies" / PROFILE / name, digest, volume)
        windows.append(shngroot.policy_window(name, files, digest, volume))
        policies[name] = files
    if len({p["trusted-key.bin"] for p in policies.values()}) != 1:
        raise ValueError("Root policies must share the same owner key")
    return profile, windows, policies


def raw_windows(profile, input_dir, work, *, extract=False):
    # The local 26C5035r DMGs are raw disks. Decode only actual UDIF containers.
    folder = input_dir or CACHE
    images = {}
    source = None
    for spec in profile["userdata"]["windows"]:
        name = spec["name"]
        paths = [folder / filename for filename in (name + ".raw", name + ".raw.dmg", DMGS[name])]
        path = next((p for p in paths if p.is_file()), None)
        if path is None:
            if input_dir:
                raise ValueError(f"{folder}: missing {name} raw window or {DMGS[name]}")
            if source is None:
                ctx = SimpleNamespace(board=profile, out_root=work)
                source = ipsw.Ipsw(ctx, spec=os.environ.get("UNIXNU_IPSW") or profile["ipsw"]["url"])
            path = source.disk_image(spec["component"])
        disk = udif.Image(path)
        if extract or disk.chunks is not None:
            path = work / "windows" / (name + ".raw")
            path.parent.mkdir(exist_ok=True)
            with path.open("xb") as raw:
                for chunk in disk.blocks():
                    raw.write(chunk)
        if sha256_file(path) != profile["root"][name.lower() + "_image_sha256"]:
            raise ValueError(f"{name}: raw window SHA-256 mismatch")
        images[name] = path
    return images


def tables_for(directory, windows, images=None):
    # The upstream signer also creates a new owner key. Only rebuild its detached
    # 4 KiB hash lists and match them to the existing signed manifest.header.bin.
    objects = []
    for window in windows:
        path = directory / window.name / "hashes.bin"
        if images is not None:
            path.parent.mkdir(parents=True)
            with images[window.name].open("rb") as src, path.open("xb") as dst:
                for block in iter(lambda: src.read(shngroot.BLOCK), b""):
                    dst.write(hashlib.sha256(block).digest())
        if path.stat().st_size != window.table_size or sha256_file(path) != window.table_sha256:
            raise ValueError(f"{window.name}.vroot: signed table mismatch")
        objects.append(f"{window.name}.vroot={path}")
    return objects


def assemble(work, profile, images, objects):
    # userdata.build always opens an IPSW and uses hdiutil on macOS. Bind only
    # its input readers in a private module so cached files need neither service.
    paths = {item["component"]: images[item["name"]] for item in profile["userdata"]["windows"]}
    local = SimpleNamespace(member=paths.__getitem__, disk_image=paths.__getitem__, remote=False)
    builder = runpy.run_module("unixnu.userdata")
    builder["Ipsw"] = lambda ctx: local
    builder["image_size"] = lambda path: path.stat().st_size
    builder["disk_blocks"] = lambda path, size: udif.Image(path).blocks()
    builder["log"] = lambda message: None  # The generic helper prints a legacy userdata flash command.
    first = ALIGN + EFI_BLOCKS
    layout = dict(profile["userdata"], first_lba=first,
                  last_lba=first + shngroot.ROOT_BLOCKS + ROOT_GUARD - 1, lba_bytes=shngroot.BLOCK)
    ctx = SimpleNamespace(work=work, board={"userdata": layout}, args=SimpleNamespace(object=objects))
    builder["build"](ctx)


def verify_root(directory, windows, *, fresh=False):
    header, expected = shngroot.layout(windows)
    receipt = directory / shngroot.REPORT
    report = json.loads(receipt.read_bytes())
    image = directory / shngroot.IMAGE
    if image.is_symlink() or image.stat().st_size != expected["image_bytes"]:
        raise ValueError("Expected an independent Q8B root image of the pinned size")
    with image.open("rb") as stream:
        if stream.read(shngroot.BLOCK) != header or any(report.get(k) != v for k, v in expected.items()):
            raise ValueError("SHNGROOT v2 manifest or receipt differs from the signed windows")
    if fresh:
        # UniXNU just hashed the staged image. Drop its obsolete flash command.
        report.pop("flash_command", None)
        receipt.write_text(json.dumps(report, indent=2) + "\n")
    elif sha256_file(image) != shngroot.IMAGE_SHA256:
        raise ValueError("SHNGROOT v2 image SHA-256 mismatch")


def build(args):
    profile, windows, _ = inputs()
    out = args.out_dir or DESTINATIONS[args.target]
    if out.is_symlink():
        raise ValueError("Use a real output directory")
    if args.verify_only or (out.exists() and any(out.iterdir())):
        if args.target == "userdata":
            verify_root(out, windows)
        elif args.target == "policies":
            tables_for(out, windows)
        else:
            for w in windows:
                if sha256_file(out / (w.name + ".raw")) != w.sha256:
                    raise ValueError(f"{w.name}: raw window SHA-256 mismatch")
        print(f"[{args.target}] Verified existing {out}")
        return
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out.parent, prefix=".qcom-macos-root-") as scratch:
        work = Path(scratch)
        dest = work / args.target
        images = raw_windows(profile, args.input_dir, work, extract=args.target == "windows")
        if args.target == "policies":
            tables_for(dest, windows, images)
        elif args.target == "userdata":
            tables = args.tables_dir
            if not tables and not args.input_dir and DESTINATIONS["policies"].is_dir():
                tables = DESTINATIONS["policies"]
            objects = tables_for(tables or work / "policies", windows, None if tables else images)
            assemble(work, profile, images, objects)
            verify_root(dest, windows, fresh=True)
        # Publish only a complete set. A competing nonempty output wins.
        dest.rename(out)
    print(f"[{args.target}] Published {out}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("target", nargs="?", choices=DESTINATIONS, default="windows")
    parser.add_argument("--input-dir", type=Path, help="Offline raw windows or 26C5035r DMG cache")
    parser.add_argument("--out-dir", type=Path, help="New or empty output directory, existing outputs are verified")
    parser.add_argument("--tables-dir", type=Path, help="Use verified build-policies.sh output for userdata")
    parser.add_argument("--verify-only", action="store_true", help="Read existing outputs without preparing sources")
    args = parser.parse_args()
    if args.tables_dir and args.target != "userdata":
        parser.error("--tables-dir applies only to userdata")
    try:
        build(args)
    except (Error, OSError, ValueError, KeyError, TypeError, struct.error, subprocess.CalledProcessError) as error:
        parser.exit(1, f"[{args.target}] {error}\n")
    if args.target == "userdata":
        print(f"[SHNGROOT v2] PASS  3 windows, 3 objects  SHA-256 {shngroot.IMAGE_SHA256}")


if __name__ == "__main__":
    main()
