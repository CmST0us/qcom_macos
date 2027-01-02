#!/usr/bin/env python3
"""Prepare the Q8B USB recovery kernel and build its standalone initramfs."""

import argparse
import gzip
import hashlib
import os
from pathlib import Path
import shutil
import stat
import subprocess
import tempfile

TOP = Path(__file__).resolve().parents[2]
USB = TOP / "build" / "usb-fastboot"
INPUTS = Path(os.environ.get("QCOM_MACOS_DL_DIR", TOP / "dl")) / "q8b-usb"
SOURCES = TOP / "firmware" / "fastboot"
LZ4 = TOP / "third_party" / "lz4" / "lib"

# Matched Radxa 7.0.11+ kernel and board DTB, both from a working Q8B.
BLOBS = {
    "usb.efi": ("/boot/vmlinuz", "7c0349fad9746857f4bb765268f068d062a60fea714dcb496b6ff718913890b2"),
    "usb.dtb": ("/boot/sc8280xp-radxa-dragon-q8b.dtb",
                "1473c2bd09910fc6762e24041939292c93e24cc7e8d6c17d6aa33d1cebbe6354"),
}


def verify(folder):
    for name, (_, digest) in BLOBS.items():
        path = folder / name
        if not path.is_file():
            raise SystemExit(f"Missing {path}. Use make usb-inputs ADB_SERIAL=... or supply pinned files.")
        if hashlib.sha256(path.read_bytes()).hexdigest() != digest:
            raise SystemExit(f"Unexpected kernel/DTB: {path}")
        print(name, digest)


def capture(serial):
    if not serial:
        raise SystemExit("Set ADB_SERIAL to the Q8B serial number")
    INPUTS.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=INPUTS) as staging:
        for name, (src, _) in BLOBS.items():
            subprocess.run(["adb", "-s", serial, "pull", src, str(Path(staging) / name)], check=True)
        verify(Path(staging))
        for name in BLOBS:
            path = INPUTS / name
            if path.exists() and path.read_bytes() != (Path(staging) / name).read_bytes():
                raise SystemExit(f"Preserve existing local input: {path}")
        for name in BLOBS:
            (Path(staging) / name).replace(INPUTS / name)


def initramfs(binary):
    # newc, uid/gid/mtime = 0. Include console so PID 1 has working stderr.
    archive = bytearray()

    def entry(name, mode, data=b"", rdev=(0, 0)):
        filename = name.encode() + b"\0"
        fields = (len(archive) + 1, mode, 0, 0, 1, 0, len(data),
                  0, 0, *rdev, len(filename), 0)
        archive.extend(b"070701" + "".join(f"{v:08x}" for v in fields).encode())
        archive.extend(filename)
        archive.extend(bytes(-len(archive) % 4))
        archive.extend(data)
        archive.extend(bytes(-len(archive) % 4))

    entry("dev", stat.S_IFDIR | 0o755)
    entry("dev/console", stat.S_IFCHR | 0o600, rdev=(5, 1))
    entry("init", stat.S_IFREG | 0o755, binary)
    entry("TRAILER!!!", 0)
    return gzip.compress(bytes(archive), mtime=0)


def build():
    verify(INPUTS)
    if not (LZ4 / "lz4.c").is_file():
        raise SystemExit("Fetch pinned LZ4 sources with make fetch")
    cc = os.environ.get("USB_CC") or shutil.which("aarch64-linux-gnu-gcc") or "gcc"
    machine = subprocess.check_output([cc, "-dumpmachine"], text=True).strip()
    if not machine.startswith("aarch64") or "linux" not in machine:
        raise SystemExit("Use make QCOM_MACOS_BACKEND=docker usb-fastboot with a Linux arm64 builder")
    USB.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=USB) as staging:
        tmp = Path(staging)
        subprocess.run([cc, "-std=gnu11", "-Os", "-static", "-s", "-Wall", "-Wextra", "-Werror",
                        "-ffunction-sections", "-Wl,--gc-sections", "-I", LZ4,
                        "-o", tmp / "init", "fb_proto.c", "boot_image.c", "usb/init.c",
                        "usb/transport.c", "usb/esp.c", "usb/media.c", "usb/boot.c",
                        "usb/cable.c", LZ4 / "lz4.c", "-lz", "-lcrypto"],
                       cwd=SOURCES, check=True)
        binary = (tmp / "init").read_bytes()
        (tmp / "usb.cpio.gz").write_bytes(initramfs(binary))
        for name in BLOBS:
            shutil.copyfile(INPUTS / name, tmp / name)
        verify(tmp)
        for name in (*BLOBS, "usb.cpio.gz"):
            (tmp / name).replace(USB / name)
    print("USB Fastboot payload:", USB)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--capture", metavar="ADB_SERIAL")
    opts = parser.parse_args()
    if opts.capture is not None:
        capture(opts.capture)
    else:
        build()
