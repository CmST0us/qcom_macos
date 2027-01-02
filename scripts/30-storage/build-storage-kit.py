#!/usr/bin/env python3
"""Publish the QcomMacos Installer with a pinned Apple source and no System payload."""
from __future__ import annotations

import argparse
from dataclasses import asdict
import hashlib
import importlib
import json
from pathlib import Path
import runpy
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "scripts/lib"
sys.path[:0] = [str(LIB), str(Path(__file__).resolve().parent)]
from artifact_publish import add_zip_file, media_writer, publication, write_receipt
from install_boot import build_handoff
from installer_ipsw import published_url
import installer_tool_sources
from mk_esp_image import sha256_file
from nvme_install import _check_inputs, _revision
from recovery_content import INDEX
from recovery_media import check_runtime
from recovery_usb import SYSTEM_INDEX, WIRED_UFS_MARKERS
from release_names import BOARD, PRODUCT, RECOVERY_EFI
from shngroot import IMAGE_SHA256, layout
import storage_kit as kit
from ufs_layout import ARCHIVE, LAYOUT_VERSION, LOADER, TOOL_PINS

LICENSES = ("third_party/UniXNU/LICENSE", "third_party/UniXNU/drivers/DarwinBoot/LICENSE",
            "third_party/lz4/lib/LICENSE")


def system_recipe(build):
    from extract_raw_windows import DMGS, inputs

    profile, windows, _ = inputs()
    _, report = layout(windows)
    ipsw = {key: profile["ipsw"][key] for key in
            ("url", "version", "build", "product", "device_class", "chip_id", "board_id")}
    if ipsw["build"] != build:
        raise ValueError("Recovery runtime and Apple restore build differ")
    published_url(ipsw["url"])
    ipsw["images"] = [dict(asdict(window), component=spec["component"], filename=DMGS[window.name])
                      for spec, window in zip(profile["userdata"]["windows"], windows)]
    return dict(format="SHNGROOT-v2", bytes=report["image_bytes"], sha256=IMAGE_SHA256, ipsw=ipsw)


def publish(args, staged):
    installer = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))
    revisions = installer["verify_media"](args.system, args.esp, full_hash=False)
    recovery = importlib.import_module("build-recovery-media")
    if not recovery.supports_ufs_esp(args.esp):
        raise ValueError("Build the universal GPT v3 boot image with automatic disk selection")
    payload = {"esp.img": args.esp, "esp.json": args.esp.with_suffix(".json"),
               kit.RECEIVER: args.receiver, RECOVERY_EFI: args.menu}
    modules = kit.MODULES
    transports = ["tcp"]
    if args.loader:
        payload.update({ARCHIVE: ROOT / "docker/vendor" / ARCHIVE, LOADER: args.loader})
        modules += kit.USB_MODULES
        transports.extend(("edl", "cable"))
    revisions.update({path: _revision(path) for path in (*payload.values(), args.recovery, args.runtime)})
    runtime = json.loads(args.runtime.read_bytes())
    check_runtime(runtime)
    menu = args.menu.read_bytes()
    if not menu.startswith(b"MZ") or not all(marker in menu for marker in WIRED_UFS_MARKERS):
        raise ValueError("Expected the universal Recovery menu")
    binary = args.receiver.read_bytes()
    if not binary.startswith(b"MZ") or f"{kit.RECEIVER} ufs|nvme [install|update|repair|reset".encode("utf-16le") not in binary:
        raise ValueError(f"Expected the UFS and NVMe TCP4 receiver {kit.RECEIVER}")

    system = system_recipe(runtime["system_build"])
    handoff = staged / kit.HANDOFF
    table = build_handoff(args.esp, args.recovery, handoff)
    payload.update({kit.HANDOFF: handoff, INDEX: table})
    with zipfile.ZipFile(staged / kit.KIT, "x") as archive:
        add_zip_file(archive, "__main__.py", b"from storage_kit import main\nraise SystemExit(main())\n")
        for module in modules:
            add_zip_file(archive, module + ".py", LIB / (module + ".py"))
        for name in ("__init__", "ipsw", "util"):
            path = "unixnu/" + name + ".py"
            add_zip_file(archive, path, ROOT / "third_party/UniXNU/scripts" / path)
        for name in LICENSES:
            add_zip_file(archive, name, ROOT / name)
        hashes = {name: add_zip_file(archive, name, source) for name, source in payload.items()}
        if hashes[INDEX] != SYSTEM_INDEX or hashes["esp.img"] != json.loads(payload["esp.json"].read_bytes())["sha256"]:
            raise ValueError("Boot image or System index changed during packaging")
        for name, pin in TOOL_PINS.items():
            if name in hashes and hashes[name] != pin:
                raise ValueError(f"EDL tool digest mismatch: {name}")
        hashes.update(installer_tool_sources.bundle(archive, cable="cable" in transports))
        host_tools = {"ipsw": installer_tool_sources.IPSW}
        if "cable" in transports:
            host_tools["fastboot"] = installer_tool_sources.FASTBOOT
        info = dict(format=kit.FORMAT, product=PRODUCT, board=BOARD, system_build=runtime["system_build"],
                    storage=list(kit.MEDIA), transports=transports, layout_version=LAYOUT_VERSION,
                    data_mode="on-board", system=system, host_tools=host_tools, sha256=hashes)
        info["reset_sha256"] = sha256_file(args.recovery)
        info["runtime"] = runtime
        if args.system_url:
            info["system_url"] = published_url(args.system_url)
        manifest = json.dumps(info, sort_keys=True, indent=2) + "\n"
        add_zip_file(archive, "release.json", manifest.encode("ascii"))
    handoff.unlink()
    write_receipt(staged / "release.json", manifest)
    sums = {kit.KIT: sha256_file(staged / kit.KIT),
            "release.json": hashlib.sha256(manifest.encode("ascii")).hexdigest()}
    write_receipt(staged / "SHA256SUMS", "".join(f"{digest}  {name}\n" for name, digest in sums.items()))
    size = sum((staged / name).stat().st_size for name in (*sums, "SHA256SUMS"))
    if size > 500_000_000:
        raise ValueError(f"Installer release exceeds 500 MB ({size} bytes)")
    _check_inputs(revisions)
    return info


def build(args):
    if args.out.resolve() in (args.esp.resolve().parent, args.system.resolve().parent):
        raise ValueError("Use a separate output directory for the portable installer")
    receipts = (kit.KIT, "release.json", "SHA256SUMS")
    with media_writer(args.out), publication(args.out, commit_last=receipts) as staged:
        info = publish(args, staged)
    print(f"[install-kit] {args.out / kit.KIT}  UFS + NVMe  {', '.join(info['transports'])}  Data=on-board")
    print(f"[install-kit] {(args.out / kit.KIT).stat().st_size / 1e6:.2f} MB · {info['host_tools']}")
    print(f"[install-kit] System {info['system_build']} · Apple IPSW or local media · prepared on the install host")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    for name in ("esp", "system", "recovery", "receiver", "menu", "runtime", "out"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--loader", type=Path, help="Include EDL and USB cable installation tools")
    parser.add_argument("--system-url", help="Public Apple IPSW URL")
    args = parser.parse_args()
    try:
        build(args)
    except (KeyError, OSError, RuntimeError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"[install-kit] {error}\n")


if __name__ == "__main__":
    main()
