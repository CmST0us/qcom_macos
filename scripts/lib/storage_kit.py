"""The portable QcomMacos Installer. Device writes use the same plan in the CLI and wizard."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import secrets
import shutil
import subprocess
import sys
import tempfile
import zipfile

import install_options
import installer_system
import installer_ui
from installer_tools import HostTools, copy_checked, host
from install_boot import ESP_BYTES, export_reset, materialize
from storage_plan import MEDIA, build_storage_plan
from storage_tcp import storage_target, transfer
from recovery_content import INDEX, SYSTEM_BYTES, SystemReader
import recovery_usb
from recovery_usb import SYSTEM_INDEX
from release_names import (INSTALLER_EFI as RECEIVER, INSTALLER_PYZ as KIT, RESET_DATA_EFI as RESET,
                           RECOVERY_EFI, RECOVERY_IMAGES)
from shngroot import IMAGE_SHA256
from ufs_layout import ARCHIVE, LAYOUT_VERSION, LOADER, TOOL_PINS


FORMAT = "QcomMacos-Installer-v5"
HANDOFF = "handoff.bin"
MODULES = ("storage_kit", "release_names", "install_options", "install_boot", "storage_plan", "storage_tcp",
           "nvme_layout", "nvme_install", "storage_geometry", "recovery_content", "recovery_usb",
           "recovery_media", "recovery_fat", "shngroot", "ufs_layout", "apfs_partition",
           "artifact_publish", "installer_devices", "installer_ipsw", "installer_system",
           "installer_media", "installer_ui", "installer_tools")
USB_MODULES = ("qcom_macos_edl", "storage_firehose", "storage_edl", "cable_edl", "cable_fastboot")
IMAGES = {"install": "install", "repair": "rescue", "network": "minimal"}
TOOLS = {"receiver": RECEIVER, "reset": RESET, "recovery": RECOVERY_EFI}


def progress(message):
    print(message, flush=True)


def _add_usb(parser):
    parser.add_argument("kind", choices=IMAGES, help="完整离线安装、修复或网络启动")
    location = parser.add_mutually_exclusive_group()
    location.add_argument("--release", type=Path, help="使用已有 IMG 和清单的目录")
    location.add_argument("--output", type=Path, help="生成镜像和清单的目录")
    system = parser.add_mutually_exclusive_group()
    system.add_argument("--media", action=install_options.SingleValue, help="本地 IPSW、原始 DMG 目录或 System IMG")
    system.add_argument("--source", action=install_options.SingleValue, help="apple、恢复包地址或本地路径")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--image-only", action="store_true", help="仅在本地生成 IMG 和清单")
    mode.add_argument("--verify-only", action="store_true", help="只验证已有维护盘目录")
    mode.add_argument("--dry-run", action="store_true", help="只预览目标和介质，默认不写 U 盘")
    mode.add_argument("--write", action="store_true", help="使用预览结果写入 U 盘")
    mode.add_argument("--interactive", action="store_true", help="选择 U 盘并确认写入")
    parser.add_argument("--target", action=install_options.SingleValue, help="预览中的整盘名称")
    parser.add_argument("--confirm-id", action=install_options.SingleValue, help="预览中的 U 盘 ID")
    parser.add_argument("--confirm-bytes", type=int, help="预览中的整盘容量（字节）")


def arguments(argv):
    parser = argparse.ArgumentParser(prog=KIT, allow_abbrev=False, description="QcomMacos Installer · 直接运行进入交互向导。")
    commands = parser.add_subparsers(dest="action", required=True, metavar="操作")
    for action, label in installer_ui.ACTIONS.items():
        command = commands.add_parser(action, help=label, description=label, allow_abbrev=False)
        command.add_argument("--storage", choices=MEDIA, action=install_options.SingleValue, required=True)
        install_options.add_options(command, action, development=False)
    devices = commands.add_parser("devices", help="只读列出连接的 9008 设备和可用的移动盘", allow_abbrev=False)
    devices.add_argument("--json", action="store_true")
    download = commands.add_parser("download", help="从 Apple 按需获取系统或导入本地原件，缓存到本机", allow_abbrev=False)
    download.add_argument("--source", action=install_options.SingleValue,
                          help="apple、Apple IPSW 地址、本地 IPSW、原始 DMG 目录或 System IMG")
    download.add_argument("--output", type=Path, help="保存目录，默认使用本机 QcomMacos 缓存")
    _add_usb(commands.add_parser("usb", help="生成、检查或写入 Recovery U 盘", allow_abbrev=False))
    export = commands.add_parser("export", help="导出独立的板端 EFI 工具", allow_abbrev=False)
    export.add_argument("tool", choices=TOOLS)
    export.add_argument("--output", type=Path, default=Path("."), help="保存目录")
    verify = commands.add_parser("verify", help="离线检查安装器、系统来源清单及指定的镜像", allow_abbrev=False)
    verify.add_argument("--media", action=install_options.SingleValue, help="额外核对本地 System IMG")
    args = parser.parse_args(argv)
    if args.action in install_options.ACTIONS:
        args.transport, _ = install_options.resolve(args.storage, args.action, args)
    elif args.action == "usb":
        if (args.release or args.kind != "install") and (args.source or args.media):
            parser.error("仅用 System 生成完整安装盘时可指定 --source 或 --media")
        if args.release and args.image_only:
            parser.error("已有介质请使用 --verify-only、--dry-run 或 --write")
        if (args.dry_run or args.write or args.verify_only) and (args.source or args.media):
            parser.error("预览、校验和写盘使用已有镜像。先用 --image-only 生成，或直接使用 --interactive。")
        if args.target and (args.interactive or args.image_only or args.verify_only):
            parser.error("--target 用于预览或写盘")
        if args.write and not (args.target and args.confirm_id and args.confirm_bytes):
            parser.error("--write 需要预览中的 --target、--confirm-id 和 --confirm-bytes")
        if not args.write and (args.confirm_id is not None or args.confirm_bytes is not None):
            parser.error("仅 --write 接受写盘确认参数")
    return args


def _metadata(archive):
    info = json.loads(archive.read("release.json"))
    if (info["format"] != FORMAT or info["layout_version"] != LAYOUT_VERSION
            or info["data_mode"] != "on-board" or info["storage"] != list(MEDIA)
            or info["system"]["sha256"] != IMAGE_SHA256 or info["system"]["bytes"] != SYSTEM_BYTES):
        raise ValueError("Incompatible QcomMacos Installer")
    files = info["sha256"]
    if files[INDEX] != SYSTEM_INDEX or archive.getinfo("esp.img").file_size != ESP_BYTES:
        raise ValueError("Mismatched SYSTEM.IDX or EFI size")
    installer_system.check_recipe(info)
    return info


def _unpack(archive, work, args, info):
    """Open only payloads used by this operation, never write archive-provided paths."""
    names = []
    if args.action == "export" and args.tool != "reset":
        names.append(TOOLS[args.tool])
    elif args.action == "usb" and args.kind == "network":
        names.append(RECOVERY_EFI)
    else:
        names.extend(("esp.img", "esp.json", INDEX))
        if args.action in ("install", "reset", "export", "verify") or (args.action == "usb" and args.kind == "install"):
            names.append(HANDOFF)
        if args.action in ("usb", "verify"):
            names.append(RECOVERY_EFI)
        if args.action == "verify":
            names.append(RECEIVER)
    if (args.action == "verify" and "edl" in info["transports"]) or getattr(args, "transport", None) in ("edl", "cable"):
        names.extend(TOOL_PINS)
    files = info["sha256"]
    for name in names:
        with archive.open(name) as source, (work / name).open("xb") as output:
            copy_checked(source, TOOL_PINS.get(name, files[name]), name, output)
    if "esp.json" in names and json.loads((work / "esp.json").read_bytes())["sha256"] != files["esp.img"]:
        raise ValueError("EFI differs from its release receipt")


def _system(args, info, tools):
    if args.action in ("update", "repair", "reset", "verify"):
        if args.media:
            installer_system.verify_image(Path(args.media).expanduser(), info)
            progress("[verify] 本地系统文件 SHA-256 一致。")
        return None
    if args.source == "installed":
        progress("[EDL] 要求目标盘上 System 与本版完全一致。")
        return None
    source = installer_system.select(info, source=args.source, media=args.media)
    return SystemReader(installer_system.prepare(source, info, tools=tools, progress=progress))


def _finish_cache(system):
    try:
        if not installer_ui.confirm_cache_cleanup(system.source, system.size):
            progress("[缓存] 已保留系统镜像。")
            return
        installer_system.remove_cached_image(system)
    except FileNotFoundError:
        progress("[缓存] 此镜像已移除。")
    except ValueError:
        progress("[缓存] 镜像已变更，已保留当前文件。")
    except KeyboardInterrupt:
        progress("[缓存] 清理已中断。设备传输已完成。")
    except OSError as error:
        progress(f"[缓存] 清理失败，{error}。设备传输已完成。")
    else:
        progress("[缓存] 已清理本次使用的系统镜像。")


def _preview_install(args, info):
    if args.tcp:
        disk, _ = storage_target(args.storage, args.tcp, args.disk, args.peer_ip)
        progress(f"[TCP4] {disk.sector_count} × {disk.sector_size} B  Data={disk.data_bytes} B  "
                 f"backup GPT LBA={disk.backup_header_native_lba}")
    if args.source == "installed":
        description = "复用目标盘同版系统"
    else:
        source = installer_system.select(info, source=args.source, media=args.media)
        description = installer_system.preview(source, info)
    progress(f"[dry-run] {args.storage} · {args.transport} · {description}。首装将清空所选盘，执行需加 --yes。")


def _edl_tool(work):
    system, arch = host()
    if system not in ("macos", "linux"):
        raise ValueError("USB installation requires macOS or Linux on arm64 or x86_64")
    with zipfile.ZipFile(work / ARCHIVE) as archive:
        names = ("edl-ng", "libusb-1.0.dylib") if system == "macos" else ("edl-ng",)
        for name in names:
            (work / name).write_bytes(archive.read(f"edl-ng-{system}-{arch}/{name}"))
    edl = work / "edl-ng"
    edl.chmod(0o700)
    return edl


def _ready():
    progress("板端出现 Q8B listening 54572 后按回车开始传输。")
    if not sys.stdin.readline():
        raise RuntimeError("Terminal closed before the UEFI listener was ready")


def _tcp(args, esp, system, digests):
    if not args.tcp:
        progress(f"[TCP4] 先在 UEFI 运行 {RECEIVER} {args.storage}，将 --disk 与 --tcp BOARD_IP 交给安装器。")
        return
    layout, fingerprint = storage_target(args.storage, args.tcp, args.disk, args.peer_ip)
    plan = build_storage_plan(layout, fingerprint, action=args.action, esp=esp, system=system, digests=digests)
    progress(f"[TCP4] {layout.sector_count} × {layout.sector_size} B  Data={layout.data_bytes} B  "
             f"backup GPT LBA={layout.backup_header_native_lba}  records={len(plan.records)}")
    if args.yes:
        result = transfer(args.tcp, plan, progress, peer_ip=args.peer_ip, ready=_ready if sys.stdin.isatty() else None)
        progress("[TCP4] 写入 {written} B，匹配 {matched} B，发送 {sent} B，耗时 {elapsed} s".format(**result))


def _usb(args, esp, system, index, session, tools):
    if not args.yes:
        progress("[USB] 写入时通过 9008 探测实盘容量和设备标识。")
        return
    work = tools.work
    edl = _edl_tool(work)
    import storage_edl

    options = dict(esp=esp, edl=edl, loader=work / LOADER, location=args.location, work=work, progress=progress)
    if args.transport == "cable" and args.action == "install":
        import cable_fastboot

        fastboot = tools.executable("fastboot")
        cable_fastboot._run([fastboot], "--version", timeout=8)
        storage_edl.bootstrap(args.storage, **options)
        progress("[USB] 等待目标板重启到 System 写入服务。")
        cable_fastboot.transfer(system, index, storage=args.storage, session=session, fastboot=fastboot)
    else:
        result = storage_edl.deploy(args.storage, args.action, system=system, digests=index.read_bytes(), **options)
        progress("[EDL] 写入 {written_bytes} B，读回 {read_bytes} B".format(**result))


def _extract_reset(work, info):
    path = work / RESET
    export_reset(work / "esp.img", work / HANDOFF, path, expected=info["reset_sha256"])
    return path


def _export(args, work, info):
    name = TOOLS[args.tool]
    source = _extract_reset(work, info) if args.tool == "reset" else work / name
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        staged = Path(directory) / name
        shutil.copyfile(source, staged)
        staged.replace(args.output / name)
    progress(f"[EFI] {args.output / name}")
    if args.tool == "reset":
        progress("从已有系统的 EFI 分区运行，选 9 清除账户和文件。重启后再运行并选 8 完成。")
    elif args.tool == "receiver":
        progress(f"将文件放在板端可读的 FAT 卷，在 UEFI Shell 运行 {name} ufs 或 {name} nvme。")


def _build_image(args, directory, tools, info):
    import installer_media

    work = tools.work
    kind = IMAGES[args.kind]
    options = {}
    if kind == "install":
        source = installer_system.select(info, source=args.source, media=args.media)
        system = installer_system.prepare(source, info, tools=tools, progress=progress)
        options.update(system=system, reset=_extract_reset(work, info), runtime=info["runtime"])
    elif kind == "rescue":
        options["system"] = work / INDEX
    if kind != "minimal":
        options["boot"] = work / "esp.img"
    progress(f"[USB] 正在生成{installer_ui.USB_KINDS[args.kind]}…")
    installer_media.create(kind, directory, loader=work / RECOVERY_EFI, **options)
    progress(f"[USB] {directory / RECOVERY_IMAGES[kind]}")


def _usb_media(kit, args, tools, info):
    kind = IMAGES[args.kind]
    directory = args.release or args.output or kit.parent / "recovery" / kind
    if not args.release and not (args.verify_only or args.dry_run or args.write):
        if directory.resolve() == kit.parent:
            raise ValueError("请为 USB 镜像选择单独的输出目录，保留 Installer 的发布清单。")
        _unpack(tools.archive, tools.work, args, info)
        _build_image(args, directory, tools, info)
        if args.image_only:
            return
    with recovery_usb.open_release(directory) as release:
        if release.metadata["kind"] != kind:
            raise ValueError("选择的 U 盘用途与镜像目录不符。")
        if args.verify_only:
            progress(f"[USB] {release.metadata['image']}  SHA-256 {release.metadata['sha256']}")
            return
        if args.interactive:
            disk = installer_ui.choose_usb(release)
            recovery_usb.deploy(release, write=True, target=disk.name, confirm_id=disk.identity(release),
                                confirm_bytes=disk.capacity)
        else:
            recovery_usb.deploy(release, write=args.write, target=args.target, confirm_id=args.confirm_id,
                                confirm_bytes=args.confirm_bytes)
        if args.interactive or args.write:
            progress({"install": "从 U 盘启动选 3。制卷重启后再次从同一 U 盘启动选 8，完成后拔盘。",
                      "repair": "从 U 盘启动选 4 修复同版引导，保留个人数据。",
                      "network": "从 U 盘启动选 5 安装或 6 更新与修复，电脑上选择有线网络。"}[args.kind])


def run(kit: Path, args):
    with tempfile.TemporaryDirectory(prefix="QcomMacos-") as directory, zipfile.ZipFile(kit) as archive:
        work = Path(directory)
        info = _metadata(archive)
        tools = HostTools(archive, work, info)
        interactive = args is None
        if interactive:
            words = installer_ui.wizard(info, installer_system.image_path(info), installer_system.configured_source(info))
            args = arguments(words)
        if args.action == "devices":
            devices = installer_ui.discover(include_edl="edl" in info["transports"])
            if args.json:
                print(json.dumps(devices, ensure_ascii=False))
            else:
                installer_ui.describe(devices)
            return
        if args.action == "download":
            output = args.output or installer_system.cache_directory()
            source = installer_system.select(info, source=args.source, output=output)
            target = installer_system.prepare(source, info, tools=tools, output=output, progress=progress)
            progress(f"[System] {target}")
            return
        if args.action == "usb":
            return _usb_media(kit, args, tools, info)
        if args.action in install_options.ACTIONS and args.transport not in info["transports"]:
            raise ValueError(f"本发行包支持的通道为 {', '.join(info['transports'])}")
        if args.action == "install" and not interactive:
            if not args.yes:
                return _preview_install(args, info)
            if args.tcp:
                storage_target(args.storage, args.tcp, args.disk, args.peer_ip)
        _unpack(archive, work, args, info)
        if args.action == "export":
            return _export(args, work, info)
        system = _system(args, info, tools)
        using_cache = system is not None and installer_system.uses_managed_cache(
            system.source, info, media=args.media, source=args.source)
        if interactive and args.action in install_options.ACTIONS:
            args = arguments(installer_ui.connect(info, args))
        esp = work / "esp.img"
        index = work / INDEX
        session = None
        if args.action == "verify":
            _extract_reset(work, info)
            tools.verify(cable="cable" in info["transports"])
            progress("[verify] 已离线核对安装器和 Apple 系统来源清单。")
            progress("[verify] 内置工具 " + "、".join(f"{name} {v}" for name, v in info["host_tools"].items()))
            progress(f"[verify] {info['system_build']}  {', '.join(info['transports'])}  EFI={info['sha256']['esp.img']}")
            return
        progress(f"[QcomMacos] {args.action}  {args.storage}  {args.transport}")
        if args.action in ("install", "reset"):
            if args.action == "install":
                progress("首装将重建目标盘分区，板端将快速格式化 Data。")
                if args.transport == "cable":
                    session = secrets.token_hex(16)
            else:
                progress("重置将核对已有分区和同版系统，写入同版引导，重启后清空账户与文件。")
            prepared = work / "install.img"
            materialize(esp, work / HANDOFF, prepared, session=session)
            esp = prepared
        else:
            progress("核对 GPT 和同版 System，仅更新 EFI，保留 APFS Data。")
        if args.transport == "tcp":
            _tcp(args, esp, system, index.read_bytes())
        else:
            _usb(args, esp, system, index, session, tools)
        if not args.yes:
            progress("[dry-run] 本地预演完成，写入需加 --yes。")
        elif args.action in ("install", "reset"):
            progress("传输完成。请从目标盘启动，等待 APFS 制卷和自动重启，随后在设置助理建账。")
        else:
            progress("EFI 写入与回读完成。请按板端提示启动 macOS。")

    if args.yes and args.action == "install" and using_cache:
        _finish_cache(system)


def main(argv=None):
    try:
        words = sys.argv[1:] if argv is None else argv
        if not words and not sys.stdin.isatty():
            words = ["--help"]
        run(Path(sys.argv[0]).resolve(), arguments(words) if words else None)
        return 0
    except (KeyboardInterrupt, EOFError):
        print("操作已取消。", file=sys.stderr)
        return 130
    except (ValueError, KeyError, TypeError, OSError, RuntimeError, subprocess.SubprocessError,
            zipfile.BadZipFile) as error:
        print(f"[QcomMacos] {error}", file=sys.stderr)
        return 1
