#!/usr/bin/env python3
"""Publish a Q8B external boot disk as a regular GPT image."""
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
from apfs_partition import TEMPLATE_DIGEST
from artifact_publish import media_writer, publication, write_receipt
from mk_edl_bundle import read_efi_file, unique_object
from nvme_install import _check_inputs, _revision
from recovery_content import SYSTEM_BYTES, SystemReader
from recovery_fat import write_image
from recovery_media import INDEX, INDEX_BYTES, LOADER, RUNTIME_FILES, SYSTEM_INDEX_SHA256, UFS_REQUIREMENT, make_image
from recovery_usb import NVME_TARGET, UNIVERSAL_TARGET, WIRED_UFS_MARKERS
from release_names import PREVIOUS_IMAGE, RECOVERY_IMAGES
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, LAYOUT_VERSION


def sha(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def read_runtime(directory, inputs):
    receipt = directory / "runtime.json"
    inputs[receipt] = _revision(receipt)
    metadata = json.loads(receipt.read_bytes(), object_pairs_hook=unique_object)
    if (metadata.get("format") != "q8b-recovery-runtime-v1" or metadata.get("system_build") != "26C5035r"
            or metadata.get("board") != "Radxa Dragon Q8B" or metadata.get("template_sha256") != TEMPLATE_DIGEST
            or set(metadata["files"]) != set(RUNTIME_FILES)):
        raise ValueError("Incompatible Recovery runtime")
    files = {name: directory / name for name in RUNTIME_FILES}
    for name, path in files.items():
        inputs[path] = _revision(path)
        if metadata["files"][name] != {"bytes": inputs[path][2], "sha256": sha(path)}:
            raise ValueError(f"Recovery runtime receipt mismatch: {name}")
    return files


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
            options["runtime"] = read_runtime(args.runtime, revisions)
        elif args.data_image:
            revisions[args.data_image] = _revision(args.data_image)
            options["data_blocks"] = installer["verify_data"](args.data_image)
            options["data"] = args.data_image
        else:
            raise ValueError("Select the board runtime or an unconfigured APFS volume")
    out = args.out
    sources = [*revisions, source] if source else revisions
    if out.is_symlink() or any(path.resolve().is_relative_to(out.resolve()) for path in sources):
        raise ValueError("Choose a separate Recovery destination")
    outputs = (RECOVERY_IMAGES[args.kind], "release.json", "SHA256SUMS")
    with media_writer(out), publication(out, commit_last=outputs[1:], optional=(PREVIOUS_IMAGE,)) as staged:
        image = staged / outputs[0]
        if args.kind == "minimal":
            info = write_image(image, {LOADER: args.loader})
            info["pins"] = {LOADER: sha(args.loader)}
            loader = args.loader.read_bytes()
            wired_ufs = all(marker in loader for marker in WIRED_UFS_MARKERS)
            if require_ufs and not wired_ufs:
                raise ValueError("The minimal disk requires a UFS-capable TCP4 receiver")
            info["installation_target"] = UNIVERSAL_TARGET if wired_ufs else NVME_TARGET
        else:
            boot = args.esp
            if manager is not None:
                from boot_slot_media import build_slot_esp

                boot = staged / "esp.img"
                options["slots"] = build_slot_esp(args.esp, manager, boot, release=version)
                if options["slots"]["slot"]["release"] != version:
                    raise ValueError("Slot ESP differs from the requested --boot-version")
            info = make_image(image, loader=args.loader, boot=boot, system=source,
                              verified_inputs=revisions, **options)
            if manager is not None:
                boot.unlink()
            if args.kind == "install":
                # Reuse the exact table embedded in the FAT image when building
                # maintenance tools. The release receipt already pins its digest.
                with image.open("rb") as stream:
                    stream.seek(info["offsets"]["Q8B/" + INDEX])
                    table = stream.read(INDEX_BYTES)
                if len(table) != INDEX_BYTES or hashlib.sha256(table).hexdigest() != SYSTEM_INDEX_SHA256:
                    raise ValueError("Incomplete or mismatched embedded System index")
                (staged / INDEX).write_bytes(table)
        digest = sha(image)
        mode = "on-board" if args.runtime else "prebuilt" if args.data_image else "none"
        metadata = dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                        layout_version=LAYOUT_VERSION, kind=args.kind,
                        logical_sector_bytes=512, data_mode=mode, data_bytes=options.get("data_blocks", 0) * BLOCK,
                        firmware_sha256=info["pins"][LOADER], image=outputs[0], sha256=digest, **info)
        if args.kind != "minimal":
            metadata.update(system_sha256=IMAGE_SHA256, system_index_sha256=SYSTEM_INDEX_SHA256,
                            boot_sha256=info["pins"]["Q8B/BOOT.IMG"])
        if args.runtime:
            metadata["runtime"] = json.loads((args.runtime / "runtime.json").read_bytes())
        _check_inputs(revisions)
        write_receipt(staged / outputs[1], json.dumps(metadata, ensure_ascii=False, sort_keys=True, indent=2) + "\n")
        write_receipt(staged / outputs[2], f"{digest}  {outputs[0]}\n{sha(staged / outputs[1])}  {outputs[1]}\n")
    suffix = f"  boot_version={version}" if version is not None else ""
    print(f"[Recovery] {out / outputs[0]}  {info['bytes']} bytes  {digest}  Data={mode}  "
          f"installation_target={info['installation_target']}{suffix}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("kind", choices=RECOVERY_IMAGES)
    parser.add_argument("--loader", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--esp", type=Path)
    parser.add_argument("--require-ufs", action="store_true",
                        help="Require a universal single-slot rescue or on-board install image for UFS LUN 0 and J3 NVMe")
    parser.add_argument("--boot-version", type=int, metavar="N", help="Positive uint64 release for dual-slot media")
    parser.add_argument("--manager", type=Path, help="Q8BSlotStart.efi for --boot-version")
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
