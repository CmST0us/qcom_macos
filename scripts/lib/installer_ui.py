"""交互向导仅收集选择，命令行和向导使用相同的安装计划。"""
from __future__ import annotations

from pathlib import Path
import sys

from installer_devices import discover
from release_names import INSTALLER_EFI, RESET_DATA_EFI

ACTIONS = {
    "install": "安装 macOS，重建目标盘并清空数据",
    "update": "更新内核与驱动，保留账户和文件",
    "repair": "修复同版启动分区，保留账户和文件",
    "reset": "恢复出厂设置，保留同版 System 并清空账户和文件",
}
USB_KINDS = {"install": "完整离线安装盘", "repair": "启动修复盘", "network": "网络安装盘"}
TOOLS = {"receiver": "有线安装接收器", "reset": "单槽 Data 重置工具", "recovery": "Recovery 菜单"}
TRANSPORTS = {
    "cable": "USB-C 线刷（9008 + Fastboot）",
    "edl": "USB-C 直写（9008）",
    "tcp": "有线网络（UEFI TCP4）",
}


def choose(title, options):
    print(f"\n{title}")
    for number, label in enumerate(options.values(), start=1):
        print(f"  {number}. {label}")
    while True:
        value = input("请选择序号，0 退出 > ").strip()
        if value == "0":
            raise EOFError
        if value in {str(i) for i in range(1, len(options) + 1)}:
            return list(options)[int(value) - 1]
        print("请输入菜单中的序号。")


def confirm(prompt):
    if input(prompt + " [y/N] > ").strip().casefold() not in ("y", "yes", "是"):
        raise EOFError


def confirm_cache_cleanup(path, size):
    display_size = f"{size / 1e9:.2f} GB" if size >= 1_000_000_000 else f"{size} B"
    print(f"[缓存] 本机系统镜像（{display_size}）")
    print(path.absolute(), flush=True)
    if not (sys.stdin.isatty() and sys.stdout.isatty()):
        return False
    try:
        confirm("是否删除这份系统缓存？回车保留，方便下次安装复用。")
    except (EOFError, KeyboardInterrupt):
        print()
        return False
    return True


def describe(found):
    print("EDL 9008 端口  " + ("、".join(found["edl"]) or "未发现"))
    if not found["usb"]:
        print("未发现已卸载且可用于制盘的 USB 移动盘。")
    for disk in found["usb"]:
        print(f"USB  {disk['name']}  {disk['model']}  {disk['capacity'] / 1e9:.2f} GB")
    for message in found["warnings"]:
        print(message)


def system_input(info, path, source, *, installed=False):
    profile = info["system"]["ipsw"]
    choices = {}
    if path.is_file():
        choices["cache"] = f"复用本机已准备的系统  {path}"
    if source:
        choices["configured"] = "使用已配置的系统来源"
    choices["apple"] = "从 Apple 在线获取所需组件（内置 ipsw，支持续传）"
    choices["local"] = "指定本地 IPSW、原始 DMG 目录或 System IMG"
    if installed:
        choices["installed"] = "复用目标盘上已有的同版系统"
    selected = choose(f"准备 macOS {profile['version']}（{profile['build']}） · 系统镜像 {info['system']['bytes'] / 1e9:.2f} GB", choices)
    if selected == "cache":
        return []
    if selected == "configured":
        return ["--source", source]
    if selected != "local":
        return ["--source", selected]
    value = input("本地文件或目录 > ").strip()
    if not value:
        raise EOFError
    return ["--source", str(Path(value).expanduser().absolute())]


def choose_usb(release):
    from recovery_usb import inventory

    eligible = {disk.name: disk for disk in inventory(release) if disk.capacity >= release.metadata["bytes"]}
    if not eligible:
        raise ValueError("未发现容量足够的可写移动盘。请卸载 U 盘的所有分区后重试，或保留已生成的镜像。")
    choices = {name: f"{name}  {disk.model}  {disk.capacity / 1e9:.2f} GB" for name, disk in eligible.items()}
    name = choose("选择要写入的 U 盘", choices)
    disk = eligible[name]
    confirm(f"将清空 {choices[name]} 并写入 {release.metadata['image']}，继续吗？")
    return disk


def wizard(info, path, source):
    print(f"\nQcomMacos Installer  ·  {info['board']}  ·  {info['system_build']}")
    actions = {**ACTIONS, "usb": "制作恢复 U 盘或生成镜像", "download": "下载或导入系统",
               "export": "导出板端 EFI 工具", "devices": "查看连接的设备", "verify": "检查安装文件"}
    action = choose("选择要执行的操作", actions)
    if action in ("devices", "verify"):
        return [action]
    if action == "download":
        return [action, *system_input(info, path, source)]
    if action == "export":
        tool = choose("选择板端程序", TOOLS)
        folder = input("保存目录（回车使用当前目录） > ").strip() or "."
        return [action, tool, "--output", str(Path(folder).expanduser())]
    if action == "usb":
        kind = choose("选择维护盘用途", USB_KINDS)
        operation = choose("选择介质操作", {"write": "生成并写入 U 盘", "image": "仅生成镜像", "reuse": "使用已有镜像目录制盘"})
        if operation == "reuse":
            directory = input("包含 IMG、release.json 和 SHA256SUMS 的目录 > ").strip()
            if not directory:
                raise EOFError
            return ["usb", kind, "--release", str(Path(directory).expanduser()), "--interactive"]
        args = ["usb", kind]
        if kind == "install":
            args += system_input(info, path, source)
        return args + (["--image-only"] if operation == "image" else ["--interactive"])

    storage = choose("选择目标盘", {key: "NVMe" if key == "nvme" else key.upper() for key in info["storage"]})
    channels = {key: label for key, label in TRANSPORTS.items() if key in info["transports"]
                and (key != "cable" or action == "install") and (key == "tcp" or sys.platform in ("darwin", "linux"))}
    if not channels:
        raise ValueError("当前主机与发行包没有共同支持的传输方式。")
    transport = choose("选择传输方式", channels)
    args = [action, "--storage", storage, "--transport", transport]
    if action == "install":
        args += system_input(info, path, source, installed=transport == "edl")
    return args


def connect(info, options):
    """Prompt for the board only after the host has finished preparing System."""
    action, storage, transport = options.action, options.storage, options.transport
    args = [action, "--storage", storage, "--transport", transport]
    if transport == "tcp":
        print(f"在 UEFI Shell 运行 {INSTALLER_EFI} {storage} 获取磁盘信息。")
        if action == "reset":
            print("重置使用独立接收器的 reset 命令。也可导出 " + RESET_DATA_EFI + " 在目标盘本地重置。")
        else:
            print("使用 Recovery 菜单时，选择 5 首装或 6 更新与修复。")
        board = input("板端 IPv4 地址 > ").strip()
        disk = input("板端显示的 --disk 值 > ").strip()
        if not board or not disk:
            raise EOFError
        args += ["--tcp", board, "--disk", disk]
        peer = input("板端看到的主机地址（回车自动选择） > ").strip()
        if peer:
            args += ["--peer-ip", peer]
    else:
        print("通过 USB 连接目标板，在 UEFI 倒计时按 F2，选择「重启到 EDL/9008 模式」。")
        found = discover()
        if not found["edl"]:
            input("准备好后按回车重新识别 > ")
            found = discover()
        describe(found)
        if len(found["edl"]) != 1:
            raise ValueError("请连接一台处于 EDL 9008 的目标板。")
        args += ["--location", found["edl"][0]]
    if action == "reset":
        print("将写入同版引导，随后由板端快速格式化 Data 并重新进入设置助理。")
    confirm(f"{info['board']} · {storage.upper()} · {TRANSPORTS[transport]} · {ACTIONS[action]}，继续吗？")
    return args + ["--yes"]
