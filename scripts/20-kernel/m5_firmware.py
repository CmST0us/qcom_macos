"""Extract and verify the pinned SC8280XP GPU firmware from the development board."""
import argparse
from hashlib import sha256
from pathlib import Path
import subprocess
import tempfile

FIRMWARE = {
    "a660_gmu.bin": (55252, "8acab7b417d9ebde89a1de9ae1e2c261d352fcab122e31ecd580cec9fe2ae5e7"),
    "a660_sqe.fw": (43292, "d222f3fe290ef0516ee0ec43082596bad2df0fcbc2e0bbb26987623cef90cf76"),
    "qcdxkmsuc8280.mbn": (14392, "d7b8cc648c2f020c0fb7770b2d844b40688e99fb541e45514533049611b34d5c"),
}
ZAP = "sc8280xp/LENOVO/21BX/qcdxkmsuc8280.mbn"


def check(path):
    data = path.read_bytes()
    if (len(data), sha256(data).hexdigest()) != FIRMWARE[path.name]:
        raise SystemExit(f"Q8B firmware mismatch: {path.name}")


def stage(directory, serial):
    def read(*command):
        return subprocess.check_output(["adb", "-s", serial, "exec-out", *command], timeout=12)

    if not serial:
        raise SystemExit("Specify the Q8B ADB_SERIAL")
    tree = "/sys/firmware/devicetree/base"
    gpu = tree + "/soc@0/gpu@3d00000"
    if (b"radxa,dragon-q8b" not in read("cat", tree + "/compatible").split(b"\0") or
            b"qcom,adreno-690.0" not in read("cat", gpu + "/compatible").split(b"\0") or
            read("cat", gpu + "/zap-shader/firmware-name").rstrip(b"\0") != ("qcom/" + ZAP).encode()):
        raise SystemExit("Unexpected GPU firmware provider")
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as scratch:
        for name in FIRMWARE:
            dest = directory / name
            if dest.exists():
                check(dest)
                continue
            entry = Path(scratch) / name
            if name == Path(ZAP).name:
                data = read("cat", "/lib/firmware/qcom/" + ZAP)
            else:
                data = read("zstdcat", "/lib/firmware/qcom/" + name + ".zst")
            entry.write_bytes(data)
            check(entry)
        for name in FIRMWARE:
            entry = Path(scratch) / name
            if entry.exists():
                entry.replace(directory / name)
            check(directory / name)
            print(f"[A690] {name} {FIRMWARE[name][0]} bytes OK")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--serial", required=True)
    parser.add_argument("--directory", type=Path, required=True)
    args = parser.parse_args()
    stage(args.directory, args.serial)
