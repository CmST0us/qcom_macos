#!/usr/bin/env python3
"""只读核验独立 USB、DPU、VPU 和原生 APFS 发布包。"""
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
from uuid import uuid5
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
if __name__ == "__main__":
    sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "scripts/lib"))
import board_config  # noqa: E402
import resident_package_policy as policy  # noqa: E402
import mk_edl_bundle as edl  # noqa: E402
import mk_esp_image as esp  # noqa: E402
from release_names import INSTALLER_ZIP, PREVIOUS_NAMES  # noqa: E402
import shngroot  # noqa: E402
from ufs_layout import DATA_IMAGE, DISK_ID, LAYOUT_VERSION, PACKAGE_FILES  # noqa: E402

CONFIG = ROOT / "configs" / board_config.RESIDENT
LEGACY_CONFIG = ROOT / "configs" / board_config.LEGACY_RESIDENT
PROFILE = dict(usb_host=True, dpu_mode=3, video=True)
USB_BLOBS = runpy.run_path(str(ROOT / "scripts/10-firmware/usb-fastboot.py"))["BLOBS"]
SECTOR = 4096
ROOT_SECTORS = 4_297_728  # SHNGROOT v2, specs/tla/UfsPartitionSafety.tla
VROOT_SIGNED_BYTES = 160 + 384  # VerifiedRoot 头和 RSA-3072 签名，哈希表位于 SHNGROOT。
FILES = ("LICENSE.lz4", "gpt_main0.bin", "gpt_backup0.bin", "zero_4k.bin", "rawprogram0.xml",
         "patch0.xml", "flash-edl.sh", "flash-fastboot.sh", "esp.img", "userdata-root.img")


FULL_FILES = PACKAGE_FILES
unique_object = edl.unique_object


def snapshot(release):
    # Only open known regular files. A release can be replaced while hashing the large root image.
    result = {}
    for name in ("build-info.json", "SHA256SUMS", *FULL_FILES):
        if name in FULL_FILES[len(FILES):] and not (release / name).exists():
            continue
        entry = (release / name).lstat()
        if not stat.S_ISREG(entry.st_mode):
            raise ValueError(f"{name} 必须是包内独立普通文件")
        result[name] = (entry.st_dev, entry.st_ino, entry.st_size, entry.st_mtime_ns, entry.st_ctime_ns)
    return result


def read_manifest(release):
    info = json.loads((release / "build-info.json").read_bytes(), object_pairs_hook=unique_object)
    if not isinstance(info, dict) or not isinstance(info.get("storage"), dict):
        raise ValueError("build-info.json 缺少有效的 storage 对象")
    hashes = info["sha256"]
    files = FULL_FILES if "layout_version" in info else FILES
    if (not isinstance(hashes, dict) or hashes.keys() != set(files)
            or any(not re.fullmatch("[0-9a-f]{64}", digest) for digest in hashes.values())):
        raise ValueError(f"build-info.json 必须包含指定的 {len(files)} 项 SHA-256")
    lines = (release / "SHA256SUMS").read_text(encoding="ascii").splitlines()
    if sorted(lines) != sorted(f"{hashes[name]}  {name}" for name in files):
        raise ValueError(f"SHA256SUMS 与 build-info.json 的 {len(files)} 项 SHA-256 不一致")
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
    from legacy_ufs import FULL
    # Never take the reference geometry or the amount written from the release itself.
    cfg = board_config.ufs_config(cfg)
    total = int(cfg["QCOM_MACOS_LUN0_TOTAL_SECTORS"])
    efi_first = int(cfg["QCOM_MACOS_EFI_FIRST_LBA"])
    efi_last = int(cfg["QCOM_MACOS_EFI_LAST_LBA"])
    efi_sectors = efi_last - efi_first + 1
    ud_first = int(cfg["QCOM_MACOS_USERDATA_FIRST_LBA"])
    ud_last = int(cfg["QCOM_MACOS_USERDATA_LAST_LBA"])
    target = edl.release_target(cfg, usb_fastboot=True, **PROFILE)
    if target == board_config.RESIDENT_NAME and info.get("target") == board_config.PREVIOUS_RELEASE:
        target = board_config.PREVIOUS_RELEASE
    check_fields(info, "", target=target, layout="standalone", boot_mode="auto", boot_profile="adreno-metal",
                 usb_fastboot=True, userdata_linked=False, lun=0, sector_size=SECTOR, total_sectors=total)
    if "cpu_graphics" in info:
        raise ValueError("Adreno 独立包混入 cpu_graphics 配置")
    graphics = info["native_graphics"]
    args = graphics.get("boot_args", "").split()
    addon_files = policy.resident_file_count("q8b-radio=1" in args, "bt-transport-override=1" in args)
    check_fields(graphics, "native_graphics.", gpu_mode=policy.RESIDENT_PROFILES["adreno-metal"],
                 memory_mib=policy.ADRENO_MEMORY_MIB, addon_files=addon_files, **PROFILE)
    if "layout_version" in info:
        check_fields(info, "", layout_version=LAYOUT_VERSION)
        if len(info["partitions"]) != len(FULL.partitions()):
            raise ValueError("GPT v3 分区数量不符")
        for part, expected in zip(info["partitions"], FULL.partitions()):
            check_fields(part, expected["label"] + ".", **expected)
            if part.keys() != expected.keys():
                raise ValueError("GPT v3 分区字段有误")
        auto = edl.validate_native_storage(info["storage"], release=True)
        if auto != (cfg["QCOM_MACOS_TARGET_NAME"] == board_config.RESIDENT_NAME):
            raise ValueError("build-info.json storage.transport 与发布目标不符")
        return edl.install_files()

    # Old releases remain verifiable as historical evidence, never as a native APFS update.
    if "transport" in info["storage"] or cfg["QCOM_MACOS_TARGET_NAME"] == board_config.RESIDENT_NAME:
        raise ValueError("旧版 Data 发布包需要原 UFS 目标和存储清单")
    efi, userdata = info["partitions"]
    check_fields(efi, "efi.", label="efi", first_lba=efi_first, last_lba=efi_last, sectors=efi_sectors)
    check_fields(userdata, "userdata.", label="userdata", first_lba=ud_first, last_lba=ud_last,
                 image_sectors=ROOT_SECTORS)
    check_fields(info["storage"], "storage.", data_pages=2_621_440, log_reserve_mib=1024, store_first_lba=28_362_415)
    if ud_first + ROOT_SECTORS + 1024 > info["storage"]["store_first_lba"]:
        raise ValueError("SHNGROOT 和 4 MiB 隔离带越过 SHNGDATA 起点")
    primary, backup = edl.build_gpt_4k(total, efi_first, efi_last, ud_first, ud_last)
    xml = PlanXML()
    edl.write_rawprogram_and_patch(xml, SECTOR, total, efi_first, efi_sectors, ud_first, ROOT_SECTORS,
                                   int(cfg["QCOM_MACOS_BOOTLOG_BLOCKS"]), int(cfg["QCOM_MACOS_EARLYLOG_START_LBA"]))
    # Exact templates cover all operations, including order, offsets, dynamic disk expressions and CRCs.
    return {**xml, "gpt_main0.bin": primary, "gpt_backup0.bin": backup, "zero_4k.bin": bytes(SECTOR),
            "flash-edl.sh": edl.FLASH_EDL_SH.encode(), "flash-fastboot.sh": edl.FLASH_FASTBOOT_SH.encode()}


def verify_files(release, hashes, plan):
    for name in hashes:
        digest = esp.sha256_file(release / name)
        if name in edl.TOOL_PINS and digest != edl.TOOL_PINS[name]:
            raise ValueError(f"{name} 与已验证的 Q8B 安装工具不符")
        if digest != hashes[name]:
            raise ValueError(f"{name} SHA-256 不匹配")
        if name in plan and digest != hashlib.sha256(plan[name]).hexdigest():
            if name == "flash-fastboot.sh":
                # The previous published script printed the former ZIP name in its help.
                previous = (plan[name].replace(INSTALLER_ZIP.encode(), old.encode())
                            for old in PREVIOUS_NAMES[INSTALLER_ZIP])
                if any(digest == hashlib.sha256(script).hexdigest() for script in previous):
                    continue
            raise ValueError(f"{name} 与固定 LUN0 4K 安装计划不符")


def verify_root(path):
    if path.stat().st_size != ROOT_SECTORS * SECTOR:
        raise ValueError("userdata-root.img 长度与 SHNGROOT 固定写入范围不符")
    with path.open("rb") as stream:
        header = stream.read(SECTOR)
    if len(header) != SECTOR:
        raise ValueError("userdata-root.img 的 SHNGROOT 头不完整")
    magic, version, count, size = struct.unpack_from("<8sIIQ", header)
    if (magic != b"SHNGROOT" or version != 2 or not 1 <= count <= 8
            or size != ROOT_SECTORS * SECTOR
            or hashlib.sha256(header[:-32]).digest() != header[-32:]):
        raise ValueError("userdata-root.img 的 SHNGROOT v2 头校验失败")
    return header


def verify_root_entries(header, info):
    from extract_raw_windows import inputs

    # 从固定 OS 配置、板级签名头和验证记录还原完整清单，包括保留区和六项摘要。
    _, windows, policies = inputs()
    expected, report = shngroot.layout(windows)
    if header != expected:
        for index, entry in enumerate(report["windows"] + report["objects"]):
            start = 24 + index * 128
            if header[start:start + 128] != expected[start:start + 128]:
                raise ValueError(f"SHNGROOT {entry['name']} 布局或 SHA-256 与 VerifiedRoot 不符")
        raise ValueError("SHNGROOT 头或保留区与固定布局不符")
    check_fields(info["storage"], "storage.", os_sha256=windows[0].sha256)
    # 清单必须命中独立的产品基线。verify_files 随后只需对实际镜像做一次 SHA-256。
    if info["sha256"][shngroot.IMAGE] != shngroot.IMAGE_SHA256:
        raise ValueError("userdata-root.img SHA-256 与 26C5035r 固定 SHNGROOT 不符")
    return windows, policies


def verify_vroot(root_policies, bundle, kernel):
    # SourceRootPolicies.cpp 接收连续的策略。此产品将表放在 SHNGROOT，ESP 只带签名头。
    windows, policies = root_policies
    count = len(windows)
    cursor = 32 + count * 16
    if (len(bundle) != cursor + count * VROOT_SIGNED_BYTES
            or struct.unpack_from("<8sQQQ", bundle) != (b"VROOTB01", 1, count, len(bundle))):
        raise ValueError("kernel.macho.vroot 的 VROOTB01 头或长度有误")
    anchor = policies["OS"]["trusted-key.bin"]
    if not anchor.startswith(b"VROOTKEY") or anchor not in kernel:
        raise ValueError("内核缺少固定的 VerifiedRoot 公钥")
    # NativeUfsBlock::configureVerification 按唯一的 image_bytes 选策略，索引里没有窗口名。
    remaining = {window.size: window.name for window in windows}
    for index in range(count):
        if struct.unpack_from("<QQ", bundle, 32 + index * 16) != (cursor, VROOT_SIGNED_BYTES):
            raise ValueError(f"VROOTB01 第 {index + 1} 个策略偏移或长度有误")
        signed = bundle[cursor:cursor + VROOT_SIGNED_BYTES]
        cursor += VROOT_SIGNED_BYTES
        size, = struct.unpack_from("<Q", signed, 24)
        name = remaining.pop(size, None)
        if not name:
            raise ValueError("VerifiedRoot 策略容量重复或与 SHNGROOT 窗口不符")
        # 精确匹配同一份 VROOT01 的卷 UUID、窗口和表摘要、公钥摘要、代次及完整签名。
        if signed != policies[name]["manifest.header.bin"]:
            raise ValueError(f"VerifiedRoot {name} 与 26C5035r 固定签名头不符")


def verify_boot(image, info, mib, *, root_policies=None, nvme=False):
    """The consumer selects the disk. The receipt selects the static or automatic boot arguments."""
    bundle = isinstance(info.get("sha256"), dict)
    if nvme and bundle:
        raise ValueError("NVMe 安装需要独立的 esp.json")
    if not bundle or "layout_version" in info or "transport" in info["storage"]:
        check_fields(info, "", layout_version=LAYOUT_VERSION)
    geometry = dict(mib=mib, bytes=mib << 20, sectors_4k=(mib << 20) // SECTOR)
    if not bundle:
        check_fields(info, "ESP ", **geometry)
    meta = dict(info, **geometry)
    payload = edl.validate_adreno_esp(image, meta, nvme=nvme, release=bundle, **PROFILE)

    # Include hidden files as well. The firmware probes flags by path.
    listing = esp.run_mtools(["mdir", "-a", "-b", "-i", str(image), "::/EFI/Q8B/"])
    names = [line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()]
    if "BOOT_FAIL.CNT" in names:
        raise ValueError("发布包含已有启动计数 BOOT_FAIL.CNT")
    if [n for n in names if n.endswith(".FLAG") or n == "FBBOOT.LZ4"] != ["AUTO_BOOT.FLAG"]:
        raise ValueError("ESP 存在额外的单次启动请求")
    start = edl.read_start(image, info["storage"].get("transport"))
    health = b"BootHealth: accepted" in start
    if info.get("layout_version") == LAYOUT_VERSION:
        log_guid = uuid5(DISK_ID, "part-log").bytes_le
        if log_guid not in start or not health:
            raise ValueError("GPT v3 需要能读取独立日志分区的 QBH1 引导器")
        if root_policies is None:
            raise ValueError("GPT v3 缺少 SHNGROOT 窗口和对象")
        verify_vroot(root_policies, payload["kernel.macho.vroot"], payload["kernel.macho"])
    if health != (b"q8b-boot\0" in payload["kernel.macho"]):
        raise ValueError("Q8BStart 与内核的启动回执协议不匹配")
    edl.read_efi_app(image, "Q8B/Q8BFastboot.efi", "[Q8BFastboot]".encode("utf-16le"))
    edl.read_efi_app(image, "UniXNU/Drivers/DarwinBoot.efi", b"DARWINBOOT")
    for name, (_, digest) in USB_BLOBS.items():
        if hashlib.sha256(edl.read_efi_file(image, f"Q8B/{name}")).hexdigest() != digest:
            raise ValueError(f"ESP {name} 与 USB Fastboot 锁定的 SHA-256 不符")
    with gzip.GzipFile(fileobj=io.BytesIO(edl.read_efi_file(image, "Q8B/usb.cpio.gz"))) as archive:
        contents = archive.read((16 << 20) + 1)
        if len(contents) > 16 << 20 or not contents.startswith(b"070701"):
            raise ValueError("ESP USB Fastboot initramfs 缺少 newc 头")
        if health and b"cannot clear standalone boot counter" not in contents:
            raise ValueError("USB Fastboot 缺少常驻启动计数恢复命令")
    return health


def verify_release(release):
    from legacy_ufs import FULL
    before = snapshot(release)
    info = read_manifest(release)
    config = CONFIG if info["storage"].get("transport") == "auto" else LEGACY_CONFIG
    cfg = esp.image_config(config, PROFILE["dpu_mode"])
    if not info["sha256"].keys() <= before.keys():
        raise ValueError("发布目录缺少清单中的文件")
    plan = install_plan(cfg, info)
    header = verify_root(release / shngroot.IMAGE)
    root_policies = None
    if info.get("layout_version") == LAYOUT_VERSION:
        from apfs_partition import validate_image
        validate_image(release / DATA_IMAGE, FULL.data_pages)
        root_policies = verify_root_entries(header, info)
    mib = int(cfg["QCOM_MACOS_ESP_SIZE_MIB"])
    if (release / "esp.img").stat().st_size != mib << 20:
        raise ValueError("esp.img 长度与 EFI 分区不符")
    verify_files(release, info["sha256"], plan)
    health = verify_boot(release / "esp.img", info, mib, root_policies=root_policies)
    if before != snapshot(release):
        raise ValueError("核验期间发布文件发生变化")
    return info, health


def main(argv=None):
    from legacy_ufs import FULL
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", required=True, type=Path, metavar="DIR")
    parser.add_argument("--shared-esp", type=Path, help="双介质发布时核对 UFS 包与通用启动镜像")
    args = parser.parse_args(argv)
    try:
        info, health = verify_release(args.release)
        if args.shared_esp is not None:
            if (info["storage"].get("transport") != "auto"
                    or not stat.S_ISREG(args.shared_esp.lstat().st_mode)
                    or esp.sha256_file(args.shared_esp) != info["sha256"]["esp.img"]):
                raise ValueError("UFS 包与通用 ESP 版本不同，请重新执行 unixnu build --storage both")
    except (Exception, SystemExit) as error:  # The packaging validators also report invalid inputs via SystemExit.
        print(f"[Release] FAIL  {error}", file=sys.stderr)
        return 1
    efi, userdata = info["partitions"][:2]
    root_last = userdata["first_lba"] + userdata["image_sectors"] - 1
    count = len(info["sha256"])
    print(f"[Release] PASS  {info['target']}  SHA-256 {count}/{count}  adreno-metal AUTO_BOOT.FLAG  "
          f"FAT32 bps=512  addon={info['native_graphics']['addon_files']}  data-persist=2")
    print("启动回执          " + ("QBH1" if health else "旧版，限作回退基线"))
    if info.get("layout_version") == LAYOUT_VERSION:
        print(f"GPT v{LAYOUT_VERSION}  APFS Data {FULL.data_bytes} B  "
              f"LBA {FULL.store_first}..{FULL.log_first - 1}")
    print(f"LUN0 4096 B × {info['total_sectors']}  GPT 主备  "
          f"efi={efi['first_lba']}..{efi['last_lba']}  root={userdata['first_lba']}..{root_last}  "
          f"Data={info['storage']['store_first_lba']}")
    print(f"esp.img           {info['sha256']['esp.img']}")
    print(f"kernel.macho      {info['storage']['kernel_sha256']}")
    print(f"userdata-root.img {info['sha256']['userdata-root.img']}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
