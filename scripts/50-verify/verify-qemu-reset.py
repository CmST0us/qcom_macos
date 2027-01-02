#!/usr/bin/env python3
"""Cold-boot the self-contained Data reset application from its own J3 ESP."""
import argparse
from contextlib import contextmanager
from dataclasses import replace
import errno
from hashlib import sha256
import importlib
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
from uuid import UUID

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
provision = importlib.import_module("verify-qemu-provision")
recovery = provision.recovery
health = importlib.import_module("verify-qemu-boot-health")
from nvme_layout import NvmeLayout
from recovery_fat import write_image
from recovery_media import BOOT_BYTES, CHUNK, INDEX_BYTES, LOADER, RUNTIME_ENTRY, RUNTIME_FILES, SYSTEM_BYTES
from test_ufs_sparse_installer import superblock
from ufs_layout import BLOCK, EARLY_LOG

HEAD = b"S" * CHUNK
TAIL = b"T" * provision.TAIL
# Same sparse System as verify-qemu-provision, without building a USB installer.
SYSTEM_INDEX = (sha256(HEAD).digest() + sha256(bytes(CHUNK)).digest() * (INDEX_BYTES // 32 - 2)
                + sha256(TAIL).digest())
INSTALLED = (1, 2, 9, 0)
RETRY = (1, 9, 0)
PENDING = provision.PENDING


def prepare(output):
    with tempfile.TemporaryDirectory(dir=output.parent, prefix="mock-") as folder:
        files = provision.runtime_files(Path(folder))
        parts = [files[name].read_bytes() for name in RUNTIME_FILES]
        table = b"".join(RUNTIME_ENTRY.pack(len(part), sha256(part).digest()) for part in parts)
        payload = SYSTEM_INDEX + table + b"".join(parts)
        with output.open("xb") as stream:
            stream.write(payload)
    print(f"[qemu-reset] {len(payload)} bytes, SHA-256 {sha256(payload).hexdigest()}", flush=True)


def embedded_payload(efi):
    """Read the linked bytes, independent of PE padding and compiler reproducibility."""
    if efi.count(SYSTEM_INDEX) != 1:
        raise ValueError("Expected exactly one mock System index in the reset EFI")
    start = efi.index(SYSTEM_INDEX)
    table = start + INDEX_BYTES
    pos = table + len(RUNTIME_FILES) * RUNTIME_ENTRY.size
    if pos > len(efi):
        raise ValueError("Truncated embedded runtime index")
    for i, name in enumerate(RUNTIME_FILES):
        size, digest = RUNTIME_ENTRY.unpack_from(efi, table + i * RUNTIME_ENTRY.size)
        if not size or pos + size > len(efi) or sha256(efi[pos:pos + size]).digest() != digest:
            raise ValueError(f"Invalid embedded {name}")
        pos += size
    return start, efi[start:pos]


def check_io(work, expected):
    """Count guest I/O including same-value writes and discards on every disk."""
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(work / "monitor.sock"))
        with sock.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("Missing QMP greeting")
            for command in ("qmp_capabilities", "query-blockstats"):
                sock.sendall(json.dumps({"execute": command}).encode() + b"\n")
                reply = json.loads(stream.readline())
                while "event" in reply:
                    reply = json.loads(stream.readline())
                if "return" not in reply:
                    raise RuntimeError(f"QMP {command} failed: {reply}")
    stats = {row["device"]: row["stats"] for row in reply["return"]}
    for name, written in expected.items():
        drive = stats[name]
        if not drive["rd_bytes"] or drive["wr_bytes"] != written or drive.get("unmap_bytes", 0):
            raise ValueError(f"Expected reads and {written} written bytes on {name}, got {drive}")
    return stats


@contextmanager
def boot(work, bios, disks, *, fail_write_at=None):
    # The installed ESP must be on the first NVMe namespace. In particular,
    # the usual read-only virtio installer drive must be absent here.
    recovery.sparse(work / "vars.fd", 64 << 20)
    machine = "virt,accel=hvf:tcg" if sys.platform == "darwin" else "virt"
    argv = ["qemu-system-aarch64", "-M", machine, "-cpu", "max", "-m", "1536",
            "-nodefaults", "-nic", "none", "-nographic", "-monitor", "none",
            "-qmp", "unix:monitor.sock,server=on,wait=off", "-serial", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={bios.replace(',', ',,')}",
            "-drive", "if=pflash,format=raw,file=vars.fd"]
    for i, disk in enumerate(disks):
        sector = disk.layout.sector_size
        backend = f"file={disk.path.name}"
        if fail_write_at is not None:
            # blkdebug sector numbers are always in 512-byte units.
            backend = (f"file.driver=blkdebug,file.image.driver=file,file.image.filename={disk.path.name},"
                       f"file.inject-error.0.event=write_aio,file.inject-error.0.errno={errno.EIO},"
                       f"file.inject-error.0.sector={fail_write_at // 512}")
        argv += ["-drive", f"if=none,id=ssd{i},format=raw,{backend}",
                 "-device", f"nvme,drive=ssd{i},serial=Q8BTEST{i},bootindex={i + 1},"
                            f"logical_block_size={sector},physical_block_size={sector}"]
    with subprocess.Popen(argv, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as vm:
        ui = recovery.Console(vm)
        try:
            ui.expect("Q8B Recovery started")
            yield ui
            ui.stats = check_io(work, {f"ssd{i}": ui.written if i == 0 else 0 for i in range(len(disks))})
        except BaseException:
            print(ui.log, file=sys.stderr)
            raise
        finally:
            if vm.poll() is None:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()


def confirm_reset(ui, answer="Y"):
    provision.confirm(ui, 9, "RESET")
    ui.expect("[y/N] > ")
    ui.send(answer + "\r")


def refuse(ui, options, action):
    ui.menu(options)
    ui.send(str(action))
    ui.menu(options, "Choose one of the listed actions.")
    ui.send("0\r")
    ui.result()


class Reset:
    def __init__(self, work, bios, sector, esp, seed_at, boot_index):
        self.work, self.bios = work, bios
        self.path = work / f"j3-{sector}.img"
        self.seed_at, self.boot_index = seed_at, boot_index
        # The real SN530 geometry plus a small 4Kn namespace with an unaligned tail.
        sectors = 1_000_215_216 if sector == 512 else 17_350 * ((1 << 20) // sector) + 13
        self.layout = NvmeLayout(sector, sectors)
        size = self.layout.sector_count * sector
        self.primary, self.backup = self.layout.gpt()
        self.backup_at = size - len(self.backup)
        self.system = self.layout.system_first * BLOCK
        self.data = self.layout.store_first * BLOCK
        self.txn = self.data - BLOCK
        log = self.layout.log_first * BLOCK
        self.fixed = [(0, self.primary), (EARLY_LOG * BLOCK, b"E" * BLOCK),
                      (provision.EFI_START, esp), (self.system, HEAD),
                      (self.system + SYSTEM_BYTES - len(TAIL), TAIL), (self.txn - BLOCK, b"G" * BLOCK),
                      (log, b"L" * BLOCK), (log + (self.layout.log_blocks - 1) * BLOCK, b"Z" * BLOCK),
                      (self.backup_at, self.backup)]
        self.old_data = superblock(self.layout.data_pages) + b"U" * BLOCK
        middle = self.data + (self.layout.data_pages // 2) * BLOCK
        self.fixed.extend([(middle, b"M" * BLOCK), (log - BLOCK, b"T" * BLOCK)])
        with self.path.open("x+b") as stream:
            health.size_sparse_disk(stream, size)
        for offset, content in self.fixed:
            provision.write(self.path, offset, content)
        provision.write(self.path, self.data, self.old_data)
        self.check_disk(bytes(BLOCK), self.old_data)

    def check_disk(self, page, data):
        # Check the GPTs, FAT padding, logs, System, guard and Data sentinels.
        regions = self.fixed + [(self.txn, page), (self.data, data)]
        with self.path.open("rb") as stream:
            end = 0
            for offset, content in sorted(regions):
                # Sample old file data at the start, middle and end. QMP detects
                # any additional writes, including writes to untouched holes.
                if not self.data < end < self.layout.log_first * BLOCK:
                    recovery.check_zero(stream, end, offset)
                provision.readback(self.path, offset, content)
                end = offset + len(content)
            if end != self.path.stat().st_size:
                raise ValueError("Unexpected namespace size")

    def boot(self, *, fail_write_at=None):
        return boot(self.work, self.bios, [self], fail_write_at=fail_write_at)

    def reject_damage(self):
        # Keep both GPTs CRC-valid so EDK II won't repair a broken copy itself.
        other = self.layout._gpt(self.layout.sector_size, self.path.stat().st_size, UUID(int=1))
        for offset, good, bad in ((0, self.primary, other[0]), (self.backup_at, self.backup, other[1])):
            provision.write(self.path, offset, bad)
            with self.boot() as ui:
                refuse(ui, recovery.NO_TARGET, 9)
            provision.write(self.path, offset, good)

        provision.write(self.path, self.data, bytes(BLOCK))
        with self.boot() as ui:
            refuse(ui, recovery.NO_TARGET, 9)
        provision.write(self.path, self.data, self.old_data[:BLOCK])

        # A foreign PREPARED page must also block a fresh reset, even with a
        # valid installed NXSB and a correct checksum on the page itself.
        provision.write(self.path, self.txn, replace(self.receipt(81), nsid=2).page())
        with self.boot() as ui:
            refuse(ui, recovery.NO_TARGET, 9)
        provision.write(self.path, self.txn, bytes(BLOCK))

        # Only the explicit offline check reads beyond the header chunk.
        end = self.system + SYSTEM_BYTES - 1
        recovery.replace_byte(self.path, end, b"T", b"!")
        with self.boot() as ui:
            ui.menu(INSTALLED)
            ui.send("2\r")
            ui.result(recovery.EFI_DEVICE_ERROR)
        recovery.replace_byte(self.path, end, b"!", b"T")
        for offset, original in ((self.system, b"S"), (self.seed_at, b"\0")):
            recovery.replace_byte(self.path, offset, original, b"!")
            with self.boot() as ui:
                ui.menu(INSTALLED)
                confirm_reset(ui)
                ui.result(recovery.EFI_DEVICE_ERROR)
            recovery.replace_byte(self.path, offset, b"!", original)
        self.check_disk(bytes(BLOCK), self.old_data)
        print("[qemu-reset] PASS foreign GPT and PREPARED, missing Data, damaged System and seed, zero writes",
              flush=True)

    def receipt(self, attempt):
        if not attempt:
            raise ValueError("Missing reset attempt")
        return provision.Receipt(self.layout, attempt, self.primary, self.backup,
                                 sha256(SYSTEM_INDEX).digest(), self.boot_index)

    def reset(self, previous=None, *, old_header=True):
        with self.boot() as ui:
            if previous:
                ui.menu(RETRY, "Interrupted reset")
            else:
                ui.menu(INSTALLED, "Data maintenance only")
            confirm_reset(ui)
            attempt = provision.handoff(ui, lab=False, writes=None)
            prepared = self.receipt(attempt)
            # Fresh NVRAM can repeat an attempt. An identical record is reused.
            ui.written = BLOCK if old_header else 0
            if not previous or prepared.page() != previous.page():
                ui.written += BLOCK
        disk = ui.stats["ssd0"]
        if disk["rd_bytes"] >= CHUNK + len(TAIL):
            raise ValueError("Reset read more than the System header chunk and boot metadata")
        self.check_disk(prepared.page(), bytes(BLOCK) + self.old_data[BLOCK:])
        print(f"[qemu-reset] sector={self.layout.sector_size} data={self.layout.data_bytes} "
              f"total guest reads={disk['rd_bytes']} writes={disk['wr_bytes']}", flush=True)
        return prepared

    def interrupt(self):
        # A failed signature write must leave the new transaction durable.
        provision.write(self.path, self.txn, bytes(BLOCK))
        provision.write(self.path, self.data, self.old_data)
        with self.boot(fail_write_at=self.data) as ui:
            ui.menu(INSTALLED)
            confirm_reset(ui)
            ui.result(recovery.EFI_DEVICE_ERROR)
            ui.written = BLOCK
        with self.path.open("rb") as stream:
            stream.seek(self.txn + 16)
            attempt = int.from_bytes(stream.read(8), "little")
        prepared = self.receipt(attempt)
        self.check_disk(prepared.page(), self.old_data)
        return prepared

    def reject_finish(self, ready, data):
        page = ready.page()
        # The installer can resume after publishing a GPT. Reset never replaces
        # either GPT, so even a validly checksummed receipt must bind both.
        for reason, invalid in (
            ("checksum", page[:-1] + bytes([page[-1] ^ 1])),
            ("embedded runtime", replace(ready, boot_index=sha256(b"other reset build").digest()).page()),
            ("controller", replace(ready, serial=b"Q8BTEST1").page()),
            ("primary GPT", replace(ready, primary=b"other primary").page()),
            ("backup GPT", replace(ready, backup=b"other backup").page()),
        ):
            print(f"[qemu-reset] Testing READY with mismatched {reason}", flush=True)
            provision.write(self.path, self.txn, invalid)
            with self.boot() as ui:
                refuse(ui, recovery.NO_TARGET, 8)
        provision.write(self.path, self.txn, page)
        provision.write(self.path, self.data, superblock(self.layout.data_pages, xid=82))
        with self.boot() as ui:
            refuse(ui, recovery.NO_TARGET, 8)
        provision.write(self.path, self.data, data[:BLOCK])
        recovery.replace_byte(self.path, self.system, b"S", b"!")
        with self.boot() as ui:
            ui.menu(PENDING)
            provision.confirm(ui, 8, "FINISH")
            ui.result(recovery.EFI_DEVICE_ERROR)
        recovery.replace_byte(self.path, self.system, b"!", b"S")
        self.check_disk(page, data)
        print("[qemu-reset] PASS damaged or foreign READY, changed NXSB and System, zero writes", flush=True)

    def verify(self):
        with self.boot() as ui:
            ui.menu(INSTALLED, "Data maintenance only")
            ui.send("1\r")
            ui.menu(INSTALLED)
            ui.menu(INSTALLED, f"{self.layout.sector_count} sectors x {self.layout.sector_size} B")
            confirm_reset(ui, answer="")
            ui.menu(INSTALLED, "Not confirmed. No changes made.")
            ui.send("2\r")
            ui.result()
        self.check_disk(bytes(BLOCK), self.old_data)
        prepared = self.reset()
        # Reproduce a power cut after the old tool invalidated the signature.
        previous = replace(prepared, boot_index=sha256(b"previous reset runtime").digest())
        provision.write(self.path, self.txn, previous.page())
        with self.boot() as ui:
            refuse(ui, RETRY, 8)
        self.reset(previous, old_header=False)
        prepared = self.reset(self.interrupt())
        print(f"[qemu-reset] PASS {self.layout.sector_size} B quick format, interrupted header and fresh RESET",
              flush=True)

        # Model the RAM kernel sealing the unmounted volume before the next cold boot.
        nxsb = superblock(self.layout.data_pages, xid=81)
        data = nxsb + b"K" * BLOCK
        ready = replace(prepared, phase=2, nxsb=sha256(nxsb).digest())
        provision.write(self.path, self.data, data)
        provision.write(self.path, self.txn, ready.page())
        if self.layout.sector_size == 512:
            self.reject_finish(ready, data)
            with self.boot() as ui:
                ui.menu(PENDING, "Data ready")
                ui.send("2\r")
                ui.result()
            self.check_disk(ready.page(), data)
        with self.boot() as ui:
            ui.menu(PENDING, "Data ready")
            provision.confirm(ui, 8, "FINISH")
            ui.result()
            ui.written = BLOCK
        if ui.stats["ssd0"]["rd_bytes"] >= CHUNK + len(TAIL):
            raise ValueError("Finish unexpectedly reread System")
        self.check_disk(bytes(BLOCK), data)
        with self.boot() as ui:
            refuse(ui, INSTALLED, 8)
        print(f"[qemu-reset] PASS {self.layout.sector_size} B read-only check, reset, PREPARED retry, "
              "READY finish and byte-exact Data retention", flush=True)


def verify(work, efi):
    start, payload = embedded_payload(efi)
    bios = str(Path(health.detect_edk2()).resolve(strict=True))
    # Copy only the occupied prefix of the single-file FAT32 partition.
    image = work / "fat.img"
    info = write_image(image, {LOADER: efi})
    if info["esp_offset"] != provision.EFI_START or info["esp_bytes"] != BOOT_BYTES:
        raise ValueError("Test ESP does not match the installed partition")
    loader = info["offsets"][LOADER]
    with image.open("rb") as stream:
        stream.seek(provision.EFI_START)
        esp = stream.read(loader + len(efi) - provision.EFI_START)
        recovery.check_zero(stream, loader + len(efi), provision.EFI_START + BOOT_BYTES)
    seed_at = loader + start + len(payload) - 1
    disks = [Reset(work, bios, sector, esp, seed_at, sha256(payload).digest()) for sector in (512, BLOCK)]
    # Boot the same EFI on a separate virtio drive with identical GPTs and
    # ESP GUID, so checking the partition signature alone cannot pass.
    target = disks[0]
    with image.open("r+b") as stream:
        stream.truncate(target.system)
        stream.truncate(target.path.stat().st_size)
    provision.write(image, 0, target.primary)
    provision.write(image, target.backup_at, target.backup)
    with recovery.boot(work, bios, image, [(target.path, target.layout)]) as ui:
        # The self-contained application resolves the ESP parent before
        # entering the menu. A foreign virtio disk has no matching J3 parent.
        ui.result(recovery.EFI_NOT_FOUND)
    with boot(work, bios, disks) as ui:
        # Both namespaces have the same partition GUID. Only the actual
        # boot parent's sector count and native sector length may be offered.
        ui.menu(INSTALLED, f"{target.layout.sector_count} sectors x {target.layout.sector_size} B")
        confirm_reset(ui, "N")
        ui.menu(INSTALLED, "Not confirmed")
        ui.send("0\r")
        ui.result()
    print("[qemu-reset] PASS foreign ESP rejected, boot parent selected across disks, zero writes", flush=True)
    # Even a single surviving A/B file can imply a binding to the current
    # APFS UUID. Never offer a Data-only reset on this partially damaged ESP.
    partial = work / "partial.img"
    marker = "EFI/Q8B/STATE1.BIN"
    info = write_image(partial, {LOADER: efi, marker: bytes(BLOCK)})
    end = info["offsets"][marker] + BLOCK
    with partial.open("rb") as stream:
        stream.seek(provision.EFI_START)
        provision.write(target.path, provision.EFI_START, stream.read(end - provision.EFI_START))
    with target.boot() as ui:
        refuse(ui, recovery.NO_TARGET, 9)
    provision.write(target.path, provision.EFI_START, esp.ljust(end - provision.EFI_START, b"\0"))
    target.check_disk(bytes(BLOCK), target.old_data)
    print("[qemu-reset] PASS partial slot layout rejected, zero writes", flush=True)
    disks[0].reject_damage()
    for disk in disks:
        disk.verify()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--prepare", type=Path, metavar="RESET.BIN", help="generate the test-only embedded payload")
    mode.add_argument("efi", nargs="?", type=Path, help="linked QcomMacosResetDataTest.efi")
    args = parser.parse_args()
    if args.prepare:
        prepare(args.prepare)
    else:
        if not args.efi.is_file():
            parser.error("Expected a regular QcomMacosResetDataTest.efi file")
        with tempfile.TemporaryDirectory(prefix="qcom-macos-reset-") as folder:
            verify(Path(folder), args.efi.read_bytes())
