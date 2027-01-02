#!/usr/bin/env python3
"""Cold-boot the Recovery test application around a simulated APFS kernel stage."""
from dataclasses import dataclass, replace
from hashlib import sha256
import importlib
import os
from pathlib import Path
import re
from struct import Struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
recovery = importlib.import_module("verify-qemu-recovery")
from mk_esp_image import sha256_file
from nvme_layout import NvmeLayout
from recovery_media import BOOT_BYTES, CHUNK, FILE_BYTES, INDEX_BYTES, RUNTIME_FILES, SYSTEM_BYTES, make_image
from test_ufs_sparse_installer import superblock
from ufs_layout import ALIGN, BLOCK, EARLY_LOG

INSTALLED = (1, 2, 3, 4, 5, 6, 7, 0)
PENDING = (1, 2, 8, 0)
INTERRUPTED = (1, 3, 5, 0)
EFI_TIMEOUT = (1 << 63) | 18
EFI_START = ALIGN * BLOCK
TAIL = SYSTEM_BYTES % CHUNK


def runtime_files(work):
    """Build a test-only EFI boot service driver, never a bootable kernel."""
    clang, linker = subprocess.check_output(
        ["bash", "-ec", 'source "$1"\ndetect_llvm_clang\ndetect_lld_link',
         "bash", HERE.parent / "lib/common.sh"], text=True).splitlines()
    source = HERE.parents[1] / "firmware/recovery/test_provision_driver.c"
    subprocess.run([clang, "--target=aarch64-unknown-windows", "-ffreestanding", "-fno-stack-protector",
                    "-fno-builtin", "-fshort-wchar", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-c", source, "-o", "driver.obj"], cwd=work, check=True)
    subprocess.run([linker, "/subsystem:efi_boot_service_driver", "/entry:efi_main", "/nodefaultlib",
                    "/opt:ref", "/timestamp:0", "/out:DARWIN.EFI", "driver.obj"], cwd=work, check=True)
    files = {name: work / name for name in RUNTIME_FILES}
    for name, path in files.items():
        if name != "DARWIN.EFI":
            prefix = b"DBRDISK1" if name == "SEED.DBR" else b""
            path.write_bytes((prefix + name.encode("ascii")).ljust(64, b"\0"))
    return files


def media(work, loader):
    image = work / "board.img"
    boot, system = work / "boot.img", work / "system.img"
    for path, size, head, tail in ((boot, BOOT_BYTES, b"B", b"E"), (system, SYSTEM_BYTES, b"S", b"T")):
        last = size % CHUNK or CHUNK
        with path.open("wb") as stream:
            stream.write(head * CHUNK)
            stream.seek(size - last)
            stream.write(tail * last)
    offsets = make_image(image, loader=loader, boot=boot, system=system, runtime=runtime_files(work),
                         expected_sha256=sha256_file(system))["offsets"]
    # Prove the zero ranges skipped by QCOM_MACOS_RECOVERY_ZERO_FIXTURE independently.
    with image.open("rb") as stream:
        start = offsets["Q8B/BOOT.IMG"]
        recovery.check_zero(stream, start + CHUNK, start + BOOT_BYTES - CHUNK)
        for pos in range(0, SYSTEM_BYTES, FILE_BYTES):
            start = offsets[f"Q8B/SYSTEM{pos // FILE_BYTES:02X}.BIN"]
            end = min(FILE_BYTES, SYSTEM_BYTES - TAIL - pos)
            recovery.check_zero(stream, start + (0 if pos else CHUNK), start + end)
    return image, offsets


def write(path, offset, data):
    with path.open("r+b") as stream:
        stream.seek(offset)
        if stream.write(data) != len(data):
            raise OSError(f"Short fixture write at {offset}")


def readback(path, offset, expected):
    with path.open("rb") as stream:
        if os.pread(stream.fileno(), len(expected), offset) != expected:
            raise ValueError(f"Unexpected {path.name} contents at {offset} ({len(expected)} bytes)")


@dataclass(frozen=True)
class Receipt:
    """Independent encoding of the 4 KiB QcomMacosRecoveryTransaction.h guard page."""
    layout: NvmeLayout
    attempt: int
    primary: bytes
    backup: bytes
    system_index: bytes
    boot_index: bytes
    serial: bytes = b"Q8BTEST0"
    nsid: int = 1
    version: int = 1
    phase: int = 1
    nxsb: bytes = bytes(32)

    def page(self):
        disk = self.layout
        record = Struct("<8sIIQQQQII32s32s32s32s32s32s3816x")
        body = record.pack(b"Q8BREC01", self.version, self.phase, self.attempt, disk.sector_count,
                           disk.store_first, disk.data_pages, disk.sector_size, self.nsid,
                           sha256(self.serial.ljust(20, b" ")).digest(), sha256(self.primary).digest(),
                           sha256(self.backup).digest(), self.system_index, self.boot_index, self.nxsb)
        return body + sha256(body).digest()


def confirm(ui, action, word):
    ui.send(f"{action}\r")
    ui.expect("Type J3 > ")
    ui.send("J3\r")
    ui.expect(f"Type {word} > ")
    ui.send(word + "\r")


def handoff(ui, *, lab, writes):
    timeout = 7200 if os.environ.get("QCOM_MACOS_RECOVERY_FULL_TEST") == "1" else 180
    ui.expect("QEMU mock DarwinBoot RAM verified: ", timeout=timeout)
    args = ui.expect("QEMU mock handoff complete").replace("\n", "").split()
    ui.result(EFI_TIMEOUT, writes=writes)
    keys = {"q8b-nvme", "q8b-ram", "q8b-recovery", "q8b-job", "q8b-nsid", "data-persist", "log"}
    actual = [arg for arg in args if arg.partition("=")[0] in keys]
    expected = ["data-persist=0", "log=0", "q8b-nvme=1", "q8b-ram=1", "q8b-nsid=0x00000001",
                "q8b-recovery=2" if lab else "q8b-recovery=1"]
    attempt = 0
    if not lab:
        jobs = [arg for arg in args if re.fullmatch(r"q8b-job=0x[0-9a-f]{16}", arg)]
        if len(jobs) != 1:
            raise ValueError(f"Expected exactly one install attempt in {args}")
        attempt = int(jobs[0].split("=")[1], 16)
        if not attempt:
            raise ValueError("Zero install attempt")
        expected.extend(jobs)
    if sorted(actual) != sorted(expected):
        raise ValueError(f"Unexpected RAM runtime selectors: {actual}")
    return attempt


class Provision:
    def __init__(self, work, bios, image, offsets, sector):
        self.work, self.bios, self.image, self.offsets = work, bios, image, offsets
        # A full 8 MiB Data chunk plus a short 4 MiB chunk and an unaligned disk end.
        self.layout = NvmeLayout(sector, 17_350 * ((1 << 20) // sector) + 13)
        self.path = work / f"ssd-{sector}.img"
        self.target = self.path, self.layout
        self.system = self.layout.system_first * BLOCK
        self.data = self.layout.store_first * BLOCK
        self.txn = self.data - BLOCK
        self.log = self.layout.log_first * BLOCK
        self.primary, self.backup = self.layout.gpt()
        self.backup_at = sector * self.layout.sector_count - len(self.backup)
        self.old_primary = b"P" * len(self.primary)
        self.old_backup = b"Q" * len(self.backup)
        recovery.sparse(self.path, sector * self.layout.sector_count)
        write(self.path, 0, self.old_primary)
        write(self.path, self.backup_at, self.old_backup)
        for offset in (EFI_START, EARLY_LOG * BLOCK, self.log, self.txn, self.data, self.log - BLOCK):
            write(self.path, offset, b"!" * BLOCK)

    def boot(self, target=None):
        # The shared harness verifies read/write counts on both drives via QMP.
        return recovery.boot(self.work, self.bios, self.image, [target or self.target])

    def prepare(self):
        seed = self.offsets["RUNTIME/SEED.DBR"] + 63
        recovery.replace_byte(self.image, seed, b"\0", b"!")
        with self.boot() as ui:
            ui.menu(recovery.BLANK_DISK, "Offline FAT (on-board APFS)")
            ui.install()
            ui.result(recovery.EFI_DEVICE_ERROR, writes=0)
        recovery.replace_byte(self.image, seed, b"!", b"\0")

        # Invalidate the ESP, install System, clear two log heads, publish
        # PREPARED and invalidate just the old Data signature.
        writes = CHUNK + TAIL + 5 * BLOCK
        # Resume the 4Kn case with one good SSD chunk. A damaged copy of that
        # chunk on USB must not be fetched, nor should it be written to J3.
        resume = self.layout.sector_size == BLOCK
        if resume:
            write(self.path, self.system, b"S" * CHUNK)
            recovery.replace_byte(self.image, self.offsets["Q8B/SYSTEM00.BIN"], b"S", b"!")
            writes -= CHUNK
        with self.boot() as ui:
            ui.menu(recovery.BLANK_DISK, "Offline FAT (on-board APFS)")
            ui.install()
            attempt = handoff(ui, lab=False, writes=writes)
        if resume:
            recovery.replace_byte(self.image, self.offsets["Q8B/SYSTEM00.BIN"], b"!", b"S")
        with self.image.open("rb") as stream:
            def index(name, size):
                return sha256(os.pread(stream.fileno(), size, self.offsets[name])).digest()
            prepared = Receipt(self.layout, attempt, self.old_primary, self.old_backup,
                               index("Q8B/SYSTEM.IDX", INDEX_BYTES), index("Q8B/BOOT.IDX", BOOT_BYTES // CHUNK * 32))
        readback(self.path, self.txn, prepared.page())
        readback(self.path, 0, self.old_primary)
        readback(self.path, self.backup_at, self.old_backup)
        readback(self.path, self.system, b"S" * CHUNK)
        readback(self.path, self.system + SYSTEM_BYTES - TAIL, b"T" * TAIL)
        with self.path.open("rb") as stream:
            recovery.check_zero(stream, EFI_START, self.system)
            recovery.check_zero(stream, self.system + CHUNK, self.system + SYSTEM_BYTES - TAIL, untouched=True)
            readback(self.path, self.data, bytes(BLOCK))
            readback(self.path, self.log - BLOCK, b"!" * BLOCK)
        self.check_logs()
        print(f"[qemu-provision] {self.layout.sector_size} B PREPARED, {writes} verified bytes", flush=True)
        return prepared

    def check_logs(self):
        for offset in (EARLY_LOG * BLOCK, self.log):
            readback(self.path, offset, bytes(BLOCK))

    def refuse_finish(self, reason, target=None):
        path, layout = target or self.target
        with self.boot((path, layout)) as ui:
            screen = ui.menu(INTERRUPTED, "Unfinished job")
            if f"{layout.sector_count} sectors x {layout.sector_size} B" not in screen:
                raise ValueError(f"Wrong namespace geometry for {path.name}")
            ui.send("8")
            ui.menu(INTERRUPTED, "Choose one of the listed actions.")
            ui.send("0\r")
            ui.result()
        print(f"[qemu-provision] {self.layout.sector_size} B refused {reason}, zero writes", flush=True)

    def faults(self, ready, nxsb):
        page = ready.page()
        # Transplant the receipt and NXSB onto a second disk. Even the two
        # original GPT hashes agree, but the raw namespace is one sector larger.
        other = replace(self.layout, sector_count=self.layout.sector_count + 1)
        path = self.work / "replacement.img"
        size = other.sector_count * other.sector_size
        recovery.sparse(path, size)
        write(path, 0, self.old_primary)
        write(path, size - len(self.old_backup), self.old_backup)
        write(path, self.data, nxsb)
        write(path, self.txn, page)
        self.refuse_finish("replacement namespace", (path, other))

        write(self.path, self.txn, page[:-1] + bytes([page[-1] ^ 1]))
        self.refuse_finish("damaged checksum")
        # All other mismatches have a valid record checksum.
        for reason, wrong in (
            ("foreign controller", replace(ready, serial=b"Q8BTEST1")),
            ("foreign namespace", replace(ready, nsid=2)),
            ("zero install attempt", replace(ready, attempt=0)),
            ("old record version", replace(ready, version=0)),
            ("old System release", replace(ready, system_index=sha256(b"old System").digest())),
            ("old EFI release", replace(ready, boot_index=sha256(b"old EFI").digest())),
        ):
            write(self.path, self.txn, wrong.page())
            self.refuse_finish(reason)
        invalid = nxsb[:-1] + bytes([nxsb[-1] ^ 1])
        write(self.path, self.data, invalid)
        write(self.path, self.txn, replace(ready, nxsb=sha256(invalid).digest()).page())
        self.refuse_finish("invalid NXSB with matching digest")
        write(self.path, self.txn, page)
        write(self.path, self.data, superblock(self.layout.data_pages, xid=82))
        self.refuse_finish("different valid NXSB")
        write(self.path, self.data, nxsb)
        recovery.replace_byte(self.path, 0, b"P", b"X")
        self.refuse_finish("replaced disk partition state")
        recovery.replace_byte(self.path, 0, b"X", b"P")

    def reject_damaged_system(self):
        end = self.system + SYSTEM_BYTES - 1
        recovery.replace_byte(self.path, end, b"T", b"!")
        with self.boot() as ui:
            ui.menu(PENDING, "Data ready")
            confirm(ui, 8, "FINISH")
            ui.result(recovery.EFI_DEVICE_ERROR, writes=0)
        recovery.replace_byte(self.path, end, b"!", b"T")

    def finish(self, expected, writes):
        with self.boot() as ui:
            ui.menu(PENDING, "Data ready")
            confirm(ui, 8, "FINISH")
            ui.result(writes=writes)
        recovery.verify_disk(self.target, expected)
        readback(self.path, self.txn, bytes(BLOCK))
        self.check_logs()

    def verify(self):
        prepared = self.prepare()
        # Simulate the RAM kernel creating Data and sealing its final NXSB.
        # Retain distinct user bytes both inside the volume and at its boundary.
        nxsb = superblock(self.layout.data_pages, xid=81)
        expected = bytearray(self.layout.data_bytes)
        expected[:BLOCK] = nxsb
        expected[BLOCK:2 * BLOCK] = b"U" * BLOCK
        expected[-BLOCK:] = b"Z" * BLOCK
        write(self.path, self.data, expected[:2 * BLOCK])
        write(self.path, self.log - BLOCK, expected[-BLOCK:])
        self.refuse_finish("PREPARED with Data but no commit")
        ready = replace(prepared, phase=2, nxsb=sha256(nxsb).digest())
        write(self.path, self.txn, ready.page())
        self.faults(ready, nxsb)
        readback(self.path, self.txn, ready.page())
        with self.boot() as ui:
            ui.menu(PENDING, "Data ready")
            ui.send("2\r")
            ui.result(writes=0)
        readback(self.path, self.txn, ready.page())
        readback(self.path, 0, self.old_primary)
        readback(self.path, self.backup_at, self.old_backup)
        self.reject_damaged_system()
        self.finish(expected, 2 * CHUNK + len(self.primary) + len(self.backup) + BLOCK)

        # Reconstruct power loss after EFI and the backup GPT were flushed.
        write(self.path, 0, self.old_primary)
        write(self.path, self.txn, ready.page())
        self.finish(expected, len(self.primary) + BLOCK)
        with self.boot() as ui:
            ui.menu(INSTALLED, "QcomMacos installation detected")
            confirm(ui, 7, "LAB")
            handoff(ui, lab=True, writes=0)
        recovery.verify_disk(self.target, expected)
        print(f"[qemu-provision] PASS {self.layout.sector_size} B publication, backup GPT retry, "
              "RAM lab and byte-exact Data retention", flush=True)


def verify(work, loader):
    bios = importlib.import_module("verify-qemu-boot-health").detect_edk2()
    bios = str(Path(bios).resolve(strict=True))
    print("[qemu-provision] Building sparse board media and mock DarwinBoot", flush=True)
    image, offsets = media(work, loader)
    for sector in (512, BLOCK):
        Provision(work, bios, image, offsets, sector).verify()


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="qcom-macos-provision-") as folder:
        verify(Path(folder), Path(sys.argv[1]).resolve(strict=True))
