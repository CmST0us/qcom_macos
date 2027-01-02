#!/usr/bin/env python3
"""从已核验的常驻包生成本地装机诊断 ESP。只在构建目录写入普通文件。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import stat
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
RELEASE = runpy.run_path(str(ROOT / "scripts/50-verify/verify-resident-release.py"))
esp = RELEASE["esp"]
OUT = ROOT / "build/commissioning"
WORK = OUT / "unixnu/RadxaQ8B/macos-27.3-26C5035r/RadxaQ8B_macos"
OUTPUT = OUT / "bench-esp.img"
NVME_SUFFIX = RELEASE["policy"].NVME_SUFFIX
NVME_MARKERS = RELEASE["policy"].NVME_MARKERS
RESIDENT_RADIO_RUNTIME = ROOT / "build/adreno/native-runtime/resident-radio-h4"
DEFAULT_LEGACY_ARGS = (
    b" offline-legacy-phase=4 ",
    b" offline-legacy-gop=1 ",
    b" offline-legacy-cpu-present=1 ",
    b" offline-legacy-pm=1 ",
    b" offline-legacy-validate=1 ",
    b" fb-gpu=0 ",
)


def check_options(nvme, radio, login_log, audio):
    if audio and not (nvme and radio and login_log):
        raise ValueError("--audio 需要 --nvme --radio --login-log")
    if login_log and not (nvme and radio):
        raise ValueError("--login-log 需要 --nvme --radio")


def commissioning_args(boot_args, *, nvme, radio=False, login_log=False, audio=False):
    check_options(nvme, radio, login_log, audio)
    args = boot_args.encode("ascii")
    keys = {word.partition("=")[0] for word in boot_args.split()}
    auto = "q8b-disk" in keys
    if "login-log" in keys or "q8b-audio" in keys:
        raise ValueError("正式参数包含 login-log 或 q8b-audio 诊断开关")
    if "log-sys" in keys or "q8b-commission" in keys or "exec-log" in keys:
        raise ValueError("正式参数已包含 log-sys、q8b-commission 或 exec-log")
    if "bt-transport-override" in keys:
        args = args.replace(b" offline-legacy-cpu-present=1 ", b" ")
    if radio:
        # Omit display options whose defaults in NativeLegacyDisplay/NativeGOPPresenter
        # match these exact values, leaving room for radio + H4 + NVME_SUFFIX < 1024 B.
        for token in DEFAULT_LEGACY_ARGS:
            args = args.replace(token, b" ")
        args = args.replace(b"vmm-hide=WindowServer ", b"vmm-hide=WindowServer,bluetoothd ", 1)
        if b"vmm-hide=WindowServer,bluetoothd" not in args.split():
            raise ValueError("装机参数缺少 WindowServer 与 bluetoothd")
        # bsd_init gates the display probe before driver defaults take effect.
        for option in (b"offline-legacy-register", b"q8b-lan", b"q8b-radio", b"q8b-wlan", b"awdl",
                       b"bt-transport-override", b"no-lc"):
            selected = [word for word in args.split() if word.partition(b"=")[0] == option]
            if not selected:
                args += b" " + option + b"=1"
            elif selected != [option + b"=1"]:
                raise ValueError(f"装机参数冲突或重复: {option.decode()}")
        args += b" log-wifi=1"
    args += b" q8b-commission=1 log-sys=1"
    if login_log:
        args += b" login-log=1"
    if audio:
        # BootWatchdogPolicy supplies the same stack size through PE_builtin_boot_args.
        args = args.replace(b" kernel_stack_pages=2 ", b" ", 1)
        args += b" q8b-audio=1"
    if nvme or auto:
        # Keep the on-disk selector in place. Even a UFS diagnostic copy of
        # a portable ESP must fit the NVMe suffix after firmware selection.
        args = args.replace(b" offline-legacy-validate=1 ", b" ")
    if not nvme:
        if auto:
            args = args.replace(b" offline-legacy-pm=1 ", b" ")
        args += b" exec-log=1"
    RELEASE["policy"].validate_storage_args(args.decode("ascii"), nvme=nvme and not auto, auto=auto)
    return args + b"\n"


def boot_image_receipt(original, *, nvme):
    receipt = original.with_suffix(".json")
    if any(not stat.S_ISREG(path.lstat().st_mode) for path in (original, receipt)):
        raise ValueError("发布镜像和清单必须是普通文件")
    info = json.loads(receipt.read_bytes(), object_pairs_hook=RELEASE["unique_object"])
    cfg = esp.image_config(RELEASE["CONFIG"], RELEASE["PROFILE"]["dpu_mode"])
    size = int(cfg["QCOM_MACOS_ESP_SIZE_MIB"]) << 20
    if original.stat().st_size != size:
        raise ValueError("发布镜像尺寸与板型配置不符")
    try:
        RELEASE["edl"].validate_esp_receipt(original, info, size=size, usb_fastboot=True, nvme=nvme)
    except ValueError as error:
        raise ValueError(f"发布镜像与 esp.json 或原生 APFS 配置不符（{error}）") from error
    if not isinstance(info["native_graphics"].get("boot_args"), str):
        raise ValueError("发布镜像缺少启动参数")
    return info


def verify_image_copy(image, info, kernel, vroot, *, nvme):
    from extract_raw_windows import inputs

    _, windows, policies = inputs()
    roots = windows, policies
    if not RELEASE["verify_boot"](image, info, info["mib"], root_policies=roots, nvme=nvme):
        raise ValueError("装机诊断需要 QBH1 引导器")
    RELEASE["verify_vroot"](roots, vroot, kernel)


def add_ble_central(work, payload):
    """Sign the manual CoreBluetooth client for this diagnostic copy only."""
    tools = runpy.run_path(str(ROOT / "scripts/30-storage/build-graphics-runtime.py"))
    program = "Library/PrivilegedHelperTools/QcomMacosBLE"
    digest = tools["diagnostic_program"](
        work, "org.unixnu.QcomMacos.ble-central", program, "qcom_macos_ble_central.m",
        ["-fobjc-arc", "-framework", "Foundation", "-framework", "CoreBluetooth"])
    updates = []
    for name, tool, extra in (
        ("kernel.macho.gpuaddon", "addon-add-dir.py", [str(Path(program).parent), work / "helpers"]),
        ("kernel.macho.trustcache", "trust-append-module.py", [digest]),
    ):
        source = work / name
        source.write_bytes(payload[name])
        result = source.with_suffix(".updated")
        subprocess.run([sys.executable, "-B", tools["TOOLS"] / tool, source, result, *extra], check=True)
        updates.append((name, result.read_bytes()))
    return updates


def build(release, *, nvme=False, radio=False, login_log=False, audio=False, ble_central=False):
    check_options(nvme, radio, login_log, audio)
    original = release / "esp.img"
    standalone = nvme or (original.with_suffix(".json").is_file() and not (release / "build-info.json").exists())
    if standalone:
        info = boot_image_receipt(original, nvme=nvme)
        source_sha = info["sha256"]
    else:
        info, health = RELEASE["verify_release"](release)
        if not health:
            raise ValueError("装机诊断需要使用 QBH1 的常驻启动器")
        if info.get("layout_version") != esp.LAYOUT_VERSION:
            raise ValueError("装机诊断需要原生 APFS Data 发布包")
        source_sha = info["sha256"]["esp.img"]
    output = OUTPUT
    if nvme:
        output = OUT / ("nvme-radio-esp.img" if radio else "nvme-esp.img")
        if audio:
            output = OUT / "nvme-audio-esp.img"
        elif login_log:
            output = OUT / "nvme-login-esp.img"
    if ble_central:
        output = OUT / "bluetooth-esp.img"
    args = commissioning_args(info["native_graphics"]["boot_args"], nvme=nvme, radio=radio,
                              login_log=login_log, audio=audio)
    kernel = (WORK / "kernel/kernel.macho").read_bytes()
    expected = json.loads((WORK / "kernel/kernel.json").read_bytes())["candidate_sha256"]
    if hashlib.sha256(kernel).hexdigest() != expected:
        raise ValueError("装机内核与预链接记录不符")
    RELEASE["policy"].validate_kernel(kernel, gpu_mode=4, bench=True, **RELEASE["PROFILE"])
    for marker in (b"q8b-boot\0", b"QBH1 attempt=", b"RESTART ERR"):
        if marker not in kernel:
            raise ValueError("装机内核缺少启动回执或重启命令")
    auto = info.get("storage", {}).get("transport") == "auto"
    if (nvme or auto) and any(marker not in kernel for marker in NVME_MARKERS):
        raise ValueError("装机内核缺少 NVMe 或 PCIe 支持")
    if audio:
        if not re.search(rb"Q8B-HDMI-AUDIO-1\b", kernel):
            raise ValueError("装机内核缺少 Q8B-HDMI-AUDIO-1")
        if b" kernel_stack_pages=2\0" not in kernel:
            raise ValueError("装机内核缺少内建 kernel_stack_pages=2")
    radio_updates = {}
    if ble_central and b"bt-transport-override=1" not in args.split():
        raise ValueError("BLE 实测需要带蓝牙的启动镜像")
    if not radio and b"bt-transport-override=1" in args.split():
        RELEASE["policy"].validate_h4_kernel(kernel)
    if radio:
        RELEASE["policy"].validate_radio_kernel(kernel, wlan=True, h4=True, lan=True)
        if b"AX210-PCIe" not in kernel:
            raise ValueError("装机内核缺少 AX210-PCIe 无线驱动")
        runtime = RESIDENT_RADIO_RUNTIME
        if login_log:
            if b"[q8b-login] up=" not in kernel or b"login-log\0" not in kernel:
                raise ValueError("装机内核缺少登录诊断")
            runtime = runtime.with_name("commissioning-audio" if audio else "commissioning-login")
        addon = (runtime / "kernel.macho.gpuaddon").read_bytes()
        trust = (runtime / "kernel.macho.trustcache").read_bytes()
        orig_trust = (runtime / "original.trustcache").read_bytes()
        RELEASE["policy"].validate_sidecars(addon, trust, resident=True, gpu_mode=4, dpu_mode=3,
                                           radio=True, bt="h4", lan=True, commissioning_lan=True,
                                           commissioning_login=login_log, commissioning_audio=audio)
        original_sha = info["native_graphics"]["original_trustcache_sha256"]
        if hashlib.sha256(orig_trust).hexdigest() != original_sha:
            raise ValueError("常驻无线运行时的 original.trustcache 与发布包不符")
        RELEASE["policy"].validate_original_trust(trust, original_sha)
        radio_updates = {"kernel.macho.gpuaddon": addon, "kernel.macho.trustcache": trust}

    with tempfile.TemporaryDirectory(dir=OUT) as work:
        image = Path(work) / "esp.img"
        shutil.copyfile(original, image)
        if esp.sha256_file(image) != source_sha:
            raise ValueError("复制期间发布镜像已改变")
        vroot = (WORK / "tree/build/sheng-source-storage/root-policies.bin").read_bytes()
        if standalone:
            verify_image_copy(image, info, kernel, vroot, nvme=nvme)
        payload = esp.read_adreno_esp(image, usb_fastboot=True)
        if payload["kernel.macho.vroot"] != vroot:
            raise ValueError("装机内核与发布包的根卷策略不匹配")
        present = info["native_graphics"]["boot_args"].split()
        if radio and not {"q8b-wlan=1", "bt-transport-override=1"}.issubset(present):
            from stage_payload import radio_adt

            radio_updates["kernel.macho.adt"] = radio_adt(payload["kernel.macho.adt"], wlan=True, h4=True)
        if ble_central:
            radio_updates.update(add_ble_central(Path(work), {**payload, **radio_updates}))
        for name, content in (("kernel.macho", kernel), ("BOOT_ARGS.TXT", args), *radio_updates.items()):
            esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", f"::/EFI/Q8B/{name}"], content)
            payload[name] = content
        if nvme and radio:
            installer = ROOT / "build/firmware/Q8BNvmeInstall.efi"
            if installer.is_file():
                esp.run_mtools(["mcopy", "-o", "-i", str(image), "-", "::/Q8BNvmeInstall.efi"],
                               installer.read_bytes())
        if esp.read_adreno_esp(image, usb_fastboot=True) != payload:
            raise ValueError("装机 ESP 的回读内容不符")
        digest = esp.sha256_file(image)
        image.replace(output)
    print(f"[Resident] 装机专用 {output.relative_to(ROOT)}  SHA-256 {digest}")
    print(f"来源 ESP {source_sha}  诊断内核 {expected}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True)
    parser.add_argument("--nvme", action="store_true", help="从通用或旧版 NVMe 发布目录读取 esp.img 和 esp.json")
    parser.add_argument("--radio", action="store_true", help="启用 Wi-Fi、H4 蓝牙和有线装机诊断")
    parser.add_argument("--ble-central", action="store_true", help="附带手动运行的 CoreBluetooth GATT 客户端")
    parser.add_argument("--login-log", action="store_true", help="前十分钟回传本次启动的登录阶段与公开错误码")
    parser.add_argument("--audio", action="store_true", help="在 --nvme --radio --login-log 装机版启用 HDMI 音频 HAL")
    os.umask(0o077)
    try:
        options = parser.parse_args()
        build(options.release, nvme=options.nvme, radio=options.radio, login_log=options.login_log,
              audio=options.audio, ble_central=options.ble_central)
    except (OSError, ValueError, RuntimeError, KeyError) as error:
        raise SystemExit(f"[Resident] {error}") from error
