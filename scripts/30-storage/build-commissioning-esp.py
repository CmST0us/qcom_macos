#!/usr/bin/env python3
"""从已核验的常驻包生成本地装机诊断 ESP。只在构建目录写入普通文件。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import stat
import tempfile

ROOT = Path(__file__).resolve().parents[2]
RELEASE = runpy.run_path(str(ROOT / "scripts/50-verify/verify-resident-release.py"))
esp = RELEASE["esp"]
OUT = ROOT / "build/commissioning"
WORK = OUT / "unixnu/q8b/macos-27.3-26C5035r/q8b_macos"
OUTPUT = OUT / "bench-esp.img"
NVME_SUFFIX = RELEASE["policy"].NVME_SUFFIX
NVME_MARKERS = (b"Q8B NVMe layout v3", b"q8b-nvme\0", b"q8b-nsid\0", b"[q8b-nvme-pcie] ASM1182")


def commissioning_args(boot_args, *, nvme):
    args = boot_args.encode("ascii") + b" q8b-commission=1 log-sys=1"
    if nvme:
        if any(word.partition("=")[0] == "log-sys" for word in boot_args.split()):
            raise ValueError("NVMe 正式参数已包含 log-sys")
        # NativeLegacyDisplay defaults this option to 1. The commissioning
        # console needs its space for the firmware's UTC/counter sample.
        args = args.replace(b" offline-legacy-validate=1 ", b" ")
        if len(args) + len(NVME_SUFFIX) >= 1024:
            raise ValueError(f"NVMe 装机参数须为 RTC、NSID 和启动代号保留 {len(NVME_SUFFIX)} 字节")
    else:
        args += b" exec-log=1"
    args += b"\n"
    if len(args) > 990:
        raise ValueError("装机参数超过 Q8BStart 的静态参数容量")
    return args


def nvme_receipt(original):
    receipt = original.with_suffix(".json")
    if any(not stat.S_ISREG(path.lstat().st_mode) for path in (original, receipt)):
        raise ValueError("NVMe 发布镜像和清单必须是普通文件")
    info = json.loads(receipt.read_bytes(), object_pairs_hook=RELEASE["unique_object"])
    cfg = esp.image_config(RELEASE["CONFIG"], RELEASE["PROFILE"]["dpu_mode"])
    mib = int(cfg["Q8B_ESP_SIZE_MIB"])
    expected = dict(image=original.name, layout_version=esp.LAYOUT_VERSION, mib=mib, bytes=mib << 20,
                    sectors_4k=mib * esp.ALIGN, fat_bps=512, boot_mode="auto", flag_file="AUTO_BOOT.FLAG",
                    has_data_ramdisk=False, usb_fastboot=True)
    if (not isinstance(info, dict) or original.stat().st_size != expected["bytes"]
            or any(type(info.get(k)) is not type(v) or info[k] != v for k, v in expected.items())
            or not isinstance(info.get("storage"), dict) or info["storage"].get("transport") != "nvme"
            or not isinstance(info.get("native_graphics"), dict)
            or not isinstance(info["native_graphics"].get("boot_args"), str)):
        raise ValueError("NVMe 发布 ESP 与 esp.json 或原生 APFS 配置不符")
    return info


def verify_nvme_copy(image, info, kernel, vroot):
    from extract_raw_windows import inputs

    _, windows, policies = inputs()
    roots = windows, policies
    if not RELEASE["verify_boot"](image, info, info["mib"], root_policies=roots, nvme=True):
        raise ValueError("NVMe 装机诊断需要 QBH1 引导器")
    RELEASE["verify_vroot"](roots, vroot, kernel)


def build(release, *, nvme=False):
    original = release / "esp.img"
    if nvme:
        info = nvme_receipt(original)
        source_sha = info["sha256"]
        output = OUT / "nvme-esp.img"
    else:
        info, health = RELEASE["verify_release"](release)
        if not health:
            raise ValueError("装机诊断需要使用 QBH1 的常驻启动器")
        if info.get("layout_version") != esp.LAYOUT_VERSION:
            raise ValueError("装机诊断需要原生 APFS Data 发布包")
        source_sha = info["sha256"]["esp.img"]
        output = OUTPUT
    args = commissioning_args(info["native_graphics"]["boot_args"], nvme=nvme)
    kernel = (WORK / "kernel/kernel.macho").read_bytes()
    expected = json.loads((WORK / "kernel/kernel.json").read_bytes())["candidate_sha256"]
    if hashlib.sha256(kernel).hexdigest() != expected:
        raise ValueError("装机内核与预链接记录不符")
    RELEASE["policy"].validate_kernel(kernel, gpu_mode=4, bench=True, **RELEASE["PROFILE"])
    for marker in (b"q8b-boot\0", b"QBH1 attempt=", b"RESTART ERR"):
        if marker not in kernel:
            raise ValueError("装机内核缺少启动回执或重启命令")
    if nvme and any(marker not in kernel for marker in NVME_MARKERS):
        raise ValueError("装机内核缺少 NVMe 或 PCIe 支持")

    with tempfile.TemporaryDirectory(dir=OUT) as work:
        image = Path(work) / "esp.img"
        shutil.copyfile(original, image)
        if esp.sha256_file(image) != source_sha:
            raise ValueError("复制期间发布镜像已改变")
        vroot = (WORK / "tree/build/sheng-source-storage/root-policies.bin").read_bytes()
        if nvme:
            verify_nvme_copy(image, info, kernel, vroot)
        payload = esp.read_adreno_esp(image, usb_fastboot=True)
        if payload["kernel.macho.vroot"] != vroot:
            raise ValueError("装机内核与发布包的根卷策略不匹配")
        for name, content in (("kernel.macho", kernel), ("BOOT_ARGS.TXT", args)):
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], content)
            payload[name] = content
        if esp.read_adreno_esp(image, usb_fastboot=True) != payload:
            raise ValueError("装机 ESP 的回读内容不符")
        digest = esp.sha256_file(image)
        image.replace(output)
    print(f"[Resident] 装机专用 {output.relative_to(ROOT)}  SHA-256 {digest}")
    print(f"来源 ESP {source_sha}  诊断内核 {expected}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True)
    parser.add_argument("--nvme", action="store_true", help="从独立 NVMe 发布目录读取 esp.img 和 esp.json")
    os.umask(0o077)
    try:
        options = parser.parse_args()
        build(options.release, nvme=options.nvme)
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        raise SystemExit(f"[Resident] {error}") from error
