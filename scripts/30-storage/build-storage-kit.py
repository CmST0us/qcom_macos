#!/usr/bin/env python3
"""Publish the portable Q8B installation kit from a universal ESP and immutable System."""
from __future__ import annotations

import argparse
import hashlib
import importlib
import json
import lzma
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "scripts/lib"
sys.path[:0] = [str(LIB), str(Path(__file__).resolve().parent)]
from artifact_publish import add_zip_file, media_writer, publication, write_receipt
from install_boot import build_handoff
from mk_esp_image import sha256_file
from nvme_install import _check_inputs, _revision
from recovery_content import INDEX
from recovery_usb import SYSTEM_INDEX, UNIVERSAL_TARGET
from release_names import RECOVERY_IMAGES, USB_WRITER, previous_names
from shngroot import IMAGE_SHA256
import storage_kit as kit
from ufs_layout import ARCHIVE, LAYOUT_VERSION, LOADER, TOOL_PINS

LICENSES = ("third_party/UniXNU/LICENSE", "third_party/UniXNU/drivers/DarwinBoot/LICENSE",
            "third_party/lz4/lib/LICENSE")


def recovery_receipts(directory, esp_digest):
    """Bind the separately downloadable USB images to the same EFI and System."""
    writer = directory / USB_WRITER
    records = {writer.name: {"sha256": sha256_file(writer), "bytes": writer.stat().st_size}}
    for kind, image in RECOVERY_IMAGES.items():
        receipt = json.loads((directory / kind / "release.json").read_bytes())
        if (receipt["kind"] != kind or receipt["image"] != image or receipt["installation_target"] != UNIVERSAL_TARGET
                or receipt["layout_version"] != LAYOUT_VERSION or receipt["system_build"] != "26C5035r"
                or (kind == "install" and receipt["data_mode"] != "on-board")):
            raise ValueError(f"Unexpected Recovery target: {kind}")
        if kind != "minimal" and (receipt["boot_sha256"] != esp_digest
                                  or receipt["system_index_sha256"] != SYSTEM_INDEX
                                  or receipt["system_sha256"] != IMAGE_SHA256):
            raise ValueError(f"Recovery {kind} uses a different boot image or System")
        records[f"{kind}/{image}"] = {key: receipt[key] for key in ("sha256", "bytes")}
    return records


def publish(args, staged):
    installer = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))
    revisions = installer["verify_media"](args.system, args.esp, full_hash=False)
    recovery = importlib.import_module("build-recovery-media")
    if not recovery.supports_ufs_esp(args.esp):
        raise ValueError("Build the universal GPT v3 boot image with automatic disk selection")
    payload = {"esp.img": args.esp, "esp.json": args.esp.with_suffix(".json"), kit.RECEIVER: args.receiver}
    modules = kit.MODULES
    transports = ["tcp"]
    if args.loader:
        payload.update({ARCHIVE: ROOT / "docker/vendor" / ARCHIVE, LOADER: args.loader})
        modules += kit.USB_MODULES
        transports.extend(("edl", "cable"))
    revisions.update({path: _revision(path) for path in (*payload.values(), args.recovery)})
    binary = args.receiver.read_bytes()
    if not binary.startswith(b"MZ") or f"{kit.RECEIVER} ufs|nvme".encode("utf-16le") not in binary:
        raise ValueError(f"Expected the UFS and NVMe TCP4 receiver {kit.RECEIVER}")

    media, sparse = importlib.import_module("pack-system").prepare_media(
        args.system, args.out, IMAGE_SHA256, None, staged=staged)
    handoff = staged / kit.HANDOFF
    table = build_handoff(args.esp, args.recovery, handoff)
    payload.update({kit.HANDOFF: handoff, INDEX: table})
    with zipfile.ZipFile(staged / kit.KIT, "x") as archive:
        add_zip_file(archive, "__main__.py", b"from storage_kit import main\nraise SystemExit(main())\n")
        for module in modules:
            add_zip_file(archive, module + ".py", LIB / (module + ".py"))
        for name in LICENSES:
            add_zip_file(archive, name, ROOT / name)
        hashes = {name: add_zip_file(archive, name, source) for name, source in payload.items()}
        if hashes[INDEX] != SYSTEM_INDEX or hashes["esp.img"] != json.loads(payload["esp.json"].read_bytes())["sha256"]:
            raise ValueError("Boot image or System index changed during packaging")
        for name, pin in TOOL_PINS.items():
            if name in hashes and hashes[name] != pin:
                raise ValueError(f"EDL tool digest mismatch: {name}")
        info = dict(format=kit.FORMAT, board="Radxa Dragon Q8B", system_build="26C5035r",
                    storage=list(kit.MEDIA), transports=transports, layout_version=LAYOUT_VERSION,
                    data_mode="on-board", system=sparse, sha256=hashes)
        info["reset_sha256"] = sha256_file(args.recovery)
        if args.recovery_dir:
            info["recovery"] = recovery_receipts(args.recovery_dir, hashes["esp.img"])
        manifest = json.dumps(info, sort_keys=True, indent=2) + "\n"
        add_zip_file(archive, "release.json", manifest.encode("ascii"))
    handoff.unlink()
    shutil.copyfile(args.receiver, staged / kit.RECEIVER)
    shutil.copyfile(args.recovery, staged / kit.RESET)
    write_receipt(staged / "release.json", manifest)
    sums = {kit.KIT: sha256_file(staged / kit.KIT), media.name: sparse["compressed_sha256"],
            kit.RECEIVER: hashes[kit.RECEIVER], kit.RESET: info["reset_sha256"],
            "release.json": hashlib.sha256(manifest.encode("ascii")).hexdigest()}
    write_receipt(staged / "SHA256SUMS", "".join(f"{digest}  {name}\n" for name, digest in sums.items()))
    _check_inputs(revisions)
    return info


def build(args):
    if args.out.resolve() in (args.esp.resolve().parent, args.system.resolve().parent):
        raise ValueError("Use a separate output directory for the portable installer")
    receipts = (kit.KIT, "release.json", "SHA256SUMS")
    retired = previous_names((kit.KIT, kit.RECEIVER, kit.RESET))
    with media_writer(args.out), publication(args.out, commit_last=receipts, keep_media=True, optional=retired) as staged:
        info = publish(args, staged)
    print(f"[install-kit] {args.out / kit.KIT}  UFS + NVMe  {', '.join(info['transports'])}  Data=on-board")
    print(f"[install-kit] {args.out / kit.SYSTEM}  {info['system']['compressed_bytes']} B")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    for name in ("esp", "system", "recovery", "receiver", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--loader", type=Path, help="Include EDL and USB cable installation tools")
    parser.add_argument("--recovery-dir", type=Path, help="Bind the USB recovery media built in this release")
    args = parser.parse_args()
    try:
        build(args)
    except (KeyError, OSError, RuntimeError, ValueError, lzma.LZMAError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"[install-kit] {error}\n")


if __name__ == "__main__":
    main()
