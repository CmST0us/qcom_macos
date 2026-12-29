#!/usr/bin/env python3
"""Create or reuse the compressed, immutable macOS media for Q8B."""
import argparse
import hashlib
import json
import lzma
from pathlib import Path
import stat
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from ufs_layout import BLOCK, FULL  # noqa: E402
from ufs_sparse import Media, pack  # noqa: E402


def build(image, target, expected, workers):
    size = FULL.root_blocks * BLOCK
    if not stat.S_ISREG(image.stat().st_mode) or image.stat().st_size != size:
        raise ValueError("System image does not fit the production partition")
    target.mkdir(parents=True, exist_ok=True)
    path = target / f"macos-system-{expected}.simg.xz"
    index = path.with_suffix(".json")
    if path.is_symlink() or index.is_symlink():
        raise ValueError("The compressed image and index must be regular files")
    report = None
    if path.is_file() and index.is_file():
        try:
            cached = json.loads(index.read_bytes())
            Media(path, cached, size, expected).verify()
            report = cached
        except (ValueError, lzma.LZMAError) as exc:
            print(f"[sparse] Rebuilding invalid cached media: {exc}", flush=True)
    if report is None:
        report = pack(image, path, expected, workers=workers)
        with tempfile.TemporaryDirectory(dir=target) as work:
            staged = Path(work) / "index.json"
            staged.write_text(json.dumps(report, indent=2) + "\n")
            staged.replace(index)
    print(f"[sparse] PASS  raw={size}  zero={report['zero_bytes']}  xz={report['compressed_bytes']}  "
          f"records={report['records']}  sha256={expected}", flush=True)
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--workers", type=int)
    args = parser.parse_args()
    with args.image.open("rb") as src:
        digest = hashlib.sha256()
        for data in iter(lambda: src.read(4 << 20), b""):
            digest.update(data)
    build(args.image, args.out, digest.hexdigest(), args.workers)


if __name__ == "__main__":
    main()
