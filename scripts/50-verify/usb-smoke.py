#!/usr/bin/env python3
"""Check Q8B USB Fastboot transfer, or explicitly test a dual-boot XNU handoff."""

import argparse
import hashlib
import re
import secrets
import shutil
import subprocess
import tempfile
import time
import zlib
from pathlib import Path

SERIAL = "Q8B-MACOS-01"
ROOT = Path(__file__).resolve().parents[2]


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


def connect():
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
    return client, status


def check(payload):
    client, _ = connect()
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


def marked_kernel(source, tag):
    # Change only the Q8B logger's first line in a disposable test copy.
    line = b"[Q8B] UFS polled logger initialized (post arm_vm_init)\n"
    marker = f"[Q8B] USB boot {tag} UFS logger (post arm_vm_init)".encode()
    if not 0 < source.stat().st_size <= 256 * 1024**2:
        raise SystemExit("Expected a Q8B kernel of up to 256 MiB")
    data = source.read_bytes()
    if not data.startswith(b"\xcf\xfa\xed\xfe") or data.count(line) != 1:
        raise SystemExit("Select a raw project Mach-O containing the Q8B early logger")
    replacement = marker.ljust(len(line) - 1) + b"\n"
    if len(replacement) != len(line):
        raise SystemExit("Unexpected Q8B marker length")
    return data.replace(line, replacement)


def read_early(adb, out, tag):
    raw = subprocess.check_output([*adb, "exec-out", "dd if=/dev/sda bs=4096 skip=16 count=240 status=none"],
                                  timeout=20)
    if len(raw) != 240 * 4096 or not raw.startswith(b"Q8BLOG01\n"):
        raise SystemExit("Missing Q8B early log header")
    header = raw[:4096].split(b"\0", 1)[0].decode()
    (out / "early-header.txt").write_text(header)
    fields = dict(line.split("=", 1) for line in header.splitlines() if "=" in line)
    length = int(fields["total_bytes"])
    if not 0 < length <= 239 * 4096 or length != (int(fields["cur_lba"]) - 17) * 4096 + int(fields["sec_pos"]):
        raise SystemExit("Inconsistent Q8B early log length")
    data = raw[4096:4096 + length]
    (out / "early.log").write_bytes(data)
    if fields["errs"] != "0" or not data.startswith(f"[Q8B] USB boot {tag} ".encode()):
        raise SystemExit(f"Missing fresh XNU log marker {tag}, inspect {out}")
    print(f"[usb] XNU marker={tag} bytes={length} stage={fields['stage']}")
    for line in data.decode(errors="replace").splitlines():
        if "mount-complete volume Macintosh HD" in line or "offline scratch Data mount failed" in line:
            print(line)


def read_esp(adb, tmp, out, request, crc):
    # Read the FAT image on the host. No guest mounts or raw writes are needed.
    image = tmp / "esp.img"
    with image.open("wb") as stream:
        subprocess.run([*adb, "exec-out", "cat /dev/sda1"], stdout=stream, check=True, timeout=60)
    if image.stat().st_size != 256 * 1024**2:
        raise SystemExit("Expected the dual-boot 256 MiB ESP")
    listing = subprocess.check_output(["mdir", "-b", "-i", image, "::/EFI/Q8B/"], text=True)
    files = {Path(p).name.upper() for p in listing.splitlines()}
    pending = files.intersection({"FBBOOT.LZ4", "FBBOOT.TMP", "USB_FASTBOOT.FLAG", "BOOT_XNU.FLAG"})
    if pending:
        raise SystemExit(f"Unexpected pending requests {sorted(pending)}")
    for name in ("usb_fb.log", "xnu_preboot.log", "usb_boot.log"):
        result = subprocess.check_output(["mtype", "-i", image, f"::/EFI/Q8B/{name}"])
        (out / name).write_bytes(result)
    expect((out / "usb_fb.log").read_text(), f"boot id={request} published")
    loader = (out / "xnu_preboot.log").read_text()
    for field in (f"USB boot id=0x{request}", f"Verified USB Mach-O crc32=0x{crc}",
                  "BootMode: USB_FASTBOOT_BOOT", "DarwinBoot read entire USB kernel from memory"):
        expect(loader, field)
    if "Loader->Boot FAILED" in loader:
        raise SystemExit("DarwinBoot returned an error")


def check_boot(source, serial):
    if not serial or not all(shutil.which(tool) for tool in ("adb", "mdir", "mtype")):
        raise SystemExit("Set ADB_SERIAL and install adb and mtools for dual-boot verification")
    client, status = connect()
    expect(status, "boot=BootNext-000A")
    tag = secrets.token_hex(4)
    out = ROOT / "out" / "hardware-captures" / f"usb-boot-{tag}"
    out.mkdir(parents=True)
    with tempfile.TemporaryDirectory(dir=out) as work:
        tmp = Path(work)
        test = tmp / "kernel.macho"
        data = marked_kernel(source, tag)
        test.write_bytes(data)
        crc = f"{zlib.crc32(data):08x}"
        print(f"[usb] boot test marker={tag} crc32={crc} sha256={hashlib.sha256(data).hexdigest()}")
        response = run(*client, "boot", test)
        (out / "fastboot.log").write_text(response)
        match = re.search(r"id=([0-9a-f]{8}) kernel=(\d+) crc32=([0-9a-f]{8})", response)
        if not match or int(match[2]) != len(data) or match[3] != crc:
            raise SystemExit("Boot response does not match the test kernel")
        del data
        adb = ["adb", "-s", serial]
        print("[usb] Waiting for the Ubuntu recovery boot", flush=True)
        subprocess.run([*adb, "wait-for-device"], check=True, timeout=150)
        model = subprocess.check_output([*adb, "exec-out", "cat /proc/device-tree/model"], timeout=10)
        root = subprocess.check_output([*adb, "shell", "findmnt -n -o SOURCE /"], timeout=10)
        if model.rstrip(b"\0") != b"Radxa Dragon Q8B" or root.strip() != b"/dev/sda2":
            raise SystemExit("Unexpected ADB device or root partition")
        variables = subprocess.check_output([*adb, "shell", "efibootmgr"], timeout=10, text=True)
        if "BootNext:" in variables:
            raise SystemExit("BootNext remains set")
        read_early(adb, out, tag)
        read_esp(adb, tmp, out, match[1], crc)
    print(f"[usb] PASS request={match[1]} marker={tag} recovered Ubuntu, evidence in {out}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("payload", type=Path)
    parser.add_argument("--boot", metavar="ADB_SERIAL", help="boot a marked Q8B test copy and wait for Ubuntu")
    args = parser.parse_args()
    if args.boot is None:
        check(args.payload)
    else:
        check_boot(args.payload, args.boot)
