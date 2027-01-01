#!/usr/bin/env python3
"""核对 NVMe 单盘冷启动、DarwinBoot 交权、模拟 QBH1 回执及双盘启动选择。"""
import argparse
import hashlib
import os
from pathlib import Path
import runpy
import signal
import stat
import struct
import subprocess
import sys
import tempfile

if __name__ == "__main__":
    sys.dont_write_bytecode = True
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from nvme_layout import NvmeLayout  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import BLOCK  # noqa: E402

HEALTH = runpy.run_path(str(Path(__file__).with_name("verify-qemu-boot-health.py")))
# Include the board's SN530 and a disk whose log and backup GPT both
# exceed LBA 0xffffffff when addressed in 512-byte sectors.
CAPACITIES = (512_110_190_592, 1_000_204_886_016, 4_000_787_030_016)
SECTOR_SIZES = (512, 4096)


def boot_args(disk):
    return HEALTH["boot_args"](disk, nvme=True)


def prepare_disk(disk, esp, layout):
    size = layout.efi_blocks * BLOCK
    HEALTH["check_esp"](esp, size)
    capacity = layout.sector_count * layout.sector_size
    HEALTH["size_sparse_disk"](disk, capacity)
    primary, backup = layout.gpt()
    disk.seek(capacity - len(backup))
    disk.write(backup)
    disk.seek(0)
    disk.write(primary)
    HEALTH["restore_esp"](disk, esp, size)
    return primary, backup


def verify_recovery_guard(disk, edk2, layout):
    """A running installation must survive an automatic boot of an old ESP."""
    offset = (layout.store_first - 1) * BLOCK
    before = HEALTH["read_file"](disk, "BOOT_FAIL.CNT")
    for phase in (1, 2):
        for report in HEALTH["reports"](disk):
            HEALTH["fat"](disk, "mdel", HEALTH["Q8B"] + report)
        # Even a fragment with only the first sector intact must stop boot.
        page = struct.pack("<8sII", b"Q8BREC01", 1, phase).ljust(BLOCK, b"\0")
        disk.seek(offset)
        disk.write(page)
        disk.flush()
        HEALTH["run_qemu"](disk, edk2, True, nvme=layout)
        disk.seek(offset)
        if disk.read(BLOCK) != page or HEALTH["read_file"](disk, "BOOT_FAIL.CNT") != before:
            raise ValueError("Recovery guard or boot counter changed before FINISH")
        report = HEALTH["read_file"](disk, HEALTH["USB"])
        if b"USB Fastboot: FASTBOOT_RECOVERY_PENDING" not in report or b"stage=recovery" not in report:
            raise ValueError("Pending recovery was not directed to rescue")
    disk.seek(offset)
    disk.write(bytes(BLOCK))
    disk.flush()
    print(f"[qemu-nvme] PASS {layout.sector_size} B PREPARED/READY preserved, no attempt charged", flush=True)


def verify(disk, esp, edk2, layout):
    primary, backup = prepare_disk(disk, esp, layout)
    args = boot_args(disk)

    attempts = []
    receipt = bytes(BLOCK)
    log_offset = layout.log_first * BLOCK
    # Boot 2 must clear the previous failure before recording the new attempt.
    # Boot 3 sees the identical block, now stale, and must advance the count.
    for count, accepted in ((0, False), (0, True), (1, False)):
        attempt = HEALTH["boot"](disk, edk2, args, attempts, count, accepted=accepted, nvme=layout)
        disk.seek(0)
        main = disk.read(len(primary))
        disk.seek(-len(backup), os.SEEK_END)
        layout.validate_gpt(main, disk.read(len(backup)))
        disk.seek(log_offset)
        if disk.read(BLOCK) != receipt:
            raise ValueError("EFI changed the NVMe boot log")
        if len(attempts) == 1:
            if layout.sector_count * layout.sector_size == CAPACITIES[0]:
                verify_recovery_guard(disk, edk2, layout)
            receipt = HEALTH["health_block"](attempt, layout=layout)
            disk.seek(log_offset)
            disk.write(receipt)
            disk.flush()


def boot_state(disk, layout):
    """Hash the complete ESP and health block of the disk that should stay idle."""
    disk.seek(HEALTH["ESP_OFFSET"])
    digest = hashlib.sha256()
    remaining = layout.efi_blocks * BLOCK
    while remaining:
        data = disk.read(min(remaining, 4 << 20))
        if not data:
            raise ValueError("Truncated peer ESP")
        digest.update(data)
        remaining -= len(data)
    disk.seek(layout.log_first * BLOCK)
    digest.update(disk.read(BLOCK))
    return digest.digest()


def verify_pair(esp, edk2):
    # Both drives carry the same partition GUIDs and the same ESP, just as
    # on Q8B. Only the loaded image's device path identifies the boot drive.
    layout = NvmeLayout(512, CAPACITIES[0] // 512)
    with tempfile.TemporaryDirectory(prefix="qemu-boot-pair-") as temp:
        with (Path(temp) / "fixed.img").open("x+b") as fixed, (Path(temp) / "ssd.img").open("x+b") as ssd:
            prepare_disk(ssd, esp, layout)
            HEALTH["write_gpt"](fixed, FULL.efi_blocks * BLOCK)
            HEALTH["restore_esp"](fixed, esp, FULL.efi_blocks * BLOCK)
            args = boot_args(ssd)
            if args != HEALTH["boot_args"](fixed) or boot_state(ssd, layout) != boot_state(fixed, FULL):
                raise ValueError("Expected one universal ESP on both drives")
            for disk, controller, peer, peer_layout in ((fixed, None, ssd, layout), (ssd, layout, fixed, FULL)):
                before = boot_state(peer, peer_layout)
                HEALTH["boot"](disk, edk2, args, [], 0, nvme=controller, peer=peer)
                if boot_state(peer, peer_layout) != before:
                    raise ValueError("Booting one drive changed its peer's ESP or health block")
    print("[qemu-boot-pair] PASS  同一 ESP，双盘分别优先启动，另一盘的 ESP 及回执摘要一致", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--esp", type=Path, required=True, help="512 MiB FAT32 常驻 ESP")
    parser.add_argument("--with-ufs", action="store_true", help="同时挂载固定布局盘和 NVMe，交换启动顺序")
    parser.add_argument("--edk2", type=Path, help="AArch64 EDK II 只读固件，默认按 common.sh 探测")
    args = parser.parse_args()
    try:
        edk2 = (args.edk2 or Path(HEALTH["detect_edk2"]())).resolve()
        if not stat.S_ISREG(args.esp.lstat().st_mode) or not edk2.is_file():
            raise ValueError("Expected regular ESP and EDK II firmware files")
        with args.esp.open("rb") as esp:
            if args.with_ufs:
                verify_pair(esp, edk2)
            for capacity in CAPACITIES:
                for sector in SECTOR_SIZES:
                    layout = NvmeLayout(sector, capacity // sector)
                    print(f"[qemu-nvme] bytes={capacity} bps={sector} last={layout.sector_count - 1} "
                          f"log4k={layout.log_first}", flush=True)
                    with tempfile.TemporaryDirectory(prefix="qemu-nvme-") as temp:
                        with (Path(temp) / "disk.img").open("x+b") as disk:
                            verify(disk, esp, edk2, layout)
    except (OSError, ValueError, RuntimeError, SystemExit, subprocess.SubprocessError) as exc:
        print(f"[qemu-nvme] FAIL  {exc}", file=sys.stderr)
        return 1
    geometries = len(CAPACITIES) * len(SECTOR_SIZES)
    print(f"[qemu-nvme] PASS  单盘 NVMe，{geometries} 组几何、{geometries * 3} 次 DarwinBoot 交权，"
          "第二轮接受模拟 QBH1 并清零，第三轮拒绝重放。"
          "System/Data 为空，Q8B PCIe、XNU 接管和 APFS 持久化需实机验证。")
    return 0


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    raise SystemExit(main())
