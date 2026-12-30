#!/usr/bin/env python3
"""在同一块临时 GPT 盘上冷启动已通过 verify-release 的常驻 EFI，模拟 XNU 健康回执。"""
import argparse
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import stat
import struct
import subprocess
import sys
import tempfile
import time

LIB = Path(__file__).resolve().parents[1] / "lib"
sys.path.insert(0, str(LIB))
import mk_edl_bundle as edl  # noqa: E402
from firmware_clock import clock_argument  # noqa: E402
from resident_package_policy import validate_adreno_handoff  # noqa: E402
from ufs_layout import FULL  # noqa: E402

SECTOR = 512
BLOCK = 4096
ESP_OFFSET = 1 << 20
USER_END = 31_246_080  # Exclusive, in the board's 4 KiB units.
LOG_BLOCKS = 8192
LOG_LBA = USER_END - LOG_BLOCKS
COUNTER = struct.Struct("<c2sBIQ")
REQUIRED = 15
Q8B = "::/EFI/Q8B/"
PREBOOT = "XNU_PREBOOT.LOG"
USB = "USB_BOOT.LOG"
HANDOFF = b"DARWINBOOT: hand-off to the kernel"
USB_START = b"[Q8BStart] Launching USB Fastboot"
BOOT_TIMEOUT = 60


def size_sparse_disk(disk, capacity):
    # Probe sparseness before extending the temporary file to the full capacity.
    if not stat.S_ISREG(os.fstat(disk.fileno()).st_mode):
        raise ValueError("Expected a regular file")
    disk.truncate(ESP_OFFSET)
    if os.fstat(disk.fileno()).st_blocks * SECTOR >= ESP_OFFSET:
        raise ValueError("Expected a sparse file")
    disk.truncate(capacity)


def write_gpt(disk, esp_size, *, full=True):
    # virtio-blk uses 512-byte LBAs. Preserve both 1 MiB margins of LUN 0.
    first = ESP_OFFSET // SECTOR
    data = first + esp_size // SECTOR
    end = USER_END * BLOCK // SECTOR
    backup = end + first - 1
    if esp_size <= 0 or esp_size % BLOCK or ESP_OFFSET + esp_size > LOG_LBA * BLOCK:
        raise ValueError("Invalid ESP extent")
    size_sparse_disk(disk, (backup + 1) * SECTOR)

    if full:
        if esp_size != FULL.efi_blocks * BLOCK:
            raise ValueError("Invalid production ESP size")
        primary, secondary = FULL.gpt(SECTOR)
        disk.write(primary)
        disk.seek(-len(secondary), os.SEEK_END)
        disk.write(secondary)
        return

    mbr = bytearray(SECTOR)
    struct.pack_into("<B3xII", mbr, 450, 0xEE, 1, backup)
    mbr[510:] = b"\x55\xaa"
    entries = bytearray(128 * 128)
    struct.pack_into("<16s16sQQQ72s", entries, 0, edl.EFI_TYPE_GUID, edl.EFI_PART_GUID,
                     first, data - 1, 0, "efi".encode("utf-16le"))
    struct.pack_into("<16s16sQQQ72s", entries, 128, edl.LINUX_DATA_GUID, edl.USERDATA_PART_GUID,
                     data, end - 1, 0, "userdata".encode("utf-16le"))
    mirror = backup - len(entries) // SECTOR

    def header(current, other, table):
        buf = bytearray(SECTOR)
        struct.pack_into("<8sIIIIQQQQ16sQIII", buf, 0, b"EFI PART", 0x10000, 92, 0, 0,
                         current, other, first, end - 1, edl.DISK_GUID, table, 128, 128, edl.crc32(entries))
        struct.pack_into("<I", buf, 16, edl.crc32(buf[:92]))
        return buf

    disk.write(mbr + header(1, backup, 2) + entries)
    disk.seek(mirror * SECTOR)
    disk.write(entries + header(backup, 1, mirror))


def restore_esp(disk, esp, size):
    esp.seek(0)
    disk.seek(ESP_OFFSET)
    shutil.copyfileobj(esp, disk, 4 << 20)
    if disk.tell() != ESP_OFFSET + size:
        raise ValueError("ESP size changed during copy")
    disk.flush()


def health_block(attempt, *, layout=FULL):
    # Q8BBootHealth.h: SHLOG001 v5, three healthy samples committed by round four.
    block = bytearray(BLOCK)
    rounds = 4
    struct.pack_into("<8sIIQQ8I6I", block, 0, b"SHLOG001", 5, 168, time.monotonic_ns(), layout.log_first,
                     layout.log_blocks, 1, 1024, 0, 1025, 16, 447, rounds,
                     6, rounds, 0, 0, 0, 2)
    struct.pack_into("<4sIQIII", block, 256, b"QBH1", REQUIRED, attempt, 3, 2, REQUIRED)
    struct.pack_into("<I", block, 284, edl.crc32(block[:284]))
    return block


def read_attempt(raw, count):
    if len(raw) != COUNTER.size:
        raise ValueError(f"BOOT_FAIL.CNT length {len(raw)}, expected {COUNTER.size}")
    digit, tag, required, crc, attempt = COUNTER.unpack(raw)
    if (digit != str(count).encode() or tag != b"B1" or required != REQUIRED or not attempt
            or crc != edl.crc32(COUNTER.pack(digit, tag, required, 0, attempt))):
        raise ValueError(f"Invalid BOOT_FAIL.CNT {raw.hex()}, expected count {count}")
    return attempt


def fat(disk, tool, *args):
    return subprocess.check_output([tool, "-i", f"{disk.name}@@{ESP_OFFSET}", *args],
                                   stdin=subprocess.DEVNULL, timeout=10,
                                   env=dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC"))


def read_file(disk, name):
    return fat(disk, "mcopy", Q8B + name, "-")


def q8b_files(disk):
    listing = fat(disk, "mdir", "-a", "-b", Q8B).decode().splitlines()
    return {line.rsplit("/", 1)[-1].upper() for line in listing}


def reports(disk):
    return q8b_files(disk) & {PREBOOT, USB}


def detect_edk2():
    return subprocess.check_output(["bash", "-ec", 'source "$1"\ndetect_qemu_edk2', "bash",
                                    LIB / "common.sh"], text=True, timeout=10).strip()


def run_qemu(disk, edk2, failsafe, *, nvme=None):
    # Only the boot disk survives a cold boot. Each process gets fresh NVRAM and a pipe.
    nvram = Path(disk.name).with_name("vars.fd")
    with nvram.open("wb") as stream:
        stream.truncate(64 << 20)
    command = [
        "qemu-system-aarch64", "-M", "virt", "-cpu", "max,pauth-impdef=on", "-m", "16384",
        "-nic", "none", "-nographic", "-monitor", "none", "-no-reboot",
        "-drive", f"if=pflash,format=raw,readonly=on,file={str(edk2).replace(',', ',,')}",
        "-drive", f"if=pflash,format=raw,file={str(nvram).replace(',', ',,')}",
    ]
    image = str(disk.name).replace(",", ",,")
    if nvme is None:
        command += ["-drive", f"if=virtio,format=raw,file={image}"]
    else:
        # One controller with its implicit namespace 1. QEMU NVMe CLI (GPL-2.0)
        # https://www.qemu.org/docs/master/system/devices/nvme.html
        command += [
            "-nodefaults", "-serial", "stdio",
            "-drive", f"if=none,id=ssd,format=raw,file={image}",
            "-device", "nvme,drive=ssd,serial=Q8BTEST,bootindex=1,"
                       f"logical_block_size={nvme.sector_size},physical_block_size={nvme.sector_size}",
        ]
    console = bytearray()
    deadline = time.monotonic() + BOOT_TIMEOUT
    markers = (HANDOFF, USB_START, b"Loader->Boot FAILED", b"[Q8BStart] USB Fastboot failed")
    with subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as vm:
        try:
            while len(console) < 1 << 20:
                left = deadline - time.monotonic()
                if left <= 0:
                    raise TimeoutError(f"QEMU timeout after {BOOT_TIMEOUT}s\n{console[-1200:].decode(errors='replace')}")
                # AAVMF can route ConOut away from stdio. USB_BOOT.LOG is the rescue verdict.
                if not select.select([vm.stdout], [], [], min(left, 0.5) if failsafe else left)[0]:
                    if failsafe and USB in reports(disk):
                        break
                    continue
                chunk = os.read(vm.stdout.fileno(), 65536)
                if not chunk:
                    break
                console.extend(chunk)
                if any(marker in console for marker in markers):
                    break
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait(timeout=5)

    if failsafe:
        if HANDOFF in console or b"Loader->Boot FAILED" in console:
            raise ValueError("Failsafe entered DarwinBoot")
    else:
        if (HANDOFF not in console or b"DARWINBOOT: inputs validated; exiting boot services" not in console
                or USB_START in console or b"Loader->Boot FAILED" in console):
            raise ValueError(f"Expected DarwinBoot handoff\n{console[-1200:].decode(errors='replace')}")
        validate_adreno_handoff(console.decode(errors="replace"))


def nvme_handoff_args(args, lines, nsid):
    clocks = [line for line in lines if line.startswith("Q8B RTC:")]
    if len(clocks) > 1 or any(word.partition("=")[0] == "q8b-rtc" for word in args.split()):
        raise ValueError("Invalid NVMe firmware time source")
    # A pre-RTC image has neither a sample nor the runtime argument.
    stamp = clock_argument(clocks[0]) if clocks else ""
    selected = args + stamp + f" q8b-nsid=0x{nsid:08x}"
    if len(selected) + len(" q8b-boot=0x0000000000000000") >= 1024:
        raise ValueError("NVMe handoff exceeds the DarwinBoot argument buffer")
    return selected


def boot(disk, edk2, args, attempts, count, *, accepted=False, nvme=None):
    # Remove both reports while QEMU is stopped, including any in the original ESP.
    for name in reports(disk):
        fat(disk, "mdel", Q8B + name)
    if reports(disk):
        raise ValueError("Stale EFI report survived deletion")
    failsafe = count == 3
    run_qemu(disk, edk2, failsafe, nvme=nvme)
    report = USB if failsafe else PREBOOT
    if reports(disk) != {report}:
        raise ValueError(f"Expected only a fresh {report}")
    lines = read_file(disk, report).decode("ascii").splitlines()

    def expect(key, value):
        found = [line for line in lines if line.startswith(key + ":")]
        if found != ([] if value is None else [f"{key}: {value}"]):
            raise ValueError(f"{report} expected {key}={value}, got {found}")

    expect("BOOT_FAIL.CNT", count)
    expect("BootHealth", "accepted" if accepted else None)
    if nvme is not None:
        media = [line for line in lines if line.startswith("[Q8BStart] NVMe ")]
        expected = (f"[Q8BStart] NVMe nsid=1 bps={nvme.sector_size} last={nvme.sector_count - 1} "
                    f"log4k={nvme.log_first} args={len(args)} stage=log status=0x0000000000000000 "
                    f"ack={int(accepted)}")
        if media != [expected]:
            raise ValueError(f"{report} expected {expected}, got {media}")
    if failsafe:
        expect("USB Fastboot", "FASTBOOT_FAILSAFE")
        if read_attempt(read_file(disk, "BOOT_FAIL.CNT"), count) != attempts[-1]:
            raise ValueError("Failsafe changed the pending attempt")
        print("[qemu-boot-health] USB_BOOT.LOG  count=3  FASTBOOT_FAILSAFE", flush=True)
        return

    expect("BootMode", "STANDALONE_AUTO")
    expect("ArgsSource", "BOOT_ARGS.TXT")
    if "q8b-apfs=1" in args.split():
        expect("Ramdisk", "none")
    attempt = read_attempt(read_file(disk, "BOOT_FAIL.CNT"), count + 1)
    if attempt in attempts:
        raise ValueError(f"Reused attempt {attempt:016x}")
    boot_args = [line for line in lines if line.startswith("BootArgs:")]
    if len(boot_args) != 1:
        raise ValueError("Expected one BootArgs line")
    match = re.fullmatch(r"BootArgs: (.+) q8b-boot=0x([0-9a-fA-F]{16})", boot_args[0])
    selected = nvme_handoff_args(args, lines, 1) if nvme is not None else args
    if not match or match[1] != selected or int(match[2], 16) != attempt:
        raise ValueError("BootArgs and BOOT_FAIL.CNT disagree")
    attempts.append(attempt)
    print(f"[qemu-boot-health] handoff #{len(attempts)}  attempt=0x{attempt:016x}  "
          f"accepted={accepted}  count={count}->{count + 1}", flush=True)
    return attempt


def verify(disk, esp, edk2, *, full=True):
    size = os.fstat(esp.fileno()).st_size
    write_gpt(disk, size, full=full)
    restore_esp(disk, esp, size)
    args = read_file(disk, "BOOT_ARGS.TXT").decode("ascii").rstrip("\r\n")
    attempts = []
    for count in range(4):
        boot(disk, edk2, args, attempts, count)

    restore_esp(disk, esp, size)
    attempts.clear()
    for index in range(10):
        attempt = boot(disk, edk2, args, attempts, 0, accepted=index > 0)
        receipt = health_block(attempt)
        disk.seek(LOG_LBA * BLOCK)
        disk.write(receipt)
        disk.flush()
    # Boot 11 consumes receipt 10. Leave the very same block in place for boot 12.
    boot(disk, edk2, args, attempts, 0, accepted=True)
    disk.seek(LOG_LBA * BLOCK)
    if disk.read(BLOCK) != receipt:
        raise ValueError("Missing stale receipt for replay")
    boot(disk, edk2, args, attempts, 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True, metavar="DIR")
    image = parser.parse_args().release / "esp.img"
    try:
        if not stat.S_ISREG(image.lstat().st_mode):
            raise ValueError("Expected a regular esp.img")
        edk2 = detect_edk2()
        with tempfile.TemporaryDirectory(prefix="qemu-boot-health-") as temp:
            with (Path(temp) / "disk.img").open("x+b") as disk, image.open("rb") as esp:
                manifest = json.loads(image.with_name("build-info.json").read_bytes())
                verify(disk, esp, edk2, full=manifest.get("layout_version") in (2, 3))
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        print(f"[qemu-boot-health] FAIL  {exc}", file=sys.stderr)
        return 1
    print("[qemu-boot-health] PASS  16 cold boots, failsafe on #4, 10 simulated receipts accepted, stale receipt rejected")
    return 0


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    raise SystemExit(main())
