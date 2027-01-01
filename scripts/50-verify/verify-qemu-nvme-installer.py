#!/usr/bin/env python3
"""Exercise the EFI TCP4 installer using only temporary QEMU disks and loopback."""
import hashlib
import os
from pathlib import Path
import re
import runpy
import select
import socket
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE.parent / "lib"), str(HERE)]
import apfs_partition
from mk_esp_image import sha256_file
from nvme_install import _revision
from nvme_layout import NvmeLayout
import nvme_stream
import nvme_tcp
from test_apfs_partition import template_digest
from test_ufs_sparse_installer import apfs_image
from ufs_layout import ALIGN, BLOCK

LOCAL = "10.0.2.15"
HOST = "10.0.2.2"


def corrupt_first_chunk(client, plan):
    """Reach the very first D request, then send a complete but inconsistent payload."""
    nvme_tcp._message(client, 1, b"H")
    expected = nvme_stream.HEADER.unpack_from(plan.manifest)[-1] + hashlib.sha256(plan.manifest).digest()
    if nvme_tcp._receive(client, 64) != expected:
        raise ValueError("Corruption test did not reach the selected device")
    client.sendall(nvme_tcp.LENGTH.pack(len(plan.manifest)) + plan.manifest)
    nvme_tcp._message(client, 0, b"D")
    data = bytearray(plan.payload(0))
    data[0] ^= 1
    client.sendall(data)
    try:
        if client.recv(1):
            raise ValueError("Board acknowledged a damaged record")
    except ConnectionResetError:
        pass
    return {}


def boot(work, efi, bios, layout, *, plan=None, corrupt=False, pending=False):
    with socket.socket() as temp:
        temp.bind(("127.0.0.1", 0))
        port = temp.getsockname()[1]
    mode = "probe"
    command = "Q8BNvmeInstall.efi"
    if plan:
        mode = "update" if nvme_stream.HEADER.unpack_from(plan.manifest)[1] == 2 else "install"
        command += f" {mode} {LOCAL} {HOST} {hashlib.sha256(plan.manifest).hexdigest()}"
    size = layout.sector_size
    print(f"[qemu-nvme-installer] {size} B {mode} corrupt={corrupt} pending={pending}", flush=True)
    startup = ["@echo -off", "fs0:", "connect -r",
               f"ifconfig -s eth0 static {LOCAL} 255.255.255.0 {HOST}", "ifconfig -l eth0",
               command, "reset -s", ""]
    for name in ("vars.fd", "shell.img"):
        with (work / name).open("wb") as target:
            target.truncate(64 << 20)
    subprocess.run(["mformat", "-i", "shell.img", "::"], cwd=work, check=True)
    subprocess.run(["mcopy", "-i", "shell.img", efi, "::/Q8BNvmeInstall.efi"], cwd=work, check=True)
    subprocess.run(["mcopy", "-i", "shell.img", "-", "::/startup.nsh"], cwd=work,
                   input="\r\n".join(startup).encode(), check=True)
    argv = ["qemu-system-aarch64", "-M", "virt", "-cpu", "max", "-m", "1536", "-nodefaults",
            "-nographic", "-monitor", "none", "-serial", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={bios.replace(',', ',,')}",
            "-drive", "if=pflash,format=raw,file=vars.fd",
            "-netdev", f"user,id=net,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:54572",
            "-device", "virtio-net-pci,netdev=net,romfile=",
            "-drive", "format=raw,if=none,id=boot,file=shell.img",
            "-device", "virtio-blk-pci,drive=boot,bootindex=1",
            "-drive", "format=raw,if=none,id=ssd,file=nvme.img",
            "-device", f"nvme,drive=ssd,serial=Q8BTEST,logical_block_size={size},physical_block_size={size}"]
    log = bytearray()
    report = None
    deadline = time.monotonic() + 90
    with subprocess.Popen(argv, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as proc:
        try:
            while proc.poll() is None:
                if time.monotonic() > deadline:
                    raise TimeoutError("QEMU did not finish the EFI job")
                if not select.select([proc.stdout], [], [], 0.5)[0]:
                    continue
                chunk = os.read(proc.stdout.fileno(), 4096)
                if not chunk:
                    break
                log.extend(chunk)
                if plan and report is None and b"Q8B listening" in log:
                    if pending:
                        raise ValueError("Wired writer accepted a pending Recovery transaction")
                    with socket.create_connection(("127.0.0.1", port), timeout=180) as client:
                        if corrupt:
                            report = corrupt_first_chunk(client, plan)
                        else:
                            report = nvme_tcp.transmit(client, plan, lambda s: print(s, flush=True))
                        deadline = time.monotonic() + 30
            if proc.wait(timeout=10):
                raise RuntimeError("QEMU exited with an error")
            log.extend(proc.stdout.read())
        except BaseException:
            print(log[-900:].decode(errors="replace"), file=sys.stderr)
            raise
        finally:
            if proc.poll() is None:
                proc.terminate()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    proc.kill()
    text = re.sub(r"\x1b\[[0-9;?=]*[a-zA-Z]", "", log.decode(errors="replace"))
    compact = text.replace("\r", "").replace("\n", "")
    match = re.search(r"--disk ((?:512|4096):[0-9]+:[a-f0-9]{64})", compact)
    expected = (1 << 63) + 2 if corrupt else 0  # EFI_INVALID_PARAMETER or EFI_SUCCESS
    if pending:
        expected = (1 << 63) + 6  # EFI_NOT_READY before opening TCP4
        if "Recovery pending" not in text or "Q8B listening" in text:
            raise ValueError("Missing Recovery conflict diagnostic")
        report = {}
    if not match or re.findall(r"Q8B result (\d+)", text) != [str(expected)] or (plan and report is None):
        raise RuntimeError(f"Missing EFI acknowledgement: {text[-1500:]}")
    actual, identity = nvme_tcp.target(LOCAL, match[1])
    if actual != layout:
        raise ValueError("Different QEMU namespace")
    return identity, report


def fixture(work, layout, identity, update):
    system = work / "system.img"
    esp = work / "esp.img"
    data = work / "data.simg"
    if not update:
        with system.open("wb") as output:
            output.write(b"S" * BLOCK)
            output.truncate(layout.root_blocks * BLOCK)
        data.write_bytes(apfs_image(layout.data_pages))
    with esp.open("wb") as output:
        output.write((b"B" if update else b"A") * BLOCK)
        output.truncate(layout.efi_blocks * BLOCK)
    revisions = {path: _revision(path) for path in (system, esp)}
    with patch.object(nvme_stream, "IMAGE_SHA256", sha256_file(system)), \
            patch.object(apfs_partition, "TEMPLATE_DIGEST", template_digest()):
        return nvme_stream.build_plan(layout, identity, system, esp, None if update else data,
                                      update=update, verified_inputs=revisions)


def verify(work, efi, size):
    # Full-sized system and EFI, small test APFS and a fractional MiB after the layout.
    layout = NvmeLayout(size, 17_346 * (1048576 // size) + 13)
    detect = runpy.run_path(str(HERE / "verify-qemu-boot-health.py"))["detect_edk2"]
    bios = str(Path(detect()).resolve(strict=True))
    image = work / "nvme.img"
    with image.open("wb") as disk:
        disk.truncate(layout.sector_count * size)
    identity, _ = boot(work, efi, bios, layout)
    plan = fixture(work, layout, identity, False)
    boot(work, efi, bios, layout, plan=plan, corrupt=True)
    system = layout.system_first * BLOCK
    with image.open("rb") as disk:
        for at in (0, ALIGN * BLOCK, system, layout.store_first * BLOCK, image.stat().st_size - BLOCK):
            if os.pread(disk.fileno(), BLOCK, at) != bytes(BLOCK):
                raise ValueError("Unexpected writes after corrupt payload")
    _, first = boot(work, efi, bios, layout, plan=plan)
    if first["written"] <= nvme_stream.CHUNK:
        raise ValueError("Missing installation writes")
    primary, backup = layout.gpt()
    with image.open("rb") as disk:
        layout.validate_gpt(disk.read(len(primary)), os.pread(disk.fileno(), len(backup),
                                                            image.stat().st_size - len(backup)))
        data = os.pread(disk.fileno(), layout.data_bytes, layout.store_first * BLOCK)
        apfs_partition.validate_superblock(data[:BLOCK], layout.data_pages)
        sparse = work / "data.simg"
        with patch.object(apfs_partition, "TEMPLATE_DIGEST", template_digest()), sparse.open("rb") as source:
            for start, blocks, offset in apfs_partition.validate_image(sparse, layout.data_pages):
                source.seek(offset)
                if data[start * BLOCK:(start + blocks) * BLOCK] != source.read(blocks * BLOCK):
                    raise ValueError(f"APFS extent mismatch at block {start}")
        if (os.pread(disk.fileno(), BLOCK, system) != b"S" * BLOCK or
                os.pread(disk.fileno(), BLOCK, ALIGN * BLOCK) != b"A" * BLOCK):
            raise ValueError("System or EFI readback mismatch")
    installed, _ = boot(work, efi, bios, layout)
    if installed == identity:
        raise ValueError("Probe did not notice the partition change")
    update = fixture(work, layout, installed, True)
    offset = (layout.store_first - 1) * BLOCK
    pending = b"Q8BREC01".ljust(BLOCK, b"\0")
    with image.open("r+b", buffering=0) as disk:
        disk.seek(offset)
        disk.write(pending)
        boot(work, efi, bios, layout, plan=update, pending=True)
        if os.pread(disk.fileno(), BLOCK, offset) != pending or os.pread(disk.fileno(), BLOCK, ALIGN * BLOCK) != b"A" * BLOCK:
            raise ValueError("Wired update touched a pending installation")
        disk.seek(offset)
        disk.write(bytes(BLOCK))
    _, last = boot(work, efi, bios, layout, plan=update)
    with image.open("rb") as disk:
        if (last["written"] != nvme_stream.CHUNK or
                os.pread(disk.fileno(), BLOCK, ALIGN * BLOCK) != b"B" * BLOCK or
                os.pread(disk.fileno(), layout.data_bytes, layout.store_first * BLOCK) != data):
            raise ValueError("Unexpected installation update or Data change")
    print("[qemu-nvme-installer] PASS transport, corruption rejection, install, EFI update and Data retention")


if __name__ == "__main__":
    for sector in (512, 4096):
        with tempfile.TemporaryDirectory(prefix="q8b-nvme-tcp-") as folder:
            verify(Path(folder), Path(sys.argv[1]).resolve(), sector)
