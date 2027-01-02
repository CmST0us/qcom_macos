"""Portable Q8B installation entry point. Only the selected transport touches a device."""
from __future__ import annotations

import argparse
import hashlib
import json
import lzma
from pathlib import Path
import platform
import secrets
import sys
import tempfile
import zipfile

import install_options
from install_boot import ESP_BYTES, materialize
from storage_plan import MEDIA, build_storage_plan
from storage_tcp import storage_target, transfer
from recovery_content import INDEX, SYSTEM_BYTES, SystemReader
from recovery_usb import SYSTEM_INDEX
from release_names import INSTALLER_EFI as RECEIVER, INSTALLER_ZIP as KIT, RESET_DATA_EFI as RESET
from shngroot import IMAGE_SHA256
from ufs_layout import ARCHIVE, LAYOUT_VERSION, LOADER, TOOL_PINS


FORMAT = "q8b-storage-kit-v2"
HANDOFF = "handoff.bin"
SYSTEM = f"macos-system-{IMAGE_SHA256}.simg.xz"
MODULES = ("storage_kit", "release_names", "install_options", "install_boot", "storage_plan", "storage_tcp", "nvme_layout",
           "nvme_install", "storage_geometry", "recovery_content", "recovery_usb", "shngroot",
           "ufs_layout", "ufs_sparse", "apfs_partition", "artifact_publish")
USB_MODULES = ("q8b_edl", "storage_firehose", "storage_edl", "cable_edl", "cable_fastboot")


def progress(message):
    print(message, flush=True)


def arguments(argv):
    parser = argparse.ArgumentParser(prog=KIT, allow_abbrev=False, description="Q8B macOS 安装、更新与 EFI 修复")
    commands = parser.add_subparsers(dest="action", required=True)
    for action, label in (("install", "重新分区并在板端快速格式化 Data"),
                          ("update", "同版系统更新 EFI"), ("repair", "从发布包恢复同版 EFI")):
        command = commands.add_parser(action, help=label, description=label, allow_abbrev=False)
        command.add_argument("--storage", choices=MEDIA, action=install_options.SingleValue, required=True)
        install_options.add_options(command, action, development=False)
    verify = commands.add_parser("verify", help="离线检查发布包和可用的系统介质", allow_abbrev=False)
    verify.add_argument("--media", action=install_options.SingleValue)
    # The original compact UFS ZIP used a leading flag instead of a subcommand.
    if argv and argv[0] in ("--install", "--update"):
        argv = [argv[0][2:], "--storage", "ufs", *argv[1:]]
    args = parser.parse_args(argv)
    if args.action != "verify":
        args.transport, _ = install_options.resolve(args.storage, args.action, args)
    return args


def _copy(source, destination, expected):
    digest = hashlib.sha256()
    with destination.open("xb") as output:
        while chunk := source.read(4 << 20):
            digest.update(chunk)
            output.write(chunk)
    if digest.hexdigest() != expected:
        raise ValueError(f"Installation payload digest mismatch: {destination.name}")


def _unpack(archive, work, args):
    """Only materialize the named files needed for this action."""
    info = json.loads(archive.read("release.json"))
    if (info["format"] != FORMAT or info["layout_version"] != LAYOUT_VERSION
            or info["data_mode"] != "on-board" or info["storage"] != list(MEDIA)
            or info["system"]["sha256"] != IMAGE_SHA256 or info["system"]["bytes"] != SYSTEM_BYTES):
        raise ValueError("Incompatible Q8B installation kit")
    files = info["sha256"]
    if files[INDEX] != SYSTEM_INDEX or archive.getinfo("esp.img").file_size != ESP_BYTES:
        raise ValueError("Mismatched System index or EFI size")
    names = ["esp.img", "esp.json", INDEX]
    if args.action in ("install", "verify"):
        names.append(HANDOFF)
    if args.action == "verify":
        names.append(RECEIVER)
    elif args.transport not in info["transports"]:
        raise ValueError(f"This release supplies {', '.join(info['transports'])}. Rebuild with the EDL tools for USB.")
    include_tools = "edl" in info["transports"] if args.action == "verify" else args.transport in ("edl", "cable")
    if include_tools:
        names.extend(TOOL_PINS)
    for name in names:
        with archive.open(name) as source:
            _copy(source, work / name, TOOL_PINS.get(name, files[name]))
    if json.loads((work / "esp.json").read_bytes())["sha256"] != files["esp.img"]:
        raise ValueError("EFI differs from its release receipt")
    return info


def _system(args, folder, info):
    if args.action in ("update", "repair") and not args.media:
        return None
    path = Path(args.media) if args.media else folder / SYSTEM
    if not args.media and not path.exists():
        if args.action == "verify":
            progress("[verify] 仅核对了安装包。空盘首装还需要同版 System XZ。")
            return None
        if args.transport == "edl":
            progress("[EDL] 未提供 XZ，首装要求盘上 System 已与本版完全一致。")
            return None
        raise ValueError(f"首次安装需要 {SYSTEM}，请放在 ZIP 旁或指定 --media")
    reader = SystemReader(path, index=info["system"])
    if args.action == "verify":
        digest = hashlib.sha256()
        with path.open("rb") as stream:
            while chunk := stream.read(4 << 20):
                digest.update(chunk)
        if digest.hexdigest() != info["system"]["compressed_sha256"]:
            raise ValueError("System XZ digest mismatch")
        progress("[verify] System XZ 摘要一致。")
    return reader if args.action == "install" else None


def _edl_tool(work):
    system = {"darwin": "macos", "linux": "linux"}.get(sys.platform)
    arch = {"arm64": "arm64", "aarch64": "arm64", "x86_64": "x64", "amd64": "x64"}.get(platform.machine().lower())
    if not system or not arch:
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


def _usb(args, esp, system, index, session, work):
    if not args.yes:
        progress("[USB] 写入时通过 9008 探测实盘容量和设备标识。")
        return
    edl = _edl_tool(work)
    import storage_edl

    options = dict(esp=esp, edl=edl, loader=work / LOADER, location=args.location, work=work, progress=progress)
    if args.transport == "cable" and args.action == "install":
        import cable_fastboot

        cable_fastboot._binary()
        storage_edl.bootstrap(args.storage, **options)
        progress("[USB] 等待 Q8B 重启到 System 写入服务。")
        cable_fastboot.transfer(system, index, storage=args.storage, session=session)
    else:
        result = storage_edl.deploy(args.storage, args.action, system=system, digests=index.read_bytes(), **options)
        progress("[EDL] 写入 {written_bytes} B，读回 {read_bytes} B".format(**result))


def run(kit: Path, args):
    with tempfile.TemporaryDirectory(prefix="q8b-install-") as directory:
        work = Path(directory)
        with zipfile.ZipFile(kit) as archive:
            info = _unpack(archive, work, args)
        system = _system(args, kit.parent, info)
        esp = work / "esp.img"
        index = work / INDEX
        session = None
        if args.action == "verify":
            progress(f"[verify] {info['system_build']}  {', '.join(info['transports'])}  EFI={info['sha256']['esp.img']}")
            return
        progress(f"[Q8B] {args.action}  {args.storage}  {args.transport}")
        if args.action == "install":
            progress("首装将重建目标盘分区，板端将快速格式化 Data。")
            if args.transport == "cable":
                session = secrets.token_hex(16)
            prepared = work / "install.img"
            materialize(esp, work / HANDOFF, prepared, session=session)
            esp = prepared
        else:
            progress("核对 GPT 和同版 System，仅更新 EFI，保留 APFS Data。")
        if args.transport == "tcp":
            _tcp(args, esp, system, index.read_bytes())
        else:
            _usb(args, esp, system, index, session, work)
        if not args.yes:
            progress("[dry-run] 本地预演完成，写入需加 --yes。")
        elif args.action == "install":
            progress("传输完成。请按板端提示启动，等待 APFS 制卷和自动重启，随后在设置助理建账。")
        else:
            progress("EFI 写入与回读完成。请按板端提示启动 macOS。")


def main(argv=None):
    try:
        args = arguments(sys.argv[1:] if argv is None else argv)
        run(Path(sys.argv[0]).resolve(), args)
        return 0
    except (ValueError, KeyError, TypeError, OSError, RuntimeError, zipfile.BadZipFile, lzma.LZMAError) as error:
        print(f"[Q8B] {error}", file=sys.stderr)
        return 1
