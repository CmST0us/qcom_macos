"""Capture only the signed SC8280XP Iris Gen2 firmware selected by this board."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import tempfile

NAME = "vpu20_p4_gen2_s6.mbn"
SHA256 = "8d0931502da392529c4205226e8caf4ca1c8283c2a1b9e8c904c03442c617cb9"
SIZE = 2033188


def check(path):
    if not path.is_file() or path.stat().st_size != SIZE or hashlib.sha256(path.read_bytes()).hexdigest() != SHA256:
        raise SystemExit(f"Missing or changed Q8B VPU firmware {NAME}. Run make video-firmware with ADB_SERIAL.")


def stage(directory, serial):
    path = directory / NAME
    if path.exists():
        check(path)
        return
    if not serial:
        raise SystemExit("Specify the Q8B ADB_SERIAL or supply the pinned firmware")

    def read(name):
        return subprocess.check_output(["adb", "-s", serial, "exec-out", "cat", name], timeout=20)

    tree = "/sys/firmware/devicetree/base"
    codec = tree + "/soc@0/video-codec@aa00000"
    firmware = "qcom/vpu/" + NAME
    if (b"radxa,dragon-q8b" not in read(tree + "/compatible").split(b"\0") or
            read(codec + "/compatible").split(b"\0")[0] != b"qcom,sc8280xp-iris" or
            read(codec + "/firmware-name") != firmware.encode() + b"\0"):
        raise SystemExit("Unexpected board or video firmware provider")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as scratch:
        image = Path(scratch) / NAME
        image.write_bytes(read("/lib/firmware/" + firmware))
        check(image)
        image.replace(path)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", default="")
    parser.add_argument("--directory", type=Path, required=True)
    args = parser.parse_args()
    stage(args.directory, args.serial)
    print(f"[Q8B Iris] {NAME} {SIZE} bytes SHA256={SHA256}")
