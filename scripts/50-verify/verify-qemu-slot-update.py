#!/usr/bin/env python3
"""从只读 Recovery 盘更新已绑定的 J3，确认 B 后手动切回 A。"""
import argparse
from contextlib import contextmanager
from hashlib import sha256
import importlib
import os
from pathlib import Path
import signal
import struct
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
import boot_slot_media as media
from nvme_install import _digest
from recovery_fat import write_image
from recovery_media import BOOT_BYTES, CHUNK, HEADER, INDEX_BYTES, LOADER, REPAIR, SLOT_INDEX, SYSTEM_BYTES
from test_recovery_usb import flip
from ufs_layout import BLOCK, LAYOUT_VERSION

slots = importlib.import_module("verify-qemu-slots")
recovery = importlib.import_module("verify-qemu-recovery")
SYSTEM = slots.LAYOUT.system_first * BLOCK
TAIL = SYSTEM + SYSTEM_BYTES - recovery.SYSTEM_TAIL


def prepare_rescue(state, loader, image):
    """Use the same sparse System as Recovery and an unbound B release ESP."""
    head, tail = b"S" * CHUNK, b"T" * recovery.SYSTEM_TAIL
    state.write(SYSTEM, head)
    state.write(TAIL, tail)
    recovery.check_zero(state.disk, SYSTEM + CHUNK, TAIL, untouched=True)
    system_index = (sha256(head).digest() + sha256(bytes(CHUNK)).digest() * (INDEX_BYTES // 32 - 2)
                    + sha256(tail).digest())

    release, _, digest = slots.PAYLOAD.unpack(state.payloads[1])
    with tempfile.TemporaryDirectory(dir=state.work, prefix="release-") as folder:
        # The test DarwinBoot driver accepts a 56-byte fixture kernel. Package
        # that exact slot, including its zero tail, on two independent FAT chains.
        update = Path(folder) / "UPDATE.BIN"
        with update.open("xb") as stream:
            stream.write(state.update)
            stream.truncate(media.SLOT_BYTES)
        boot = Path(folder) / "boot.img"
        with boot.open("x+b") as stream, update.open("rb") as source:
            state.disk.seek(slots.health.ESP_OFFSET)
            _digest(state.disk, BOOT_BYTES, output=stream)
            stream.seek(state.offsets[media.SLOTS[0]] - slots.health.ESP_OFFSET)
            if _digest(source, media.SLOT_BYTES, output=stream) != digest.hex():
                raise ValueError("Unexpected update payload")
            stream.seek(0)
            boot_index = b"".join(sha256(chunk).digest() for chunk in iter(lambda: stream.read(CHUNK), b""))
        boot_pin = sha256(boot_index).digest()
        index = SLOT_INDEX.pack(b"Q8BUPD01", release, digest, boot_pin)
        header = HEADER.pack(b"Q8BMED02", LAYOUT_VERSION, REPAIR, SYSTEM_BYTES, BOOT_BYTES, 0, 0, 0,
                             sha256(system_index).digest(), boot_pin, sha256().digest())
        offsets = write_image(image, {
            LOADER: loader, "Q8B/BOOT.IMG": boot, "Q8B/BOOT.IDX": boot_index,
            "Q8B/SYSTEM.IDX": system_index, "Q8B/MEDIA.BIN": header + sha256(header + sha256(index).digest()).digest(),
            "Q8B/UPDATE.BIN": update, "Q8B/SLOTS.IDX": index,
        })["offsets"]
    with image.open("rb") as stream:
        directories = stream.read(offsets[LOADER])
        short_name = b"SLOTS   IDX"
        if directories.count(short_name) != 1:
            raise ValueError("Expected one slot index directory entry")
        directory_entry = directories.index(short_name)
        stream.seek(offsets["Q8B/UPDATE.BIN"])
        if _digest(stream, media.SLOT_BYTES) != digest.hex():
            raise ValueError("Recovery UPDATE.BIN readback failed")
    return offsets, directory_entry


def protected_ranges(state):
    """Cover the entire disk except B, the two checked pages and the receipt."""
    disk = state.disk
    capacity = slots.LAYOUT.sector_count * slots.LAYOUT.sector_size
    if os.fstat(disk.fileno()).st_size != capacity:
        raise ValueError("J3 capacity changed")
    recovery.check_zero(disk, SYSTEM + CHUNK, TAIL, untouched=True)
    start = 0
    digests = []
    for offset, size in ((state.offsets[media.SLOTS[1]], media.SLOT_BYTES),
                         (state.offsets[media.STATES[0]], BLOCK),
                         (state.offsets[media.STATES[1]], BLOCK),
                         (SYSTEM + CHUNK, TAIL - SYSTEM - CHUNK),
                         (slots.LOG_OFFSET, BLOCK), (capacity, 0)):
        if offset < start:
            raise ValueError("Unexpected slot or partition order")
        disk.seek(start)
        digests.append(_digest(disk, offset - start))
        start = offset + size
    return digests


@contextmanager
def rescue_boot(state, image, *, actions, writes, damaged=False):
    # The PCI path is part of QBS1. Enumerate NVMe first as in slots.cold_boot,
    # but give the read-only external drive first priority in the boot list.
    work = state.work
    recovery.sparse(work / "vars.fd", 64 << 20)
    machine = "virt,accel=hvf:tcg" if sys.platform == "darwin" else "virt"
    sector = slots.LAYOUT.sector_size
    argv = ["qemu-system-aarch64", "-M", machine, "-cpu", "max", "-m", "1536",
            "-nodefaults", "-nic", "none", "-nographic", "-monitor", "none",
            "-qmp", "unix:monitor.sock,server=on,wait=off", "-serial", "stdio", "-no-reboot",
            "-drive", f"if=pflash,format=raw,readonly=on,file={state.bios.replace(',', ',,')}",
            "-drive", "if=pflash,format=raw,file=vars.fd",
            "-drive", "if=none,id=ssd0,format=raw,file=ssd.img",
            "-device", f"nvme,drive=ssd0,serial=Q8BTEST0,bootindex=2,"
                       f"logical_block_size={sector},physical_block_size={sector}",
            "-drive", f"if=none,id=fat,format=raw,readonly=on,file={image.name}",
            "-device", "virtio-blk-pci,drive=fat,bootindex=1"]
    with subprocess.Popen(argv, cwd=work, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.STDOUT) as vm:
        ui = recovery.Console(vm)
        try:
            ui.expect("Q8B Recovery started")
            notice = "Invalid Recovery files" if damaged else "Offline FAT (EFI rescue)"
            menu = ui.menu(recovery.NO_TARGET if damaged else recovery.EFI_RESCUE, notice)
            enabled = "".join(key for key in "UR" if f"[{key}] " in menu)
            if enabled != actions or "QcomMacos installation detected" not in menu:
                raise ValueError(f"Expected rescue actions {actions!r}, got {menu!r}")
            yield ui
            recovery.verify_writes(work, [(Path(state.disk.name), slots.LAYOUT)], writes)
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


def maintain(state, image, word, active, target, *, status=0, writes):
    with rescue_boot(state, image, actions=word[0], writes=writes) as ui:
        ui.send(word[0] + "\r")
        ui.expect(f"Boot version {active} -> {target}")
        ui.expect("Type J3 > ")
        ui.send("J3\r")
        ui.expect(f"Type {word} > ")
        ui.send(word + "\r")
        ui.result(status)
    print(f"[qemu-slot-update] {word} {active} -> {target} status={status} writes={writes}", flush=True)


def reverted_page(state):
    # A manual revert retains the confirmed B descriptor for a later switch.
    page = bytearray(state.page(5)[:-4])
    start = struct.calcsize("<4sIQQ") + slots.BINDING.size + slots.PAYLOAD.size
    page[start:start + slots.PAYLOAD.size] = state.payloads[1]
    return slots.checked(page)


def verify(state, loader):
    image = state.work / "rescue.img"
    offsets, directory_entry = prepare_rescue(state, loader, image)
    index = offsets["Q8B/SLOTS.IDX"]
    original = protected_ranges(state)
    a, _, _ = slots.PAYLOAD.unpack(state.payloads[0])
    b, _, update_digest = slots.PAYLOAD.unpack(state.payloads[1])
    state.check_pages()
    state.boot(0)

    def check_disk(*, updated, log=slots.BLANK):
        state.check_pages()
        if protected_ranges(state) != original or os.pread(state.disk.fileno(), BLOCK, slots.LOG_OFFSET) != log:
            raise ValueError("Recovery changed protected disk contents or the boot receipt")
        start = state.offsets[media.SLOTS[1]]
        if updated:
            state.disk.seek(start)
            if _digest(state.disk, media.SLOT_BYTES) != update_digest.hex():
                raise ValueError("SLOT1.BIN differs from the verified update")
        else:
            recovery.check_zero(state.disk, start, start + media.SLOT_BYTES)

    # Losing the index or changing its version/digest must not enable an EFI
    # repair that omits hardware preflight, even on a valid installed disk.
    for offset in (directory_entry, index + 15, index + 16):
        with flip(image, offset), rescue_boot(state, image, actions="", writes=0, damaged=True) as ui:
            ui.send("4")
            ui.menu(recovery.NO_TARGET, "Choose one of the listed actions.")
            ui.send("0\r")
            ui.result()
        check_disk(updated=False)
    # Both startup managers live outside the mutable slot extents. The
    # external checker must detect even one damaged byte in a public file.
    with flip(Path(state.disk.name), state.offsets[media.LOADER] + 16):
        with rescue_boot(state, image, actions="U", writes=0) as ui:
            ui.send("2\r")
            ui.result(recovery.EFI_DEVICE_ERROR, writes=0)
    check_disk(updated=False)
    with rescue_boot(state, image, actions="U", writes=0) as ui:
        ui.send("2\r")
        ui.result(writes=0)
    check_disk(updated=False)
    with flip(image, offsets["Q8B/UPDATE.BIN"] + media.SLOT_BYTES - 1):
        maintain(state, image, "UPDATE", a, b, status=recovery.EFI_INVALID_PARAMETER, writes=0)
    check_disk(updated=False)

    maintain(state, image, "UPDATE", a, b, writes=media.SLOT_BYTES + BLOCK)
    state.pages[1] = state.page(2, remaining=3)
    check_disk(updated=True)
    with rescue_boot(state, image, actions="", writes=0) as ui:
        for key in "UR":
            ui.send(key)
            ui.menu(recovery.EFI_RESCUE, "Choose one of the listed actions.")
        ui.send("0\r")
        ui.result()
    check_disk(updated=True)
    print("[qemu-slot-update] pending B: UPDATE and REVERT disabled, writes=0", flush=True)

    state.pages[0] = state.page(3, remaining=2)
    trial = state.boot(1, 3)
    receipt = slots.receipt(trial)
    state.pages[1] = state.page(4, stable=1)
    state.boot(1, log=receipt)
    check_disk(updated=True, log=receipt)

    with flip(Path(state.disk.name), state.offsets[media.SLOTS[0]] + 16):
        with rescue_boot(state, image, actions="R", writes=0) as ui:
            ui.send("2\r")
            ui.result(recovery.EFI_DEVICE_ERROR, writes=0)
    check_disk(updated=True, log=receipt)
    maintain(state, image, "REVERT", b, a, writes=BLOCK)
    state.pages[0] = reverted_page(state)
    check_disk(updated=True, log=receipt)
    state.boot(0, log=receipt)
    check_disk(updated=True, log=receipt)
    print("[qemu-slot-update] PASS zero-write rejection, external B update, bound QBH1 + QBR1 "
          "promotion and manual revert to A", flush=True)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recovery", type=Path, help="QcomMacosRecoveryTest.efi")
    parser.add_argument("manager", type=Path, help="QcomMacosSlotStartTest.efi")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="qcom-macos-slot-update-") as folder:
        work = Path(folder)
        with (work / "ssd.img").open("x+b", buffering=0) as disk:
            verify(slots.Slots(work, disk, args.manager.resolve(strict=True)), args.recovery.resolve(strict=True))
