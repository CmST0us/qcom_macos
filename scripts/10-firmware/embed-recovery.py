#!/usr/bin/env python3
"""Make a position-independent, read-only COFF section for J3 maintenance."""
import argparse
import hashlib
from pathlib import Path
import runpy
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from nvme_install import _check_inputs, _open_input, _revision
from recovery_media import INDEX, INDEX_BYTES, RUNTIME_ENTRY, SYSTEM_INDEX_SHA256, SystemReader


def system_index(source, inputs):
    if source.name == INDEX:
        inputs[source] = _revision(source, INDEX_BYTES)
        with _open_input(source, inputs[source]) as stream:
            digests = stream.read(INDEX_BYTES)
    else:
        if source.suffix == ".xz":
            metadata = source.with_suffix(".json")
            inputs[metadata] = _revision(metadata)
        reader = SystemReader(source)
        for _ in reader.iter_chunks():
            pass
        inputs.update(reader._revision)
        digests = reader.digests
    if len(digests) != INDEX_BYTES or hashlib.sha256(digests).hexdigest() != SYSTEM_INDEX_SHA256:
        raise ValueError("Wrong system index for installed-disk Recovery")
    return digests


def main():
    parser = argparse.ArgumentParser(allow_abbrev=False)
    parser.add_argument("assembly", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--system", type=Path)
    mode.add_argument("--fixture", type=Path)
    args = parser.parse_args()
    inputs = {}
    bundle = args.assembly.with_suffix(".payload")
    if args.fixture:
        bundle = args.fixture
    else:
        media = runpy.run_path(str(ROOT / "scripts/30-storage/build-recovery-media.py"))
        runtime = media["read_runtime"](ROOT / "build/recovery/runtime", inputs)
        with bundle.open("xb") as out:
            if args.system:
                out.write(system_index(args.system, inputs))
            for path in runtime.values():
                digest = bytes.fromhex(media["sha"](path))
                out.write(RUNTIME_ENTRY.pack(inputs[path][2], digest))
            for path in runtime.values():
                with path.open("rb") as stream:
                    while chunk := stream.read(1 << 20):
                        out.write(chunk)
        _check_inputs(inputs)

    if bundle.parent != args.assembly.parent or not bundle.stem.isalnum() or bundle.suffix not in (".bin", ".payload"):
        raise ValueError("Use an adjacent Recovery payload with a simple filename")
    args.assembly.write_text(
        '.section .rdata,"dr"\n.balign 16\n.ascii "Q8BCableIndexV01"\n.global qcom_macos_lab_start\nqcom_macos_lab_start:\n'
        f'.incbin "{bundle.name}"\n'
        '.global qcom_macos_lab_end\nqcom_macos_lab_end:\n', encoding="ascii")


if __name__ == "__main__":
    main()
