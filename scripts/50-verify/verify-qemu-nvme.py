#!/usr/bin/env python3
"""在单块虚拟 NVMe 上用常驻 ESP 冷启动，核对 DarwinBoot 交权和模拟 QBH1 回执。"""
import argparse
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
from mk_esp_image import read_adreno_esp  # noqa: E402
from nvme_layout import NvmeLayout  # noqa: E402
from resident_package_policy import validate_boot_args  # noqa: E402
from ufs_layout import BLOCK  # noqa: E402

HEALTH = runpy.run_path(str(Path(__file__).with_name("verify-qemu-boot-health.py")))
# Include the board's SN530 and a disk whose log and backup GPT both
# exceed LBA 0xffffffff when addressed in 512-byte sectors.
CAPACITIES = (512_110_190_592, 1_000_204_886_016, 4_000_787_030_016)
SECTOR_SIZES = (512, 4096)


def check_esp(esp, size):
    esp.seek(0)
    bpb = esp.read(512)
    if (os.fstat(esp.fileno()).st_size != size or bpb[82:90] != b"FAT32   "
            or bpb[510:] != b"\x55\xaa" or struct.unpack_from("<H", bpb, 11)[0] != 512
            or struct.unpack_from("<I", bpb, 32)[0] * 512 != size):
        raise ValueError("Expected a 512 MiB FAT32 ESP with 512-byte sectors")


def boot_args(disk):
    names = HEALTH["q8b_files"](disk)
    if "BOOT_FAIL.CNT" in names:
        raise ValueError("Expected a fresh ESP without BOOT_FAIL.CNT")
    image = f"{disk.name}@@{HEALTH['ESP_OFFSET']}"
    payload = read_adreno_esp(image, usb_fastboot="USB.EFI" in names)
    if payload["AUTO_BOOT.FLAG"] != b"1" or not all(payload.values()):
        raise ValueError("Invalid auto boot flag or empty kernel payload")
    args = payload["BOOT_ARGS.TXT"].decode("ascii").rstrip("\r\n")
    options = dict(word.split("=", 1) for word in args.split() if "=" in word)
    validate_boot_args(args, usb_host=True, gpu_mode=4, dpu_mode=int(options.get("q8b-dpu", 0)),
                       video=options.get("q8v") == "1", nvme=True)
    return args


def verify(disk, esp, edk2, layout):
    size = layout.efi_blocks * BLOCK
    check_esp(esp, size)
    capacity = layout.sector_count * layout.sector_size
    HEALTH["size_sparse_disk"](disk, capacity)
    primary, backup = layout.gpt()
    disk.seek(capacity - len(backup))
    disk.write(backup)
    disk.seek(0)
    disk.write(primary)
    HEALTH["restore_esp"](disk, esp, size)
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
            receipt = HEALTH["health_block"](attempt, layout=layout)
            disk.seek(log_offset)
            disk.write(receipt)
            disk.flush()


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--esp", type=Path, required=True, help="512 MiB FAT32 NVMe 常驻 ESP")
    parser.add_argument("--edk2", type=Path, help="AArch64 EDK II 只读固件，默认按 common.sh 探测")
    args = parser.parse_args()
    try:
        edk2 = (args.edk2 or Path(HEALTH["detect_edk2"]())).resolve()
        if not stat.S_ISREG(args.esp.lstat().st_mode) or not edk2.is_file():
            raise ValueError("Expected regular ESP and EDK II firmware files")
        with args.esp.open("rb") as esp:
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
