#!/usr/bin/env python3
"""Exercise legacy J3 and unified UFS/J3 EFI installs on temporary QEMU disks."""
from functools import partial
import hashlib
import importlib
import os
from pathlib import Path
import re
import select
import socket
from struct import Struct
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
import storage_plan
import storage_tcp
import recovery_usb
from recovery_content import SystemReader
from recovery_fat import write_image
from recovery_media import BOOT_BYTES, CHUNK, LOADER, SYSTEM_BYTES
from release_names import INSTALLER_EFI
from storage_geometry import ufs_layout_from_probe
from test_apfs_partition import template_digest
from test_ufs_sparse_installer import apfs_image, superblock
from legacy_ufs import FULL
from ufs_layout import ALIGN, BLOCK, EARLY_LOG, LAYOUT_VERSION

health = importlib.import_module("verify-qemu-boot-health")
provision = importlib.import_module("verify-qemu-provision")
reset = importlib.import_module("verify-qemu-reset")

LOCAL = "10.0.2.15"
HOST = "10.0.2.2"
STORAGE_HEADER = Struct("<8sIIIIQII32s")
MEDIUM = {"ufs": 1, "nvme": 2}
MODE = {"install": 1, "update": 2, "repair": 3, "reset": 4}
EFI_INVALID_PARAMETER = (1 << 63) + 2
EFI_NOT_READY = (1 << 63) + 6
EFI_DEVICE_ERROR = (1 << 63) + 7
STATUS = {None: 0, "pending": EFI_NOT_READY, "payload": EFI_INVALID_PARAMETER,
          "dirty": EFI_NOT_READY, "mode": EFI_INVALID_PARAMETER,
          "fingerprint": EFI_INVALID_PARAMETER, "medium": EFI_INVALID_PARAMETER,
          "nxsb": EFI_INVALID_PARAMETER, "system": EFI_DEVICE_ERROR}
SYSTEM_WRITES = len(reset.HEAD) + len(reset.TAIL)
ESP_START = ALIGN * BLOCK
PENDING = b"Q8BREC01".ljust(BLOCK, b"\0")
# The fixture stops at the Loader's FAT handoff. Model the embedded index and
# the board's later NXSB publication without launching a second EFI application.
CABLE_APP = b"Q8BCableIndexV01" + reset.SYSTEM_INDEX


def rejected_transfer(client, plan, manifest, fault):
    """Send the locally approved bytes even when the manifest names a different target."""
    storage_tcp._message(client, 1, b"H")
    if storage_tcp._receive(client, 64) != plan.fingerprint + hashlib.sha256(manifest).digest():
        raise ValueError("Rejection test did not reach the selected device and job")
    client.sendall(storage_tcp.LENGTH.pack(len(manifest)) + manifest)
    if fault == "payload":
        storage_tcp._message(client, 0, b"D")
        data = bytearray(plan.payload(0))
        data[0] ^= 1
        client.sendall(data)
    elif fault == "system":
        # Both GPTs must match before the damaged first System chunk is checked.
        for index in range(2):
            storage_tcp._message(client, index, b"S")
    try:
        if client.recv(1):
            raise ValueError(f"Board continued after {fault} mismatch")
    except ConnectionResetError:
        pass
    return {}


def wire_manifest(plan, fault):
    if fault not in ("fingerprint", "medium"):
        return plan.manifest
    fields = list(STORAGE_HEADER.unpack_from(plan.manifest))
    if fault == "fingerprint":
        fields[-1] = bytes([plan.fingerprint[0] ^ 1]) + plan.fingerprint[1:]
    else:
        fields[6] = MEDIUM["nvme" if plan.storage == "ufs" else "ufs"]
    return STORAGE_HEADER.pack(*fields) + plan.manifest[STORAGE_HEADER.size:]


class CommitObserver:
    """Count guest writes at R, before the host releases staged EFI and GPT."""

    def __init__(self, work, client, plan, layout):
        self.work = work
        self.client = client
        self.recv = client.recv
        self.digest = hashlib.sha256(plan.manifest).digest()
        self.staged = False
        self.install = plan.action == "install"
        self.transaction = (layout.store_first - 1) * BLOCK

    def sendall(self, payload):
        if payload == self.digest:
            reset.check_io(self.work, {"ssd": SYSTEM_WRITES + BLOCK if self.install else 0})
            if self.install:
                # The transaction must be clear while both GPTs and EFI are still unpublished.
                image = self.work / "nvme.img"
                for offset in (self.transaction, ESP_START, 0, image.stat().st_size - BLOCK):
                    provision.readback(image, offset, bytes(BLOCK))
            self.staged = True
        self.client.sendall(payload)


def boot(work, efi, bios, layout, *, storage=None, plan=None, fault=None):
    with socket.socket() as temp:
        temp.bind(("127.0.0.1", 0))
        port = temp.getsockname()[1]
    mode = "probe"
    application = INSTALLER_EFI if storage else "Q8BNvmeInstall.efi"
    command = f"{application} {storage}" if storage else application
    if plan:
        # Approve the actual reset manifest under an ordinary update command.
        mode = "update" if fault == "mode" else plan.action
        manifest = wire_manifest(plan, fault)
        command += f" {mode} {LOCAL} {HOST} {hashlib.sha256(manifest).hexdigest()}"
    size = layout.sector_size
    print(f"[qemu-nvme-installer] {storage or 'legacy J3'} {size} B {mode} fault={fault}", flush=True)
    # Leave the Shell idle until QMP has accounted for every guest write.
    startup = ["@echo -off", "fs0:", "connect -r",
               f"ifconfig -s eth0 static {LOCAL} 255.255.255.0 {HOST}", "ifconfig -l eth0",
               command, ""]
    for name in ("vars.fd", "shell.img"):
        with (work / name).open("wb") as target:
            target.truncate(64 << 20)
    subprocess.run(["mformat", "-i", "shell.img", "::"], cwd=work, check=True)
    subprocess.run(["mcopy", "-i", "shell.img", efi, f"::/{application}"], cwd=work, check=True)
    subprocess.run(["mcopy", "-i", "shell.img", "-", "::/startup.nsh"], cwd=work,
                   input="\r\n".join(startup).encode(), check=True)
    machine = "virt,accel=hvf:tcg,highmem-mmio=off" if sys.platform == "darwin" else "virt"
    argv = ["qemu-system-aarch64", "-M", machine, "-cpu", "max", "-m", "1536", "-nodefaults",
            "-nographic", "-monitor", "none", "-serial", "stdio", "-no-reboot",
            "-qmp", "unix:monitor.sock,server=on,wait=off",
            "-drive", f"if=pflash,format=raw,readonly=on,file={bios.replace(',', ',,')}",
            "-drive", "if=pflash,format=raw,file=vars.fd",
            "-netdev", f"user,id=net,restrict=on,hostfwd=tcp:127.0.0.1:{port}-:54572",
            # AAVMF needs EFI_RNG_PROTOCOL to start TCP4 when HVF lacks a guest TRNG.
            "-device", "virtio-rng-pci", "-device", "virtio-net-pci,netdev=net,romfile=",
            "-drive", "format=raw,if=none,id=boot,readonly=on,file=shell.img",
            "-device", "virtio-blk-pci,drive=boot,bootindex=1",
            "-drive", "format=raw,if=none,id=ssd,file=nvme.img",
            "-device", f"nvme,drive=ssd,serial=Q8BTEST,logical_block_size={size},physical_block_size={size}"]
    log = bytearray()
    report = None
    deadline = time.monotonic() + 90
    with subprocess.Popen(argv, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as proc:
        try:
            while True:
                if time.monotonic() > deadline:
                    raise TimeoutError("QEMU did not finish the EFI job")
                if not select.select([proc.stdout], [], [], 0.5)[0]:
                    continue
                chunk = os.read(proc.stdout.fileno(), 4096)
                if not chunk:
                    raise RuntimeError("QEMU exited before the EFI result")
                log.extend(chunk)
                if plan and report is None and b"Q8B listening" in log:
                    if fault in ("pending", "dirty"):
                        raise ValueError("Wired writer accepted a conflicting Recovery transaction")
                    with socket.create_connection(("127.0.0.1", port), timeout=180) as client:
                        client.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                        if fault:
                            report = rejected_transfer(client, plan, manifest, fault)
                        else:
                            stream = CommitObserver(work, client, plan, layout) if storage else client
                            report = storage_tcp.transmit(stream, plan, lambda s: print(s, flush=True))
                            if storage and not stream.staged:
                                raise ValueError("Missing V2 commit confirmation")
                        deadline = time.monotonic() + 30
                if re.search(rb"Q8B result \d+[\r\n]", log):
                    written = (report or {}).get("written", 0)
                    reset.check_io(work, {"boot": 0, "ssd": written})
                    break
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
    selector = f"--storage {storage} " if storage else ""
    match = re.search(selector + r"--disk ((?:512|4096):[0-9]+:[a-fA-F0-9]{64})", compact)
    expected = STATUS[fault]
    if fault in ("pending", "dirty"):
        diagnostic = "Recovery pending" if fault == "pending" else "empty Recovery transaction page"
        if diagnostic not in text or "Q8B listening" in text:
            raise ValueError("Missing Recovery conflict diagnostic")
        report = {}
    if not match or re.findall(r"Q8B result (\d+)", text) != [str(expected)] or (plan and report is None):
        raise RuntimeError(f"Missing EFI acknowledgement: {text[-1500:]}")
    if storage:
        actual, identity = storage_tcp.storage_target(storage, LOCAL, match[1], peer_ip=HOST)
    else:
        actual, identity = storage_tcp.target(LOCAL, match[1])
    if actual != layout or (plan and identity != plan.fingerprint):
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
    with patch.object(storage_plan, "IMAGE_SHA256", sha256_file(system)), \
            patch.object(apfs_partition, "TEMPLATE_DIGEST", template_digest()):
        return storage_plan.build_plan(layout, identity, system, esp, None if update else data,
                                      update=update, verified_inputs=revisions)


def verify(work, efi, bios, size):
    # Full-sized system and EFI, small test APFS and a fractional MiB after the layout.
    layout = NvmeLayout(size, 17_346 * (1048576 // size) + 13)
    image = work / "nvme.img"
    with image.open("wb") as disk:
        disk.truncate(layout.sector_count * size)
    identity, _ = boot(work, efi, bios, layout)
    plan = fixture(work, layout, identity, False)
    boot(work, efi, bios, layout, plan=plan, fault="payload")
    system = layout.system_first * BLOCK
    with image.open("rb") as disk:
        for at in (0, ALIGN * BLOCK, system, layout.store_first * BLOCK, image.stat().st_size - BLOCK):
            if os.pread(disk.fileno(), BLOCK, at) != bytes(BLOCK):
                raise ValueError("Unexpected writes after corrupt payload")
    _, first = boot(work, efi, bios, layout, plan=plan)
    if first["written"] <= storage_plan.CHUNK:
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
    with image.open("r+b", buffering=0) as disk:
        disk.seek(offset)
        disk.write(PENDING)
        boot(work, efi, bios, layout, plan=update, fault="pending")
        if (os.pread(disk.fileno(), BLOCK, offset) != PENDING or
                os.pread(disk.fileno(), BLOCK, ESP_START) != b"A" * BLOCK):
            raise ValueError("Wired update touched a pending installation")
        disk.seek(offset)
        disk.write(bytes(BLOCK))
    _, last = boot(work, efi, bios, layout, plan=update)
    with image.open("rb") as disk:
        if (last["written"] != storage_plan.CHUNK or
                os.pread(disk.fileno(), BLOCK, ALIGN * BLOCK) != b"B" * BLOCK or
                os.pread(disk.fileno(), layout.data_bytes, layout.store_first * BLOCK) != data):
            raise ValueError("Unexpected installation update or Data change")
    print("[qemu-nvme-installer] PASS transport, corruption rejection, install, EFI update and Data retention")


def storage_esp(path, *, install):
    """Extract the occupied prefix of a real FAT32 volume into a sparse ESP."""
    loader = b"Q8B test loader"
    files = {LOADER: loader, "EFI/Q8B/Q8BSTART.EFI": loader}
    if install:
        files["EFI/Q8B/CABLE.EFI"] = CABLE_APP
        files["EFI/Q8B/CABLE.RDY"] = reset.SYSTEM_INDEX
    image = path.with_name("fat.img")
    info = write_image(image, files)
    start = info["esp_offset"]
    end = max(info["offsets"][name] + len(data) for name, data in files.items())
    if info["esp_bytes"] != BOOT_BYTES or end > start + CHUNK:
        raise ValueError("Expected a single occupied EFI chunk")
    with image.open("rb") as source, path.open("x+b") as esp:
        source.seek(start)
        esp.write(source.read(end - start))
        esp.truncate(BOOT_BYTES)
        health.check_esp(esp, BOOT_BYTES)


def make_test_plan(layout, identity, action, esp, system=None):
    plan = storage_plan.build_storage_plan(layout, identity, action=action, esp=esp,
                                          system=system, digests=reset.SYSTEM_INDEX)
    install = action == "install"
    commit = len(reset.SYSTEM_INDEX) // 32 + (1 if install else 2)
    count = commit + BOOT_BYTES // CHUNK + (2 if install else 0)
    storage = layout.medium.lower()
    header = (b"Q8BINS02", MODE[action], count, commit, layout.sector_size, layout.sector_count,
              MEDIUM[storage], LAYOUT_VERSION, identity)
    if (STORAGE_HEADER.unpack_from(plan.manifest) != header or len(plan.manifest) != STORAGE_HEADER.size + 48 * count
            or plan.commit != commit or len(plan.records) != count
            or (plan.action, plan.storage, plan.fingerprint) != (action, storage, identity)):
        raise ValueError(f"Invalid {storage} {action} plan")
    return plan


def check_storage_disk(image, layout, plan, report, esp, data, witnesses):
    install = plan.action == "install"
    handoff = plan.action in ("install", "reset")
    primary, backup = layout.gpt()
    gpt_bytes = len(primary) + len(backup)
    sent = CHUNK + (SYSTEM_WRITES + gpt_bytes if install else 0)
    written = sent + (BLOCK if install else 0)
    total = SYSTEM_BYTES + BOOT_BYTES + gpt_bytes + (BLOCK if install else 0)
    if (report["records"], report["sent"], report["written"], report["matched"]) != (
            len(plan.records), sent, written, total - written):
        raise ValueError(f"Unexpected {plan.action} byte counts: {report}")

    with image.open("rb") as disk, esp.open("rb") as source:
        fd = disk.fileno()
        layout.validate_gpt(disk.read(len(primary)), os.pread(fd, len(backup), image.stat().st_size - len(backup)))
        if os.pread(fd, CHUNK, ESP_START) != source.read(CHUNK):
            raise ValueError(f"Wrong EFI contents after {plan.action}")
        cable = {name for name in health.qcom_macos_files(disk) if name.startswith("CABLE.")}
        if cable != ({"CABLE.EFI", "CABLE.RDY"} if handoff else set()):
            raise ValueError(f"Unexpected Loader handoff files after {plan.action}: {cable}")
        if handoff and (health.read_file(disk, "CABLE.EFI") != CABLE_APP
                        or health.read_file(disk, "CABLE.RDY") != reset.SYSTEM_INDEX):
            raise ValueError("Board provisioner or ready System index differs from the installation")
        actual = os.pread(fd, layout.data_bytes, layout.store_first * BLOCK)
        if not install:
            apfs_partition.validate_superblock(actual[:BLOCK], layout.data_pages)
        if actual != data:
            raise ValueError(f"{plan.action} modified Data")
    system = layout.system_first * BLOCK
    provision.readback(image, system, reset.HEAD)
    provision.readback(image, system + SYSTEM_BYTES - len(reset.TAIL), reset.TAIL)
    provision.readback(image, (layout.store_first - 1) * BLOCK, bytes(BLOCK))
    for block, marker in witnesses.items():
        provision.readback(image, block * BLOCK, marker)


def verify_storage(work, efi, bios, storage, reader):
    # Two MiB of Data allow byte-exact comparison. Keep the native GPT tail unaligned.
    blocks = FULL.store_first + 2 * ALIGN + FULL.log_blocks + ALIGN
    if storage == "ufs":
        layout = ufs_layout_from_probe(mem_type=storage, lun=0, block_size=BLOCK, total_blocks=blocks + 13)
    else:
        layout = NvmeLayout(512, blocks * (BLOCK // 512) + 13)
    image = work / "nvme.img"
    data_start = layout.store_first * BLOCK
    witnesses = {EARLY_LOG: b"E" * BLOCK, layout.store_first - 2: b"G" * BLOCK, layout.log_first: b"L" * BLOCK}
    with image.open("w+b") as disk:
        health.size_sparse_disk(disk, layout.sector_count * layout.sector_size)
        for block, marker in witnesses.items():
            disk.seek(block * BLOCK)
            disk.write(marker)
        disk.seek(data_start - BLOCK)
        disk.write(PENDING)  # Only an approved V2 installation may retire this job.
        disk.write(b"D" * BLOCK)  # Old contents, deliberately no APFS superblock.
        disk.seek(layout.log_first * BLOCK - BLOCK)
        disk.write(b"T" * BLOCK)
        disk.seek(data_start)
        old_data = disk.read(layout.data_bytes)

    run = partial(boot, work, efi, bios, layout, storage=storage)
    identity, _ = run()
    cable = work / "cable.img"
    formal = work / "formal.img"
    install = make_test_plan(layout, identity, "install", cable, reader)
    for fault in ("fingerprint", "medium"):
        run(plan=install, fault=fault)
        provision.readback(image, data_start - BLOCK, PENDING)
    _, report = run(plan=install)
    check_storage_disk(image, layout, install, report, cable, old_data, witnesses)

    installed, _ = run()
    if installed == identity:
        raise ValueError("V2 probe did not bind the newly published GPTs")
    update = make_test_plan(layout, installed, "update", formal)
    run(plan=update, fault="nxsb")

    # Model the board publishing NXSB, retiring CABLE.RDY and starting user writes.
    with image.open("r+b") as disk:
        disk.seek(data_start)
        disk.write(superblock(layout.data_pages, xid=81))
        disk.flush()
        health.fat(disk, "mdel", health.Q8B + "CABLE.RDY")
        disk.write(b"U" * BLOCK)
        disk.seek(data_start + layout.data_bytes // 2)
        disk.write(b"M" * BLOCK)
        disk.seek(data_start)
        live_data = disk.read(layout.data_bytes)
    repair = make_test_plan(layout, installed, "repair", formal)
    provision.write(image, data_start - BLOCK, PENDING)
    for plan in (update, repair):
        run(plan=plan, fault="pending")
        provision.readback(image, data_start - BLOCK, PENDING)
    provision.write(image, data_start - BLOCK, bytes(BLOCK))
    _, report = run(plan=update)
    check_storage_disk(image, layout, update, report, formal, live_data, witnesses)

    # Damage the FAT boot sector. Repair is allowed only against this System version.
    provision.write(image, ESP_START, b"!" * BLOCK)
    system = layout.system_first * BLOCK
    provision.write(image, system, b"!")
    run(plan=repair, fault="system")
    provision.readback(image, ESP_START, b"!" * BLOCK)
    provision.write(image, system, reset.HEAD[:1])
    _, report = run(plan=repair)
    check_storage_disk(image, layout, repair, report, formal, live_data, witnesses)

    factory = make_test_plan(layout, installed, "reset", cable)
    run(plan=factory, fault="mode")
    provision.write(image, data_start - BLOCK, bytes(BLOCK - 1) + b"!")
    run(plan=factory, fault="dirty")
    provision.write(image, data_start - BLOCK, bytes(BLOCK))
    _, report = run(plan=factory)
    check_storage_disk(image, layout, factory, report, cable, live_data, witnesses)
    print(f"[qemu-nvme-installer] PASS V2 {storage} target rejection, board handoff, "
          "update, same-version EFI repair and deferred factory reset", flush=True)


def main(efi):
    bios = str(Path(health.detect_edk2()).resolve(strict=True))
    for sector in (512, BLOCK):
        with tempfile.TemporaryDirectory(prefix="qcom-macos-nvme-tcp-") as folder:
            verify(Path(folder), efi, bios, sector)
    with tempfile.TemporaryDirectory(prefix="qcom-macos-storage-") as folder:
        work = Path(folder)
        storage_esp(work / "cable.img", install=True)
        storage_esp(work / "formal.img", install=False)
        system = work / "system.img"
        with system.open("xb") as source:
            source.write(reset.HEAD)
            source.seek(SYSTEM_BYTES - len(reset.TAIL))
            source.write(reset.TAIL)
        reader = SystemReader(system, expected_sha256=sha256_file(system))
        # Pin only this synthetic release. The ordinary planner and reader still
        # validate all requested payloads and bind each plan to the probe.
        with patch.object(storage_plan, "IMAGE_SHA256", reader.sha256), \
                patch.object(recovery_usb, "SYSTEM_INDEX", hashlib.sha256(reset.SYSTEM_INDEX).hexdigest()):
            for storage in ("ufs", "nvme"):
                verify_storage(work, efi, bios, storage, reader)


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve(strict=True))
