#!/usr/bin/env python3
"""Publish a Q8B external boot disk as a regular GPT image."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import runpy
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from apfs_partition import TEMPLATE_DIGEST
from artifact_publish import media_writer, publication, write_receipt
from mk_edl_bundle import unique_object
from nvme_install import _check_inputs, _revision
from recovery_fat import write_image
from recovery_media import INDEX, LOADER, RUNTIME_FILES, SYSTEM_INDEX_SHA256, make_image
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


def build(args):
    kit = runpy.run_path(str(Path(__file__).with_name("build-recovery-kit.py")))
    revisions = {args.loader: _revision(args.loader)}
    kit["check_recovery"](args.loader, revisions[args.loader])
    sources = [args.loader]
    options = {}
    if args.kind == "minimal":
        if args.runtime or args.data_image or args.esp or args.system or args.source:
            raise ValueError("The wired boot disk requires only the Recovery application")
    else:
        if not args.esp or not args.system:
            raise ValueError("Supply the clean production ESP and matching SHNGROOT")
        revisions.update(kit["verify_release"](args.system, args.esp))
        sources.extend([args.esp, args.system])
        if args.source:
            sources.append(args.source)
        if args.kind == "rescue":
            if args.runtime or args.data_image:
                raise ValueError("The rescue image must not carry Data")
            options["repair_only"] = True
        elif args.runtime:
            options["runtime"] = read_runtime(args.runtime, revisions)
        elif args.data_image:
            installer = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))
            revisions[args.data_image] = _revision(args.data_image)
            options["data_blocks"] = installer["verify_data"](args.data_image)
            options["data"] = args.data_image
        else:
            raise ValueError("Select the board runtime or an unconfigured APFS volume")
    out = args.out
    if out.is_symlink() or any(path.resolve().is_relative_to(out.resolve()) for path in (*sources, *revisions)):
        raise ValueError("Choose a separate Recovery destination")
    outputs = ("Q8B-Recovery.img", "release.json", "SHA256SUMS")
    with media_writer(out), publication(out, commit_last=outputs[1:]) as staged:
        image = staged / outputs[0]
        if args.kind == "minimal":
            info = write_image(image, {LOADER: args.loader})
        else:
            info = make_image(image, loader=args.loader, boot=args.esp, system=args.source or args.system,
                              verified_inputs=revisions, **options)
        digest = sha(image)
        mode = "on-board" if args.runtime else "prebuilt" if args.data_image else "none"
        metadata = dict(format="q8b-recovery-disk-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                        layout_version=LAYOUT_VERSION, kind=args.kind, installation_target="J3 NVMe",
                        logical_sector_bytes=512, data_mode=mode, data_bytes=options.get("data_blocks", 0) * BLOCK,
                        firmware_sha256=sha(args.loader), image=outputs[0], sha256=digest, **info)
        if args.kind != "minimal":
            metadata.update(system_sha256=IMAGE_SHA256, system_index_sha256=SYSTEM_INDEX_SHA256,
                            boot_sha256=sha(args.esp))
        if args.runtime:
            metadata["runtime"] = json.loads((args.runtime / "runtime.json").read_bytes())
        _check_inputs(revisions)
        write_receipt(staged / outputs[1], json.dumps(metadata, ensure_ascii=False, sort_keys=True, indent=2) + "\n")
        write_receipt(staged / outputs[2], f"{digest}  {outputs[0]}\n{sha(staged / outputs[1])}  {outputs[1]}\n")
    print(f"[Recovery] {out / outputs[0]}  {info['bytes']} bytes  {digest}  Data={mode}")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("kind", choices=("minimal", "rescue", "install"))
    parser.add_argument("--loader", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--esp", type=Path)
    parser.add_argument("--system", type=Path)
    parser.add_argument("--source", type=Path, help=f"Alternative segments, sparse XZ or rescue {INDEX}")
    method = parser.add_mutually_exclusive_group()
    method.add_argument("--data-image", type=Path)
    method.add_argument("--runtime", type=Path)
    try:
        build(parser.parse_args())
    except (OSError, ValueError, RuntimeError, TypeError, KeyError) as exc:
        parser.exit(1, f"[Recovery] {exc}\n")


if __name__ == "__main__":
    main()
