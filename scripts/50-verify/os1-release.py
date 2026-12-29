#!/usr/bin/env python3
"""只读核验 OS-1 独立 M5 USB、DPU3、VPU 发布包。"""
import argparse
import gzip
import hashlib
import io
import json
from pathlib import Path
import re
import runpy
import stat
import struct
import sys
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "scripts/lib"))
import m4_standalone as m4  # noqa: E402
import mk_edl_bundle as edl  # noqa: E402
import mk_esp_image as esp  # noqa: E402

CONFIG = ROOT / "configs/q8b_macos27_edl_m5_defconfig"
PROFILE = dict(usb_host=True, dpu_mode=3, video=True)
USB_BLOBS = runpy.run_path(str(ROOT / "scripts/10-firmware/usb-fastboot.py"))["BLOBS"]
SECTOR = 4096
ROOT_SECTORS = 4_297_728  # SHNGROOT v2, specs/tla/UfsPartitionSafety.tla
FILES = ("LICENSE.lz4", "gpt_main0.bin", "gpt_backup0.bin", "zero_4k.bin", "rawprogram0.xml",
         "patch0.xml", "flash-edl.sh", "flash-fastboot.sh", "esp.img", "userdata-root.img")


def snapshot(release):
    # Only open known regular files. A release can be replaced while hashing the large root image.
    result = {}
    for name in ("build-info.json", "SHA256SUMS", *FILES):
        entry = (release / name).lstat()
        if not stat.S_ISREG(entry.st_mode):
            raise ValueError(f"{name} 必须是包内独立普通文件")
        result[name] = (entry.st_dev, entry.st_ino, entry.st_size, entry.st_mtime_ns, entry.st_ctime_ns)
    return result


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("build-info.json 存在重复字段")
    return obj


def read_manifest(release):
    info = json.loads((release / "build-info.json").read_bytes(), object_pairs_hook=unique_object)
    hashes = info["sha256"]
    if (not isinstance(hashes, dict) or hashes.keys() != set(FILES)
            or any(not re.fullmatch("[0-9a-f]{64}", digest) for digest in hashes.values())):
        raise ValueError("build-info.json 必须包含指定的 10 项 SHA-256")
    lines = (release / "SHA256SUMS").read_text(encoding="ascii").splitlines()
    if sorted(lines) != sorted(f"{hashes[name]}  {name}" for name in FILES):
        raise ValueError("SHA256SUMS 与 build-info.json 的 10 项 SHA-256 不一致")
    return info


def check_fields(record, section, **expected):
    for key, value in expected.items():
        if type(record.get(key)) is not type(value) or record[key] != value:
            raise ValueError(f"build-info.json {section}{key} 与固定安装计划不符")


class PlanXML(dict):
    """Capture the packager's (directory / name).write_text(...) entirely in memory."""

    def __truediv__(self, name):
        def write_text(text, *, encoding):
            self[name] = text.encode(encoding)
        return SimpleNamespace(write_text=write_text)


def install_plan(cfg, info):
    # Never take the reference geometry or the amount written from the release itself.
    total = int(cfg["Q8B_LUN0_TOTAL_SECTORS"])
    efi_first = int(cfg["Q8B_EFI_FIRST_LBA"])
    efi_last = int(cfg["Q8B_EFI_LAST_LBA"])
    efi_sectors = efi_last - efi_first + 1
    ud_first = int(cfg["Q8B_USERDATA_FIRST_LBA"])
    ud_last = int(cfg["Q8B_USERDATA_LAST_LBA"])
    target = edl.release_target(cfg, usb_fastboot=True, **PROFILE)
    check_fields(info, "", target=target, layout="standalone", boot_mode="auto", boot_profile="m5-init",
                 usb_fastboot=True, userdata_linked=False, lun=0, sector_size=SECTOR, total_sectors=total)
    efi, userdata = info["partitions"]
    check_fields(efi, "efi.", label="efi", first_lba=efi_first, last_lba=efi_last, sectors=efi_sectors)
    check_fields(userdata, "userdata.", label="userdata", first_lba=ud_first, last_lba=ud_last,
                 image_sectors=ROOT_SECTORS)
    check_fields(info["m3b"], "m3b.", data_pages=2_621_440, log_reserve_mib=1024, store_first_lba=28_362_415)
    if ud_first + ROOT_SECTORS + 1024 > info["m3b"]["store_first_lba"]:
        raise ValueError("SHNGROOT 和 4 MiB 隔离带越过 SHNGDATA 起点")
    if "m4" in info:
        raise ValueError("M5 独立包混入 m4 配置")
    check_fields(info["m5"], "m5.", gpu_mode=m4.RESIDENT_PROFILES["m5-init"], memory_mib=m4.M5_MEMORY_MIB,
                 addon_files=len(m4.NATIVE_FILES), **PROFILE)

    primary, backup = edl.build_gpt_4k(total, efi_first, efi_last, ud_first, ud_last)
    xml = PlanXML()
    edl.write_rawprogram_and_patch(xml, SECTOR, total, efi_first, efi_sectors, ud_first, ROOT_SECTORS,
                                   int(cfg["Q8B_BOOTLOG_BLOCKS"]), int(cfg["Q8B_EARLYLOG_START_LBA"]))
    # Exact templates cover all operations, including order, offsets, dynamic disk expressions and CRCs.
    return {**xml, "gpt_main0.bin": primary, "gpt_backup0.bin": backup, "zero_4k.bin": bytes(SECTOR),
            "flash-edl.sh": edl.FLASH_EDL_SH.encode(), "flash-fastboot.sh": edl.FLASH_FASTBOOT_SH.encode()}


def verify_files(release, hashes, plan):
    for name in FILES:
        digest = esp.sha256_file(release / name)
        if digest != hashes[name]:
            raise ValueError(f"{name} SHA-256 不匹配")
        if name in plan and digest != hashlib.sha256(plan[name]).hexdigest():
            raise ValueError(f"{name} 与固定 LUN0 4K 安装计划不符")


def verify_root(path):
    if path.stat().st_size != ROOT_SECTORS * SECTOR:
        raise ValueError("userdata-root.img 长度与 SHNGROOT 固定写入范围不符")
    with path.open("rb") as stream:
        header = stream.read(SECTOR)
    magic, version, count, size = struct.unpack_from("<8sIIQ", header)
    if (magic != b"SHNGROOT" or version != 2 or not 1 <= count <= 8
            or size != ROOT_SECTORS * SECTOR
            or hashlib.sha256(header[:-32]).digest() != header[-32:]):
        raise ValueError("userdata-root.img 的 SHNGROOT v2 头校验失败")


def verify_boot(image, info, mib):
    with image.open("rb") as stream:
        bpb = stream.read(512)
    if (bpb[82:90] != b"FAT32   " or bpb[510:512] != b"\x55\xaa"
            or struct.unpack_from("<I", bpb, 32)[0] * 512 != mib << 20):
        raise ValueError("esp.img FAT32 容量或签名不符")
    meta = dict(info, mib=mib, bytes=mib << 20, sectors_4k=(mib << 20) // SECTOR)
    payload = edl.validate_m5_esp(image, meta, **PROFILE)

    def read(name):
        return esp.run_mtools(["mcopy", "-i", str(image), f"::/EFI/{name}", "-"], binary=True)

    def read_efi(name, marker):
        data = read(name)
        # Match the PE32+ AArch64 check in build-uefi-apps.sh.
        pe = int.from_bytes(data[60:64], "little")
        if (not data.startswith(b"MZ") or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\xaa"
                or data[pe + 24:pe + 26] != b"\x0b\x02" or marker not in data):
            raise ValueError(f"ESP {name} 的 AArch64 引导镜像或标识不符")
        return data

    # Include hidden files as well. The firmware probes flags by path.
    listing = esp.run_mtools(["mdir", "-a", "-b", "-i", str(image), "::/EFI/Q8B/"])
    names = [line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()]
    if "BOOT_FAIL.CNT" in names:
        raise ValueError("发布包含已有启动计数 BOOT_FAIL.CNT")
    if [n for n in names if n.endswith(".FLAG") or n == "FBBOOT.LZ4"] != ["AUTO_BOOT.FLAG"]:
        raise ValueError("ESP 存在额外的单次启动请求")
    start = read_efi("Q8B/Q8BStart.efi", "[Q8BStart]".encode("utf-16le"))
    if read("BOOT/BOOTAA64.EFI") != start:
        raise ValueError("BOOTAA64.EFI 与 Q8BStart.efi 不匹配")
    health = b"BootHealth: accepted" in start
    if health != (b"q8b-boot\0" in payload["kernel.macho"]):
        raise ValueError("Q8BStart 与内核的启动回执协议不匹配")
    read_efi("Q8B/Q8BFastboot.efi", "[Q8BFastboot]".encode("utf-16le"))
    read_efi("UniXNU/Drivers/DarwinBoot.efi", b"DARWINBOOT")
    for name, (_, digest) in USB_BLOBS.items():
        if hashlib.sha256(read(f"Q8B/{name}")).hexdigest() != digest:
            raise ValueError(f"ESP {name} 与 USB Fastboot 锁定的 SHA-256 不符")
    with gzip.GzipFile(fileobj=io.BytesIO(read("Q8B/usb.cpio.gz"))) as archive:
        contents = archive.read((16 << 20) + 1)
        if len(contents) > 16 << 20 or not contents.startswith(b"070701"):
            raise ValueError("ESP USB Fastboot initramfs 缺少 newc 头")
        if health and b"cannot clear standalone boot counter" not in contents:
            raise ValueError("USB Fastboot 缺少常驻启动计数恢复命令")
    return health


def verify_release(release):
    before = snapshot(release)
    cfg = esp.image_config(CONFIG, PROFILE["dpu_mode"])
    info = read_manifest(release)
    plan = install_plan(cfg, info)
    verify_root(release / "userdata-root.img")
    mib = int(cfg["Q8B_ESP_SIZE_MIB"])
    if (release / "esp.img").stat().st_size != mib << 20:
        raise ValueError("esp.img 长度与 EFI 分区不符")
    verify_files(release, info["sha256"], plan)
    health = verify_boot(release / "esp.img", info, mib)
    if before != snapshot(release):
        raise ValueError("核验期间发布文件发生变化")
    return info, health


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", required=True, type=Path, metavar="DIR")
    args = parser.parse_args(argv)
    try:
        info, health = verify_release(args.release)
    except (Exception, SystemExit) as error:  # The packaging validators also report invalid inputs via SystemExit.
        print(f"[OS-1] FAIL  {error}", file=sys.stderr)
        return 1
    efi, userdata = info["partitions"]
    root_last = userdata["first_lba"] + userdata["image_sectors"] - 1
    print(f"[OS-1] PASS  {info['target']}  SHA-256 10/10  m5-init AUTO_BOOT.FLAG  "
          f"FAT32 bps=512  addon={info['m5']['addon_files']}  data-persist=2")
    print("启动回执          " + ("QBH1" if health else "旧版，限作回退基线"))
    print(f"LUN0 4096 B × {info['total_sectors']}  GPT 主备  EDL 6 program + 15 patch  "
          f"efi={efi['first_lba']}..{efi['last_lba']}  root={userdata['first_lba']}..{root_last}  "
          f"SHNGDATA={info['m3b']['store_first_lba']}")
    print(f"esp.img           {info['sha256']['esp.img']}")
    print(f"kernel.macho      {info['m3b']['kernel_sha256']}")
    print(f"userdata-root.img {info['sha256']['userdata-root.img']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
