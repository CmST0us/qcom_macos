#!/usr/bin/env python3
"""Publish a QcomMacos external boot disk as a regular GPT image."""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
from pathlib import Path
import runpy
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from mk_edl_bundle import read_efi_file, unique_object
from nvme_install import _revision
from recovery_content import SYSTEM_BYTES, SystemReader
from recovery_media import (INDEX, INDEX_BYTES, RUNTIME_FILES, SYSTEM_INDEX_SHA256, UFS_REQUIREMENT,
                            check_runtime, make_image, make_minimal, publish, sha)
from release_names import RECOVERY_IMAGES
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK


def _read_runtime(directory, inputs):
    receipt = directory / "runtime.json"
    inputs[receipt] = _revision(receipt)
    metadata = json.loads(receipt.read_bytes(), object_pairs_hook=unique_object)
    check_runtime(metadata)
    files = {name: directory / name for name in RUNTIME_FILES}
    for name, path in files.items():
        inputs[path] = _revision(path)
        if metadata["files"][name] != {"bytes": inputs[path][2], "sha256": sha(path)}:
            raise ValueError(f"Recovery runtime receipt mismatch: {name}")
    return files, metadata


def read_runtime(directory, inputs):
    """Keep the ordered file mapping consumed by embed-recovery.py."""
    return _read_runtime(directory, inputs)[0]


def verify_source(source, header, revisions):
    # make_image authenticates the repair index or streams and hashes the entire
    # System. Check the signed layout here by decoding only the first frame.
    if source.name == INDEX:
        revisions[source] = _revision(source)
        return
    reader = SystemReader(source, expected_sha256=IMAGE_SHA256, size=SYSTEM_BYTES)
    reader.read(0, BLOCK, digest=hashlib.sha256(header).digest())
    revisions.update(reader._revision)


def supports_ufs_esp(esp):
    # The release checks already bind the selector and kernel to the actual FAT.
    # Fixed-capacity kernels share the layout v3 prefix but report "blocks=".
    args = read_efi_file(esp, "Q8B/BOOT_ARGS.TXT").split()
    return (b"q8b-disk=auto" in args
            and b"q8b-ufs-lun" in read_efi_file(esp, "Q8B/Q8BStart.efi")
            and b"Q8B UFS layout v3: lun0=" in read_efi_file(esp, "Q8B/kernel.macho"))


def build(args):
    version = getattr(args, "boot_version", None)
    manager = getattr(args, "manager", None)
    require_ufs = getattr(args, "require_ufs", False)
    if (version is None) != (manager is None):
        raise ValueError("Supply --boot-version and --manager together")
    if require_ufs and (manager is not None or args.data_image
                        or (args.kind == "install" and not args.runtime)):
        raise ValueError(UFS_REQUIREMENT)
    if version is not None:
        if args.kind == "minimal":
            raise ValueError("Boot slots require install or rescue media")
        if type(version) is not int or not 0 < version < 1 << 64:
            raise ValueError("--boot-version must be a positive uint64")
    kit = runpy.run_path(str(Path(__file__).with_name("build-recovery-kit.py")))
    revisions = {args.loader: _revision(args.loader)}
    kit["check_recovery"](args.loader, revisions[args.loader])
    source = args.source or args.system
    options = {}
    runtime = None
    if args.kind == "minimal":
        if args.runtime or args.data_image or args.esp or args.system or args.source:
            raise ValueError("The wired boot disk requires only the Recovery application")
    else:
        if not args.esp or not source:
            raise ValueError("Supply --esp and a matching --system or --source")
        if source.name == INDEX and args.kind != "rescue":
            raise ValueError(f"{INDEX} is only valid for rescue media")
        if args.source and args.source.suffix == ".xz":
            index = args.source.with_suffix(".json")
            revisions[index] = _revision(index)
        if not args.system or args.data_image:
            installer = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))
        if args.system:
            revisions.update(kit["verify_release"](args.system, args.esp))
        else:
            esp_inputs, header = installer["verify_esp"](args.esp)
            kit["check_esp_files"](args.esp)
            revisions.update(esp_inputs)
            verify_source(source, header, revisions)
        if manager is not None:
            revisions[manager] = _revision(manager)
        elif not args.data_image:
            options["ufs_esp"] = supports_ufs_esp(args.esp)
            if require_ufs and not options["ufs_esp"]:
                raise ValueError(UFS_REQUIREMENT)
            options["require_ufs"] = require_ufs
        if args.kind == "rescue":
            if args.runtime or args.data_image:
                raise ValueError("The rescue image must not carry Data")
            options["repair_only"] = True
        elif args.runtime:
            options["runtime"], runtime = _read_runtime(args.runtime, revisions)
        elif args.data_image:
            revisions[args.data_image] = _revision(args.data_image)
            options["data_blocks"] = installer["verify_data"](args.data_image)
            options["data"] = args.data_image
        else:
            raise ValueError("Select the board runtime or an unconfigured APFS volume")

    def build_image(image):
        if args.kind == "minimal":
            return make_minimal(image, loader=args.loader, require_ufs=require_ufs)
        boot = args.esp
        if manager is not None:
            from boot_slot_media import build_slot_esp

            boot = image.parent / "esp.img"
            options["slots"] = build_slot_esp(args.esp, manager, boot, release=version)
            if options["slots"]["slot"]["release"] != version:
                raise ValueError("Slot ESP differs from the requested --boot-version")
        info = make_image(image, loader=args.loader, boot=boot, system=source,
                          verified_inputs=revisions, **options)
        if manager is not None:
            boot.unlink()
        if args.kind == "install":
            # The build graph reuses the exact FAT table in the maintenance tools.
            with image.open("rb") as stream:
                stream.seek(info["offsets"]["Q8B/" + INDEX])
                table = stream.read(INDEX_BYTES)
            if len(table) != INDEX_BYTES or hashlib.sha256(table).hexdigest() != SYSTEM_INDEX_SHA256:
                raise ValueError("Incomplete or mismatched embedded System index")
            (image.parent / INDEX).write_bytes(table)
        return info

    metadata = publish(args.kind, args.out, build_image, inputs=revisions, system=source,
                       runtime=runtime, data_blocks=options.get("data_blocks", 0))
    suffix = f"  boot_version={version}" if version is not None else ""
    print(f"[Recovery] {args.out / metadata['image']}  {metadata['bytes']} bytes  {metadata['sha256']}  "
          f"Data={metadata['data_mode']}  installation_target={metadata['installation_target']}{suffix}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("kind", choices=RECOVERY_IMAGES)
    parser.add_argument("--loader", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--esp", type=Path)
    parser.add_argument("--require-ufs", action="store_true",
                        help="Require a universal single-slot rescue or on-board install image for UFS LUN 0 and J3 NVMe")
    parser.add_argument("--boot-version", type=int, metavar="N", help="Positive uint64 release for dual-slot media")
    parser.add_argument("--manager", type=Path, help="QcomMacosSlotStart.efi for --boot-version")
    parser.add_argument("--system", type=Path, help="Raw SHNGROOT, optional with --source")
    parser.add_argument("--source", type=Path, help=f"System segments, sparse XZ with adjacent JSON or rescue {INDEX}")
    method = parser.add_mutually_exclusive_group()
    method.add_argument("--data-image", type=Path)
    method.add_argument("--runtime", type=Path)
    try:
        build(parser.parse_args())
    except (OSError, ValueError, RuntimeError, TypeError, KeyError, lzma.LZMAError) as exc:
        parser.exit(1, f"[Recovery] {exc}\n")


if __name__ == "__main__":
    main()
