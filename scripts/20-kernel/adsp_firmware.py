"""Stage the Radxa Dragon Q8B signed audio DSP image, pinned to its upstream revision."""
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile

NAME = "qcadsp8280.mbn"
REVISION = "4f01f252a4cdc6c7a04211ec957a2b3c8678a9ce"
URL = (f"https://raw.githubusercontent.com/radxa-pkg/radxa-firmware/{REVISION}/"
       f"radxa-firmware-sc8280xp/lib/firmware/qcom/sc8280xp/radxa/dragon-q8b/{NAME}")
SIZE = 14672460
SHA256 = "f0a0c673be8bcf5eb542692fb28506c6b98c1a4386f6bddca415af0fdafdfc0a"


def check(path):
    if (path.is_symlink() or not path.is_file() or path.stat().st_size != SIZE
            or hashlib.sha256(path.read_bytes()).hexdigest() != SHA256):
        raise SystemExit(f"Expected Radxa Dragon Q8B {NAME}, SHA-256 {SHA256}")


def stage(target):
    if not target.exists() and not target.is_symlink():
        target.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=target.parent) as work:
            image = Path(work) / NAME
            subprocess.run(["curl", "-fsSL", "--retry", "2", "--max-time", "120", "--output", image, URL],
                           check=True)
            check(image)
            try:
                target.hardlink_to(image)
            except FileExistsError:
                pass  # A concurrent build won the race. Verify its output below.
    check(target)


if __name__ == "__main__":
    stage(Path(sys.argv[1]))
