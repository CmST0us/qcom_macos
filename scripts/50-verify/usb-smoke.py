#!/usr/bin/env python3
"""Validate a physical Q8B USB Fastboot session without flashing any storage."""

import argparse
import subprocess
import time
import zlib
from pathlib import Path

SERIAL = "Q8B-MACOS-01"


def run(*args):
    p = subprocess.run(["fastboot", *args], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, text=True, timeout=60)
    print(p.stdout, end="", flush=True)
    if p.returncode:
        raise SystemExit(f"fastboot {' '.join(str(s) for s in args)} failed")
    return p.stdout


def expect(output, value):
    if value not in output:
        raise SystemExit(f"Missing Fastboot response: {value}")


def check(payload):
    lines = run("devices", "-l").splitlines()
    matches = [line for line in lines if line.split()[:2] == [SERIAL, "fastboot"]]
    if len(matches) != 1 or "usb:" not in matches[0]:
        raise SystemExit(f"Connect one {SERIAL} over USB")
    client = ("-s", SERIAL)
    expect(run(*client, "getvar", "product"), "product: Q8B-SC8280XP")
    expect(run(*client, "getvar", "is-userspace"), "is-userspace: yes")
    status = run(*client, "oem", "status")
    expect(status, "transport=usb udc=a600000.usb root=initramfs")
    expect(status, "esp=ok")

    length = payload.stat().st_size
    if not 0 < length <= 0x24000000:
        raise SystemExit("Select a nonempty file of up to 576 MiB")
    crc = 0
    with payload.open("rb") as fp:
        for chunk in iter(lambda: fp.read(1024 * 1024), b""):
            crc = zlib.crc32(chunk, crc)

    start = time.monotonic()
    run(*client, "stage", payload)
    elapsed = time.monotonic() - start
    expect(run(*client, "oem", "status"), f"downloaded={length} crc32={crc:08x}")
    print(f"[usb] PASS {length} bytes, CRC32 {crc:08x}, {length / 1048576 / elapsed:.2f} MiB/s")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("payload", type=Path)
    check(parser.parse_args().payload)
