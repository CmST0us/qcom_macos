#!/usr/bin/env python3
"""Exercise the RAM Fastboot ESP and GPT stage on one temporary QEMU NVMe disk."""
from hashlib import sha256
import importlib
import os
from pathlib import Path
import re
import socket
from struct import Struct
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
from mk_esp_image import run_mtools
from nvme_layout import NvmeLayout
from ufs_layout import ALIGN, BLOCK

health = importlib.import_module("verify-qemu-boot-health")
LOOPBACK = "127.0.0.1"
FRAME_LENGTH = Struct(">Q")
ESP_BYTES = 512 << 20
CHUNK = 8 << 20
CHUNKS = ESP_BYTES // CHUNK
TRANSACTION = b"\xa5" * BLOCK
APPLICATION = "RadxaQ8BRamFastbootTest.efi"


def exchange(stream, payload, label, expected=b"OKAY"):
    """One TCP v1 frame, followed by any INFO packets and exactly one status."""
    stream.write(FRAME_LENGTH.pack(len(payload)))
    stream.write(payload)
    stream.flush()
    while True:
        header = stream.read(FRAME_LENGTH.size)
        if len(header) != FRAME_LENGTH.size:
            raise ConnectionError(f"{label}: truncated Fastboot header")
        length, = FRAME_LENGTH.unpack(header)
        if not 4 <= length <= 256:
            raise ValueError(f"{label}: invalid Fastboot response size {length}")
        response = stream.read(length)
        if len(response) != length:
            raise ConnectionError(f"{label}: truncated Fastboot response")
        if response.startswith(b"INFO"):
            continue
        if response[:4] != expected:
            raise ValueError(f"{label}: expected {expected!r}, got {response!r}")
        return response[4:].decode("ascii")


def command(stream, request, expected=b"OKAY"):
    return exchange(stream, request.encode("ascii"), request, expected)


def expect_var(stream, name, expected):
    value = command(stream, f"getvar:{name}")
    if value != expected:
        raise ValueError(f"{name}: expected {expected!r}, got {value!r}")


def flash(stream, target, payload, *, reject=False):
    size = f"{len(payload):08x}"
    accepted = command(stream, f"download:{size}", b"DATA")
    if accepted != size:
        raise ValueError(f"{target}: expected DATA{size}, got DATA{accepted}")
    exchange(stream, payload, f"download for {target}")
    command(stream, f"flash:{target}", b"FAIL" if reject else b"OKAY")


def prepare_esp(path):
    with path.open("xb") as esp:
        esp.truncate(ESP_BYTES)
    run_mtools(["mformat", "-F", "-c", "8", "-v", "Q8BESP", "-N", "51384245", "-i", str(path), "::"])
    with path.open("r+b") as esp:
        health.check_esp(esp, ESP_BYTES)
        # The FATs and root fit inside the first chunk. Mark free space at
        # every chunk boundary so a skipped or misplaced zero run is visible.
        for index in range(CHUNKS):
            esp.seek((index + 1) * CHUNK - BLOCK)
            esp.write(bytes([index + 1]) * BLOCK)
        esp.seek(0)
        return [sha256(esp.read(CHUNK)).digest() for _ in range(CHUNKS)]


def prepare_disk(path, layout):
    if layout.efi_blocks * BLOCK != ESP_BYTES:
        raise ValueError("Expected a 512 MiB EFI partition")
    witnesses = {
        layout.system_first: b"S" * BLOCK,
        layout.system_first + layout.root_blocks - 1: b"s" * BLOCK,
        layout.store_first - 2: b"G" * BLOCK,
        layout.store_first: b"D" * BLOCK,
        layout.log_first - 1: b"d" * BLOCK,
        layout.log_first: b"L" * BLOCK,
        layout.log_first + layout.log_blocks - 1: b"l" * BLOCK,
    }
    with path.open("xb") as disk:
        health.size_sparse_disk(disk, layout.sector_count * layout.sector_size)
        for block, marker in witnesses.items():
            disk.seek(block * BLOCK)
            disk.write(marker)
        disk.seek((layout.store_first - 1) * BLOCK)
        disk.write(TRANSACTION)
    return witnesses


def check_disk(disk, layout, witnesses, digests, *, published):
    capacity = layout.sector_count * layout.sector_size
    if os.fstat(disk.fileno()).st_size != capacity:
        raise ValueError("NVMe capacity changed")
    primary, backup = layout.gpt()
    disk.seek(0)
    main = disk.read(len(primary))
    disk.seek(capacity - len(backup))
    mirror = disk.read(len(backup))
    disk.seek(ALIGN * BLOCK)
    if published:
        layout.validate_gpt(main, mirror)
        for index, digest in enumerate(digests):
            if sha256(disk.read(CHUNK)).digest() != digest:
                raise ValueError(f"NVMe ESP readback mismatch at chunk {index:02d}")
    elif any(main) or any(mirror) or any(disk.read(BLOCK)):
        raise ValueError("GPT or FAT32 boot sector published before the final ESP chunk")
    disk.seek((layout.store_first - 1) * BLOCK)
    if disk.read(BLOCK) != (bytes(BLOCK) if published else TRANSACTION):
        raise ValueError(f"Incorrect Recovery transaction page with published={published}")
    for block, marker in witnesses.items():
        disk.seek(block * BLOCK)
        if disk.read(BLOCK) != marker:
            raise ValueError(f"Protected witness changed at 4 KiB block {block}")


def install(stream, esp, disk, layout, witnesses, digests):
    stream.write(b"FB01")
    stream.flush()
    if stream.read(4) != b"FB01":
        raise ConnectionError("Missing Fastboot TCP v1 greeting")
    expect_var(stream, "Q8B-mode", "ram")
    expect_var(stream, "max-download-size", f"0x{CHUNK:08x}")
    expect_var(stream, "Q8B-state", "idle")
    command(stream, "oem select ufs", b"FAIL")
    expect_var(stream, "Q8B-state", "idle")
    command(stream, "oem select nvme")
    expect_var(stream, "Q8B-state", "selected")
    expect_var(stream, "Q8B-storage", "nvme")
    expect_var(stream, "Q8B-sector", str(layout.sector_size))
    expect_var(stream, "Q8B-sectors", str(layout.sector_count))
    fingerprint = command(stream, "getvar:Q8B-disk")
    if not re.fullmatch(r"[0-9a-fA-F]{64}", fingerprint) or not int(fingerprint, 16):
        raise ValueError("Invalid NVMe disk fingerprint")

    plan = b"Q8BRAM01" + bytes.fromhex(fingerprint) + b"".join(digests)
    wrong_disk = bytearray(plan)
    wrong_disk[8] ^= 1
    flash(stream, "q8b-plan", wrong_disk, reject=True)
    expect_var(stream, "Q8B-state", "selected")
    flash(stream, "q8b-plan", plan)
    expect_var(stream, "Q8B-state", "receiving")

    # Use a valid digest for the wrong index, then change one byte outside
    # the BPB at the correct index. Neither failure may advance the writer.
    esp.seek(CHUNK)
    flash(stream, "q8b-esp-01", esp.read(CHUNK), reject=True)
    esp.seek(0)
    damaged = bytearray(esp.read(CHUNK))
    damaged[-1] ^= 1
    flash(stream, "q8b-esp-00", damaged, reject=True)
    expect_var(stream, "Q8B-state", "receiving")
    check_disk(disk, layout, witnesses, digests, published=False)
    disk.seek(ALIGN * BLOCK)
    if disk.read(2 * CHUNK) != bytes(2 * CHUNK):
        raise ValueError("Rejected ESP chunks reached the NVMe disk")

    esp.seek(0)
    for index in range(CHUNKS):
        if index == CHUNKS - 1:
            expect_var(stream, "Q8B-state", "receiving")
            check_disk(disk, layout, witnesses, digests, published=False)
        flash(stream, f"q8b-esp-{index:02d}", esp.read(CHUNK))
        if (index + 1) % 8 == 0:
            print(f"[qemu-ram-fastboot] ESP {index + 1}/{CHUNKS}", flush=True)
    expect_var(stream, "Q8B-state", "published")
    command(stream, "reboot")


def boot(work, efi, layout, witnesses, digests):
    bios = str(Path(health.detect_edk2()).resolve(strict=True)).replace(",", ",,")
    for name in ("vars.fd", "shell.img"):
        with (work / name).open("xb") as image:
            image.truncate(64 << 20)
    shell = str(work / "shell.img")
    startup = ["@echo -off", "fs0:", "connect -r", "ifconfig -l eth0",
               APPLICATION, "echo RAM_FASTBOOT_RETURNED", "reset -s", ""]
    run_mtools(["mformat", "-i", shell, "::"])
    run_mtools(["mcopy", "-i", shell, str(efi), f"::/{APPLICATION}"])
    run_mtools(["mcopy", "-i", shell, "-", "::/startup.nsh"], "\r\n".join(startup).encode("ascii"))
    with socket.socket() as reservation:
        reservation.bind((LOOPBACK, 0))
        port = reservation.getsockname()[1]
    # Match the TCP4 installer fixture. HVF can leave the virtual NIC's
    # high PCI BAR unmapped in AAVMF before the Shell starts.
    argv = ["qemu-system-aarch64", "-M", "virt", "-cpu", "max", "-m", "1536",
            "-nodefaults", "-nographic", "-monitor", "none", "-serial", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={bios}",
            "-drive", "if=pflash,format=raw,file=vars.fd",
            "-netdev", f"user,id=net,restrict=on,hostfwd=tcp:{LOOPBACK}:{port}-:5554",
            "-device", "virtio-net-pci,netdev=net,romfile=",
            "-drive", "format=raw,if=none,id=boot,readonly=on,file=shell.img",
            "-device", "virtio-blk-pci,drive=boot,bootindex=1",
            "-drive", "format=raw,if=none,id=ssd,file=nvme.img",
            "-device", "nvme,drive=ssd,serial=Q8BTEST,logical_block_size=512,physical_block_size=512,bootindex=2"]
    log = work / "qemu.log"
    with log.open("wb") as output, subprocess.Popen(
            argv, cwd=work, stdin=subprocess.DEVNULL, stdout=output, stderr=subprocess.STDOUT) as vm:
        try:
            deadline = time.monotonic() + 60
            while b"Q8B RAM Fastboot listening" not in log.read_bytes():
                if vm.poll() is not None:
                    raise RuntimeError("QEMU exited before RAM Fastboot was ready")
                if time.monotonic() >= deadline:
                    raise TimeoutError("RAM Fastboot did not start listening")
                time.sleep(0.1)
            with socket.create_connection((LOOPBACK, port), timeout=180) as client:
                client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                with client.makefile("rwb") as stream, (work / "esp.img").open("rb") as esp, \
                        (work / "nvme.img").open("rb", buffering=0) as disk:
                    install(stream, esp, disk, layout, witnesses, digests)
            if vm.wait(timeout=30) or b"RAM_FASTBOOT_RETURNED" in log.read_bytes():
                raise RuntimeError("Expected the EFI application to reboot QEMU")
        except BaseException:
            print(log.read_bytes()[-2000:].decode(errors="replace"), file=sys.stderr)
            raise
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()


def main():
    if len(sys.argv) != 2:
        raise SystemExit(f"Usage: {Path(__file__).name} {APPLICATION}")
    efi = Path(sys.argv[1]).resolve(strict=True)
    # Leave a fractional MiB so the backup GPT must use the physical last LBA.
    layout = NvmeLayout(512, 17_346 * (1048576 // 512) + 13)
    start = time.monotonic()
    with tempfile.TemporaryDirectory(prefix="qcom-macos-ram-fastboot-") as folder:
        work = Path(folder)
        digests = prepare_esp(work / "esp.img")
        witnesses = prepare_disk(work / "nvme.img", layout)
        boot(work, efi, layout, witnesses, digests)
        with (work / "nvme.img").open("rb") as disk:
            check_disk(disk, layout, witnesses, digests, published=True)
    print("[qemu-ram-fastboot] PASS disk, order and digest rejection, 512 MiB ESP, "
          f"both GPTs, cleared transaction and intact System/Data/log ({time.monotonic() - start:.1f}s)")


if __name__ == "__main__":
    main()
