#!/usr/bin/env python3
"""在同一块稀疏 NVMe 上冷启 EDK II，核对双槽交权、试启动回退和确认。"""
import argparse
import importlib
import os
from pathlib import Path
import re
import signal
import struct
import subprocess
import sys
import tempfile
import time
import zlib

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
import boot_slot_media as media
import resident_package_policy as policy
from firmware_clock import BOOT_ARGS_CAP, parse_clock_argument
from nvme_install import _digest
from nvme_layout import NvmeLayout
from stage_payload import devicetree
from test_ufs_sparse_installer import superblock
from ufs_layout import BLOCK

health = importlib.import_module("verify-qemu-boot-health")
nvme = importlib.import_module("verify-qemu-nvme")

LAYOUT = NvmeLayout(512, 17_350 * 2048 + 13)
LOG_OFFSET = LAYOUT.log_first * BLOCK
BINDING = struct.Struct("<32s32s32sQQ")
PAYLOAD = struct.Struct("<Q32s32s")
HANDOFF_BYTES = BINDING.size + 16 + PAYLOAD.size
BLANK = bytes(BLOCK)


def adt(slot, handoff=None):
    ranges = [(name, bytes(16)) for name in ("TrustCache", "RootPolicies", "GpuAddon")]
    memory = devicetree.node("memory-map", ranges)
    # Leave the handoff 4-byte aligned and put a child after it.
    properties = [("fixture", f"slot-{'AB'[slot]}".encode("ascii"))]
    if handoff is not None:
        properties.append(("q8b-slot", handoff))
    chosen = devicetree.node("chosen", properties, [memory])
    return devicetree.node("device-tree", children=[chosen])


def driver(work, clang, linker, slot):
    source = HERE.parents[1] / "firmware/loader/test_slot_driver.c"
    subprocess.run([clang, "--target=aarch64-unknown-windows", "-ffreestanding", "-fno-stack-protector",
                    "-fno-builtin", "-fshort-wchar", "-O2", "-Wall", "-Wextra", "-Werror",
                    f"-DQCOM_MACOS_TEST_SLOT={slot}", "-c", source, "-o", "driver.obj"], cwd=work, check=True)
    subprocess.run([linker, "/subsystem:efi_boot_service_driver", "/entry:efi_main", "/nodefaultlib",
                    "/opt:ref", "/timestamp:0", "/out:DarwinBoot.efi", "driver.obj"], cwd=work, check=True)
    return (work / "DarwinBoot.efi").read_bytes()


def components(slot, args, darwin):
    """Minimal Mach-O and sidecars accepted by the real slot preflight."""
    def marked(marker, header):
        return header.ljust(54, b"\0") + marker + bytes([ord("A") + slot])

    return {
        "kernel.macho": marked(b"K", struct.pack("<10I", 0xfeedfacf, 0x100000c, 2, 12, 1, 8, 0, 0, 0, 8)),
        "kernel.macho.adt": adt(slot),
        "kernel.macho.vroot": marked(b"R", struct.pack("<8sQQQ", b"VROOTB01", 1, 1, 56)),
        "kernel.macho.trustcache": marked(b"T", struct.pack("<III16xI", 1, 8, 2, 1)),
        "kernel.macho.gpuaddon": marked(b"G", struct.pack("<8sQQ", b"NGPUADD2", 0, 56)),
        "BOOT_ARGS.TXT": (args + "\n").encode("ascii"),
        "DarwinBoot.efi": darwin,
    }


def fixture(work, disk, loader):
    clang, linker, base = subprocess.check_output(
        ["bash", "-ec", 'source "$1"\ndetect_llvm_clang\ndetect_lld_link\nboot_args_for_profile data-resume',
         "bash", HERE.parent / "lib/common.sh"], text=True).splitlines()
    base = base.replace("serial=3 ", "").replace("vc-text=1", "vc-text=0")
    args = (f"{base} q8b-apfs=1 log-reserve={LAYOUT.log_reserve_mib} apfs-boot-shim=1 "
            f"{policy.graphics_args(4, 3)} q8b-usb=1 q8b-disk=auto")
    policy.validate_boot_args(args, auto=True, usb_host=True, gpu_mode=4, dpu_mode=3)
    manager = media._manager(loader)
    public = {media.LOADER: manager, "EFI/Q8B/Q8BStart.efi": manager, media.FLAG: b"1"}
    payloads = []
    for slot, name in enumerate(("SLOT0.BIN", "update.bin")):
        parts = components(slot, args, driver(work, clang, linker, slot))
        # Keep release IDs distinct from trial numbers and exercise all 64 bits.
        info = media._write_slot(work / name, parts, release=(1 << 63) + 7 + slot)
        payloads.append(PAYLOAD.pack(info["release"], media.BUILD, bytes.fromhex(info["sha256"])))
        if slot == 0:
            esp = work / "esp.img"
            result = media._write_esp(esp, info, public, BLANK)
            with esp.open("rb") as source:
                nvme.prepare_disk(disk, source, LAYOUT)
        else:
            # The production ESP builder has verified the entire inactive slot is zero.
            with (work / name).open("rb") as source:
                update = source.read(info["used_bytes"])
    offsets = {name: health.ESP_OFFSET + pos for name, pos in result["offsets"].items()}
    return args, payloads, offsets, update


def cold_boot(work, bios):
    with (work / "vars.fd").open("wb") as stream:
        stream.truncate(64 << 20)
    machine = "virt,accel=hvf:tcg" if sys.platform == "darwin" else "virt"
    command = ["qemu-system-aarch64", "-M", machine, "-cpu", "max", "-m", "1536",
               "-nodefaults", "-nic", "none", "-nographic", "-monitor", "none", "-serial", "stdio",
               "-no-reboot", "-drive", f"if=pflash,format=raw,readonly=on,file={bios.replace(',', ',,')}",
               "-drive", "if=pflash,format=raw,file=vars.fd",
               "-drive", "if=none,id=ssd,format=raw,file=ssd.img",
               "-device", "nvme,drive=ssd,serial=Q8BTEST0,bootindex=1,logical_block_size=512,physical_block_size=512"]
    try:
        result = subprocess.run(command, cwd=work, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, timeout=180, check=True)
    except (subprocess.TimeoutExpired, subprocess.CalledProcessError) as exc:
        raise RuntimeError((exc.stdout or b"")[-1800:].decode(errors="replace")) from exc
    text = re.sub(r"\x1b\[[0-9;?=]*[a-zA-Z]", "", result.stdout.decode(errors="replace"))
    text = text.replace("\r", "").replace("\n", "")
    match = re.search(r"Q8B slot driver ([AB])Q8B slot ADT([0-9a-f]+)Q8B slot args (.*?)Q8B slot complete", text)
    if not match or text.count("Q8B slot driver ") != 1:
        raise ValueError(f"Expected one DarwinBoot handoff\n{text[-1800:]}")
    return match[1], bytes.fromhex(match[2]), match[3]


def checked(data):
    return data + struct.pack("<I", zlib.crc32(data))


def check_slot_args(installed, actual, *, nsid, attempt):
    # The slot driver echoes only the command line. Bind it to the fixture's
    # disk and validate the packed sample without an independent RTC log.
    policy.validate_storage_args(installed, auto=True)
    selected = health.storage_args(installed, nvme=nsid is not None)
    namespace = health.namespace_argument(nsid) if nsid is not None else ""
    pattern = (re.escape(selected) + r"(?: (q8b-rtc=\S+))?"
               + re.escape(namespace) + r" q8b-boot=0x([0-9a-f]{16})")
    match = re.fullmatch(pattern, actual)
    if not match or len(actual) >= BOOT_ARGS_CAP:
        raise ValueError("Wrong slot storage or handoff arguments")
    if match[1] and parse_clock_argument(match[1]) is None:
        raise ValueError("Invalid slot firmware time")
    boot_id = int(match[2], 16)
    if not boot_id or (attempt and boot_id != attempt):
        raise ValueError("Wrong slot boot attempt")


def receipt(handoff, *, health_only=False, ready_only=False, different_boot=False):
    """Simulate userspace using the trial actually observed by the EFI driver."""
    attempt, = struct.unpack_from("<Q", handoff, BINDING.size + 8)
    block = health.health_block(attempt, layout=LAYOUT)
    if health_only:
        return block
    boot_id, = struct.unpack_from("<Q", block, 16)
    ready = checked(handoff + struct.pack("<Q4s", boot_id + int(different_boot), b"QBR1"))
    if ready_only:
        block = bytearray(BLOCK)
    block[512:512 + len(ready)] = ready
    return block


class Slots:
    def __init__(self, work, disk, loader):
        self.work, self.disk = work, disk
        self.bios = str(Path(health.detect_edk2()).resolve(strict=True))
        with tempfile.TemporaryDirectory(dir=work, prefix="esp-") as folder:
            self.args, self.payloads, self.offsets, self.update = fixture(Path(folder), disk, loader)
        # QCOM_MACOS_NVME_EMULATION accepts this System marker. Data uses a checksummed NXSB.
        self.write(LAYOUT.system_first * BLOCK, b"S" * BLOCK)
        self.write(LAYOUT.store_first * BLOCK, superblock(LAYOUT.data_pages))
        self.binding = None
        self.pages = [BLANK, BLANK]

    def write(self, offset, data):
        if os.pwrite(self.disk.fileno(), data, offset) != len(data):
            raise OSError(f"Short fixture write at {offset}")
        os.fsync(self.disk.fileno())

    def check_pages(self):
        for name, expected in zip(media.STATES, self.pages):
            actual = os.pread(self.disk.fileno(), BLOCK, self.offsets[name])
            if len(actual) != BLOCK:
                raise OSError(f"Short read of {name}")
            if actual != expected:
                pos = next(i for i in range(BLOCK) if actual[i] != expected[i])
                raise ValueError(f"{name} mismatch at byte {pos}: expected {expected[pos]}, got {actual[pos]}")

    def page(self, generation, *, stable=0, remaining=None):
        """Encode the expected full 4 KiB QBS1 page, including reserved bytes."""
        candidate = 2 if remaining is None else 1
        attempt = generation if remaining in (0, 1, 2) else 0
        second = self.payloads[1] if stable == 1 or candidate == 1 else bytes(PAYLOAD.size)
        head = struct.pack("<4sIQQ", b"QBS1", 1, generation, attempt)
        tail = struct.pack("<IIII", stable, candidate, remaining or 0, 0)
        body = head + self.binding + self.payloads[0] + second + tail
        return checked(body.ljust(BLOCK - 4, b"\0"))

    def stage(self, index, generation):
        # Offline challenge: keep the previous stable page and publish one
        # pending page only after the full inactive payload has been read back.
        offset = self.offsets[media.SLOTS[1]]
        self.disk.seek(offset)
        if bytes.fromhex(_digest(self.disk, media.SLOT_BYTES)) != self.payloads[1][-32:]:
            raise ValueError("Inactive slot readback failed")
        self.pages[index] = self.page(generation, remaining=3)
        self.write(self.offsets[media.STATES[index]], self.pages[index])
        self.check_pages()

    def boot(self, slot, attempt=0, log=BLANK):
        self.write(LOG_OFFSET, log)
        start = time.monotonic()
        label, tree, args = cold_boot(self.work, self.bios)
        if label != "AB"[slot]:
            raise ValueError(f"Wrong EFI driver {label}, expected {'AB'[slot]}")
        check_slot_args(self.args, args, nsid=1, attempt=attempt)
        if os.pread(self.disk.fileno(), BLOCK, LOG_OFFSET) != log:
            raise ValueError("EFI changed the receipt block")
        offset = adt(slot, bytes(HANDOFF_BYTES)).index(b"q8b-slot\0") + 36
        handoff = tree[offset:offset + HANDOFF_BYTES]
        if self.binding is None:
            self.binding = handoff[:BINDING.size]
            device, disk, build, install, first = BINDING.unpack(self.binding)
            if not any(device) or not any(disk) or build != media.BUILD or not install or first != LAYOUT.log_first:
                raise ValueError("Invalid initial slot binding")
            self.pages = [self.page(1)] * 2
        expected = self.binding + struct.pack("<QQ", slot, attempt) + self.payloads[slot]
        if tree != adt(slot, expected):
            raise ValueError("Unexpected /chosen/q8b-slot or damaged ADT")
        self.check_pages()
        generations = [struct.unpack_from("<Q", page, 8)[0] for page in self.pages]
        print(f"[qemu-slots] driver={label} trial={attempt} QBS1={generations} "
              f"{time.monotonic() - start:.1f}s", flush=True)
        return handoff

    def verify(self):
        self.check_pages()
        self.boot(0)
        self.write(self.offsets[media.SLOTS[1]], self.update)
        self.stage(1, 2)
        self.pages[0] = self.page(3, remaining=2)
        first = self.boot(1, 3)
        self.pages[1] = self.page(4, remaining=1)
        second = self.boot(1, 4, receipt(first, health_only=True))
        self.pages[0] = self.page(5, remaining=0)
        third = self.boot(1, 5, receipt(second, ready_only=True))
        self.pages[1] = self.page(6)
        self.boot(0, log=receipt(third, different_boot=True))

        # Reuse the very same B bytes after rollback; stage checks all 192 MiB.
        self.stage(0, 7)
        self.pages[1] = self.page(8, remaining=2)
        trial = self.boot(1, 8)
        self.pages[0] = self.page(9, stable=1)
        self.boot(1, log=receipt(trial))
        self.boot(1)
        print("[qemu-slots] PASS 8 cold boots, initial binding, three unconfirmed trials, "
              "rollback to A, QBH1 + QBR1 promotion and persistent B", flush=True)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("loader", type=Path, help="QcomMacosSlotStartTest.efi")
    loader = parser.parse_args().loader.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="qcom-macos-slots-") as temp:
        with (Path(temp) / "ssd.img").open("x+b") as disk:
            Slots(Path(temp), disk, loader).verify()
