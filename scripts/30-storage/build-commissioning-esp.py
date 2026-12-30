#!/usr/bin/env python3
"""从已核验的常驻包生成本地装机诊断 ESP。只在构建目录写入普通文件。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import runpy
import shutil
import tempfile

ROOT = Path(__file__).resolve().parents[2]
RELEASE = runpy.run_path(str(ROOT / "scripts/50-verify/verify-resident-release.py"))
esp = RELEASE["esp"]
OUT = ROOT / "build/commissioning"
WORK = OUT / "unixnu/q8b/macos-27.3-26C5035r/q8b_macos"
OUTPUT = OUT / "bench-esp.img"


def build(release):
    info, health = RELEASE["verify_release"](release)
    if not health:
        raise ValueError("装机诊断需要使用 QBH1 的常驻启动器")
    if info.get("layout_version") != esp.LAYOUT_VERSION:
        raise ValueError("装机诊断需要原生 APFS Data 发布包")
    original = release / "esp.img"
    kernel = (WORK / "kernel/kernel.macho").read_bytes()
    expected = json.loads((WORK / "kernel/kernel.json").read_bytes())["candidate_sha256"]
    if hashlib.sha256(kernel).hexdigest() != expected:
        raise ValueError("装机内核与预链接记录不符")
    RELEASE["policy"].validate_kernel(kernel, gpu_mode=4, bench=True, **RELEASE["PROFILE"])
    for marker in (b"q8b-boot\0", b"QBH1 attempt=", b"RESTART ERR"):
        if marker not in kernel:
            raise ValueError("装机内核缺少启动回执或重启命令")
    args = info["native_graphics"]["boot_args"].encode() + b" q8b-commission=1 log-sys=1 exec-log=1\n"
    if len(args) > 990:
        raise ValueError("装机参数超过 Q8BStart 的静态参数容量")

    with tempfile.TemporaryDirectory(dir=OUT) as work:
        image = Path(work) / "esp.img"
        shutil.copyfile(original, image)
        if esp.sha256_file(image) != info["sha256"]["esp.img"]:
            raise ValueError("复制期间发布镜像已改变")
        payload = esp.read_adreno_esp(image, usb_fastboot=True)
        if payload["kernel.macho.vroot"] != (WORK / "tree/build/sheng-source-storage/root-policies.bin").read_bytes():
            raise ValueError("装机内核与发布包的根卷策略不匹配")
        for name, content in (("kernel.macho", kernel), ("BOOT_ARGS.TXT", args)):
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], content)
            payload[name] = content
        if esp.read_adreno_esp(image, usb_fastboot=True) != payload:
            raise ValueError("装机 ESP 的回读内容不符")
        digest = esp.sha256_file(image)
        image.replace(OUTPUT)
    print(f"[Resident] 装机专用 {OUTPUT.relative_to(ROOT)}  SHA-256 {digest}")
    print(f"来源 ESP {info['sha256']['esp.img']}  诊断内核 {expected}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True)
    os.umask(0o077)
    try:
        build(parser.parse_args().release)
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        raise SystemExit(f"[Resident] {error}") from error
