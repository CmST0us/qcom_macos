#!/usr/bin/env python3
"""Boot standalone Recovery from read-only FAT and exercise temporary NVMe namespaces."""
from contextlib import contextmanager
import errno
import json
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
from nvme_layout import NvmeLayout
import recovery_fat
from recovery_media import BOOT_BYTES, CHUNK, FILE_BYTES, LOADER, SYSTEM_BYTES, make_image
from test_apfs_partition import template_digest
from test_ufs_sparse_installer import apfs_image
from ufs_layout import ALIGN, BLOCK

EFI_INVALID_PARAMETER = (1 << 63) | 2
EFI_DEVICE_ERROR = (1 << 63) | 7
EFI_NOT_FOUND = (1 << 63) | 14
SYSTEM_TAIL = SYSTEM_BYTES % CHUNK

# Enabled action numbers in presentation order, including Exit last.
NO_TARGET = (1, 0)
WIRED_ONLY = (1, 5, 0)
BLANK_DISK = (1, 2, 3, 5, 0)
EFI_RESCUE = (1, 2, 4, 5, 6, 0)


def sparse(path, size):
    with path.open("wb") as stream:
        stream.truncate(size)


def check_zero(stream, start, end, *, untouched=False):
    """Read any allocated FAT padding. Skipped NVMe chunks must remain holes."""
    fd = stream.fileno()
    if end > os.fstat(fd).st_size:
        raise ValueError(f"Truncated fixture: {stream.name}")
    while start < end:
        if hasattr(os, "SEEK_DATA"):
            try:
                start = os.lseek(fd, start, os.SEEK_DATA)
            except OSError as exc:
                if exc.errno == errno.ENXIO:
                    return
                raise
            if start >= end:
                return
            if untouched:
                raise ValueError(f"Allocated NVMe data in skipped zero range at {start}")
        size = min(CHUNK, end - start)
        if os.pread(fd, size, start) != bytes(size):
            raise ValueError(f"Nonzero fixture gap in {stream.name} at {start}")
        start += size


def fixture(work, loader, layout):
    """Share one full-size System and one small APFS template across native geometries."""
    boot = work / "boot.img"
    system = work / "system.img"
    data = work / "data.simg"
    full = work / "install.img"
    rescue = work / "rescue.img"
    for path, size, head, tail in ((boot, BOOT_BYTES, b"B", b"E"), (system, SYSTEM_BYTES, b"S", b"T")):
        last = size % CHUNK or CHUNK
        with path.open("wb") as stream:
            stream.write(head * CHUNK)
            stream.seek(size - last)
            stream.write(tail * last)
    data.write_bytes(apfs_image(layout.data_pages))
    inputs = dict(loader=loader, boot=boot, system=system, expected_sha256=sha256_file(system))

    with patch.object(apfs_partition, "TEMPLATE_DIGEST", template_digest()):
        offsets = make_image(full, **inputs, data=data, data_blocks=layout.data_pages)["offsets"]
        runs = apfs_partition.validate_image(data, layout.data_pages)
    rescue_offsets = make_image(rescue, **inputs, repair_only=True)["offsets"]
    for image, files in ((full, offsets), (rescue, rescue_offsets)):
        with image.open("rb") as stream:
            boot_at = files["Q8B/BOOT.IMG"]
            check_zero(stream, boot_at + CHUNK, boot_at + BOOT_BYTES - CHUNK)
    with full.open("rb") as stream:
        for pos in range(0, SYSTEM_BYTES, FILE_BYTES):
            at = offsets[f"Q8B/SYSTEM{pos // FILE_BYTES:02X}.BIN"]
            end = min(FILE_BYTES, SYSTEM_BYTES - SYSTEM_TAIL - pos)
            check_zero(stream, at + (0 if pos else CHUNK), at + end)
    expected = bytearray(layout.data_bytes)
    with data.open("rb") as source:
        for start, blocks, offset in runs:
            source.seek(offset)
            expected[start * BLOCK:(start + blocks) * BLOCK] = source.read(blocks * BLOCK)
    return full, rescue, offsets, expected, sum(count * BLOCK for _, count, _ in runs)


class Console:
    def __init__(self, vm):
        self.vm = vm
        self.pending = ""
        self.log = ""
        self.written = 0

    def send(self, keys):
        self.vm.stdin.write(keys.encode("ascii"))
        self.vm.stdin.flush()

    def expect(self, prompt, timeout=60):
        deadline = time.monotonic() + timeout
        while True:
            screen = re.sub(r"\x1b\[[0-9;?=]*[a-zA-Z]", "", self.pending).replace("\r", "")
            if prompt in screen:
                before, self.pending = screen.split(prompt, 1)
                return before
            if "Q8B result " in screen and prompt != "Q8B result ":
                raise RuntimeError(f"Recovery returned before {prompt!r}")
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.vm.stdout], [], [], left)[0]:
                raise TimeoutError(f"Timed out waiting for {prompt!r}")
            chunk = os.read(self.vm.stdout.fileno(), 8192)
            if not chunk:
                raise RuntimeError(f"QEMU ended before {prompt!r}")
            text = chunk.decode(errors="replace")
            self.log = (self.log + text)[-2000:]
            self.pending += text

    def menu(self, options, notice=""):
        screen = self.expect("Esc to exit")
        actions = tuple(map(int, re.findall(r"\[(\d+)\] ", screen)))
        if actions != options or notice not in screen or "Choose an action" not in screen:
            raise ValueError(f"Expected menu {options} with {notice!r}, got {screen!r}")
        return screen

    def install(self, answer="Y"):
        self.send("3\r")
        self.expect("WARNING  Erasing J3")
        self.expect("Type J3 > ")
        self.send("J3\r")
        self.expect("Type ERASE > ")
        self.send("ERASE\r")
        self.expect("[y/N] > ")
        self.send(answer + "\r")

    def repair(self):
        self.send("4\r")
        self.expect("Only EFI will be rewritten")
        self.expect("Type J3 > ")
        self.send("J3\r")
        self.expect("Type EFI > ")
        self.send("EFI\r")

    def result(self, status=0, *, writes=None):
        timeout = 7200 if os.environ.get("QCOM_MACOS_RECOVERY_FULL_TEST") == "1" else 180
        screen = self.expect("Q8B result ", timeout=timeout)
        result = self.expect("\n")
        if result != str(status):
            raise ValueError(f"Expected EFI status {status}, got {result!r}")
        if writes is not None:
            outcome = "stopped" if status else "complete"
            if (re.findall(r"Recovery: verified writes \(bytes\) (\d+)", screen) != [str(writes)]
                    or f"Recovery: {outcome}" not in screen):
                raise ValueError(f"Expected {outcome} with {writes} verified bytes")
            self.written = writes


@contextmanager
def monitor(work):
    with socket.socket(socket.AF_UNIX) as sock:
        sock.settimeout(5)
        sock.connect(str(work / "monitor.sock"))
        with sock.makefile("rb") as stream:
            if "QMP" not in json.loads(stream.readline()):
                raise RuntimeError("Missing QMP greeting")
            def execute(command, **arguments):
                request = {"execute": command, "arguments": arguments}
                sock.sendall(json.dumps(request).encode() + b"\n")
                response = json.loads(stream.readline())
                while "event" in response:
                    response = json.loads(stream.readline())
                if "return" not in response:
                    raise RuntimeError(f"QMP {command} failed: {response}")
                return response["return"]

            execute("qmp_capabilities")
            yield execute


def verify_writes(work, targets, written):
    """Check actual I/O even for same-value writes to an already zero sector."""
    with monitor(work) as execute:
        stats = {item["device"]: item["stats"] for item in execute("query-blockstats")}
    devices = {"fat": 0}
    for i in range(len(targets)):
        devices[f"ssd{i}"] = written if i == 0 else 0
    for drive, expected in devices.items():
        counts = stats[drive]
        if not counts["rd_bytes"]:
            raise ValueError(f"EDK II did not access {drive}")
        if counts["wr_bytes"] != expected or counts.get("unmap_bytes", 0):
            raise ValueError(f"Unexpected {drive} writes: {counts}, expected {expected} bytes")


@contextmanager
def boot(work, bios, image, targets, *, usb=False):
    sparse(work / "vars.fd", 64 << 20)
    machine = "virt,accel=hvf:tcg" if sys.platform == "darwin" else "virt"
    argv = ["qemu-system-aarch64", "-M", machine, "-cpu", "max", "-m", "1536",
            "-nodefaults", "-nic", "none", "-display", "none", "-monitor", "none",
            "-qmp", "unix:monitor.sock,server=on,wait=off",
            "-serial", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={bios.replace(',', ',,')}",
            "-drive", "if=pflash,format=raw,file=vars.fd",
            "-drive", f"if=none,id=fat,format=raw,readonly=on,file={image.name}"]
    if usb:
        argv += ["-device", "virtio-gpu-pci,xres=1920,yres=1080",
                 "-device", "qemu-xhci,id=xhci", "-device", "usb-kbd,bus=xhci.0",
                 "-device", "usb-mouse,bus=xhci.0", "-device", "usb-storage,bus=xhci.0,drive=fat,bootindex=1"]
    else:
        argv += ["-device", "virtio-blk-pci,drive=fat,bootindex=1"]
    for i, (path, layout) in enumerate(targets):
        size = layout.sector_size
        # EDK II connects the controllers on its boot list before starting FAT.
        argv += ["-drive", f"if=none,id=ssd{i},format=raw,file={path.name}",
                 "-device", f"nvme,drive=ssd{i},serial=Q8BTEST{i},bootindex={i + 2},"
                            f"logical_block_size={size},physical_block_size={size}"]
    with subprocess.Popen(argv, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as vm:
        ui = Console(vm)
        try:
            ui.expect("Q8B Recovery started")
            yield ui
            verify_writes(work, targets, ui.written)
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


def verify_usb_input(work, bios, image, target):
    """Boot from xHCI mass storage. Use the serial console only for observation."""
    with boot(work, bios, image, [target], usb=True) as ui, monitor(work) as execute:
        ui.menu(BLANK_DISK, "Offline FAT")
        # The serial text precedes the GOP blit and the next QEMU refresh.
        deadline = time.monotonic() + 8
        while True:
            execute("screendump", filename="menu.ppm")
            frame = (work / "menu.ppm").read_bytes()
            if (frame.startswith(b"P6\n1920 1080\n255\n") and bytes.fromhex("6ae4cc") * 32 in frame
                    and bytes.fromhex("ff968a") in frame):
                break
            if time.monotonic() >= deadline:
                raise ValueError("Missing 1080p graphical Recovery menu")
            time.sleep(0.1)

        def click(dx, dy):
            execute("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": dx}},
                {"type": "rel", "data": {"axis": "y", "value": dy}}])
            for down in (True, False):
                time.sleep(0.2)
                execute("input-send-event", events=[{"type": "btn", "data": {"button": "left", "down": down}}])

        # Start at the center. Select offline install, open the confirmation
        # page and use its software keyboard to type the drive label.
        click(-100, 85)
        ui.menu(BLANK_DISK, "> [3] Offline install")
        click(420, 298)
        ui.expect("Type J3 > ")
        click(-172, -118)
        ui.expect("J")
        click(-378, -108)
        ui.expect("3")
        click(550, 223)
        ui.expect("Type ERASE > ")
        execute("send-key", keys=[{"type": "qcode", "data": "esc"}])
        ui.menu(BLANK_DISK, "Cancelled. No changes made.")
    print("[qemu-recovery] PASS USB storage, 1080p GOP, USB mouse, on-screen keys, USB Esc and zero writes", flush=True)


def verify_menu(work, bios, image, targets):
    for disks in ([], targets):
        with boot(work, bios, image, disks) as ui:
            ui.menu(NO_TARGET, "No verified J3 NVMe or UFS LUN 0 target")
            ui.send("5")
            ui.menu(NO_TARGET, "Choose one of the listed actions.")
            ui.send("\r")
            ui.menu(NO_TARGET, "No verified J3 NVMe or UFS LUN 0 target")
            ui.send("0\r")
            ui.result()
    with boot(work, bios, image, targets[:1]) as ui:
        ui.menu(WIRED_ONLY, "Offline files missing")
        ui.send("3")
        ui.menu(WIRED_ONLY, "Choose one of the listed actions.")
        ui.send("5\r")
        ui.expect("Board IPv4 > ")
        ui.send("\x1b")
        ui.menu(WIRED_ONLY, "Cancelled. No changes made.")
        ui.send("0\r")
        ui.result()
    print("[qemu-recovery] PASS no disk, ambiguous disks, disabled actions, cancel and exit", flush=True)


def replace_byte(path, offset, expected, replacement):
    with path.open("r+b") as stream:
        stream.seek(offset)
        if stream.read(1) != expected:
            raise ValueError(f"Unexpected byte in {path.name} at {offset}")
        stream.seek(offset)
        stream.write(replacement)


def verify_disk(target, expected_data):
    path, layout = target
    primary, backup = layout.gpt()
    with path.open("rb") as stream:
        fd = stream.fileno()
        layout.validate_gpt(os.pread(fd, len(primary), 0),
                            os.pread(fd, len(backup), path.stat().st_size - len(backup)))
        for start, size, head, tail in ((ALIGN * BLOCK, BOOT_BYTES, b"B", b"E"),
                                        (layout.system_first * BLOCK, SYSTEM_BYTES, b"S", b"T")):
            last = size % CHUNK or CHUNK
            if (os.pread(fd, CHUNK, start) != head * CHUNK or
                    os.pread(fd, last, start + size - last) != tail * last):
                raise ValueError(f"Partition readback mismatch at {start}")
            check_zero(stream, start + CHUNK, start + size - last, untouched=True)
        actual = os.pread(fd, layout.data_bytes, layout.store_first * BLOCK)
        apfs_partition.validate_superblock(actual[:BLOCK], layout.data_pages)
        if actual != expected_data:
            raise ValueError("APFS Data differs from the expected extents and retained user bytes")


def verify_install(work, bios, image, target, offsets, data_bytes):
    path, layout = target
    segment, last = divmod(SYSTEM_BYTES - 1, FILE_BYTES)
    # The last Data extent and the short final System chunk both end with 'T'.
    for at, error in ((offsets["Q8B/DATA.BIN"] + data_bytes - 1, EFI_INVALID_PARAMETER),
                      (offsets[f"Q8B/SYSTEM{segment:02X}.BIN"] + last, EFI_DEVICE_ERROR)):
        replace_byte(image, at, b"T", b"!")
        with boot(work, bios, image, [target]) as ui:
            ui.menu(BLANK_DISK, "No verified QcomMacos installation")
            ui.send("4")
            ui.menu(BLANK_DISK, "Choose one of the listed actions.")
            ui.install(answer="")
            ui.menu(BLANK_DISK, "Not confirmed. No changes made.")
            ui.install()
            ui.result(error, writes=0)
        replace_byte(image, at, b"!", b"T")
    with path.open("rb") as disk:
        check_zero(disk, 0, path.stat().st_size, untouched=True)

    # The only image writes are both EFI chunks, the System head and its 4 MiB tail.
    writes = 3 * CHUNK + SYSTEM_TAIL + data_bytes + sum(map(len, layout.gpt()))
    with boot(work, bios, image, [target]) as ui:
        screen = ui.menu(BLANK_DISK, "No verified QcomMacos installation")
        if f"{layout.sector_count} sectors x {layout.sector_size} B" not in screen:
            raise ValueError("Recovery selected the wrong NVMe geometry")
        ui.install()
        ui.result(writes=writes)
    print(f"[qemu-recovery] {layout.sector_size} B installed, {writes} bytes written", flush=True)


def verify_repair(work, bios, rescue, target, initial_data):
    path, layout = target
    efi = ALIGN * BLOCK
    system_end = layout.system_first * BLOCK + SYSTEM_BYTES - 1
    # Change an existing RAW extent so reinstalling the template would lose the edit.
    retained = bytearray(initial_data)
    retained[-1] = ord("U")
    replace_byte(path, layout.log_first * BLOCK - 1, b"T", b"U")
    replace_byte(path, efi, b"B", b"!")
    replace_byte(path, system_end, b"T", b"!")
    with boot(work, bios, rescue, [target]) as ui:
        ui.menu(EFI_RESCUE, "QcomMacos installation detected")
        ui.send("3")
        ui.menu(EFI_RESCUE, "Choose one of the listed actions.")
        ui.repair()
        ui.result(EFI_DEVICE_ERROR, writes=0)
    replace_byte(path, system_end, b"!", b"T")
    with boot(work, bios, rescue, [target]) as ui:
        ui.menu(EFI_RESCUE, "Offline FAT (EFI rescue)")
        ui.send("2\r")
        ui.result(EFI_DEVICE_ERROR, writes=0)
    with boot(work, bios, rescue, [target]) as ui:
        ui.menu(EFI_RESCUE, "Offline FAT (EFI rescue)")
        ui.repair()
        ui.result(writes=CHUNK)
    verify_disk(target, retained)
    with boot(work, bios, rescue, [target]) as ui:
        ui.menu(EFI_RESCUE, "QcomMacos installation detected")
        ui.send("2\r")
        ui.result(writes=0)
    print(f"[qemu-recovery] PASS {layout.sector_size} B corruption, install, EFI-only repair and Data retention",
          flush=True)


def verify(work, loader):
    detect = runpy.run_path(str(HERE / "verify-qemu-boot-health.py"))["detect_edk2"]
    bios = str(Path(detect()).resolve(strict=True))
    targets = []
    for size in (512, BLOCK):
        # Equal Data capacity for both sector sizes, with an unaligned disk tail.
        layout = NvmeLayout(size, 17_346 * ((1 << 20) // size) + 13)
        path = work / f"nvme-{size}.img"
        sparse(path, layout.sector_count * size)
        targets.append((path, layout))
    menu = work / "menu.img"
    recovery_fat.write_image(menu, {LOADER: loader})
    verify_menu(work, bios, menu, targets)
    print("[qemu-recovery] Building sparse install and EFI rescue media", flush=True)
    full, rescue, offsets, data, data_bytes = fixture(work, loader, targets[0][1])
    verify_usb_input(work, bios, full, targets[0])
    for target in targets:
        verify_install(work, bios, full, target, offsets, data_bytes)
        verify_disk(target, data)
        verify_repair(work, bios, rescue, target, data)


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="qcom-macos-recovery-") as folder:
        verify(Path(folder), Path(sys.argv[1]).resolve(strict=True))
