"""Shared argument rules for unixnu, Make and the portable installer."""
import argparse


class SingleValue(argparse.Action):
    """A later option must never silently change the disk, channel or endpoint."""

    def __call__(self, parser, namespace, values, option_string=None):
        if getattr(namespace, self.dest, None) is not None or not values:
            raise argparse.ArgumentError(self, "Specify one non-empty value")
        setattr(namespace, self.dest, values)


ACTIONS = ("install", "update", "repair", "reset")


def add_options(parser, action, *, development=True):
    choices = ["edl", "tcp", "cable"]
    if action == "install" and development:
        choices.append("ram-fastboot")
    parser.add_argument("--transport", action=SingleValue, choices=choices,
                        help="选择传输通道。提供 --tcp 时使用 UEFI TCP4，默认使用 EDL")
    parser.add_argument("--location", action=SingleValue, help="EDL 下载口的 macOS USB locationID 或 Linux sysfs 端口")
    parser.add_argument("--tcp", "--board-ip", action=SingleValue, metavar="BOARD_IP", help="板端 UEFI 的 IPv4 地址")
    parser.add_argument("--peer-ip", action=SingleValue, help="地址转换时板端看到的发送主机 IPv4 地址")
    parser.add_argument("--disk", action=SingleValue, help="板端打印的扇区大小:扇区数:指纹")
    if action != "reset":
        media = parser.add_mutually_exclusive_group()
        local = "本地 IPSW、原始 DMG 目录或 System IMG" if action == "install" else "核对已有 System IMG"
        media.add_argument("--media", action=SingleValue, help=local)
        if action == "install":
            media.add_argument("--source", action=SingleValue, help="apple、恢复包地址、本地路径或 installed（EDL 复用盘上同版系统）")
    parser.set_defaults(media=None, source=None)
    if action == "install" and development:
        parser.add_argument("--ram-manifest", action=SingleValue, metavar="JSON",
                            help="仅开发模式使用厂商 Sahara 引导包")
        parser.add_argument("--data-image", action=SingleValue, help="仅旧版 J3 安装器使用预制 APFS 卷")
    write = parser.add_mutually_exclusive_group()
    write.add_argument("--yes", action="store_true", help="执行设备写入")
    write.add_argument("--dry-run", action="store_true", help="仅在本地检查安装介质（默认）")


def resolve(storage, action, args):
    if storage not in ("nvme", "ufs") or action not in ACTIONS:
        raise ValueError("Select one storage medium and one installation action")
    if not isinstance(args, argparse.Namespace):
        parser = argparse.ArgumentParser(prog=f"unixnu {action}", allow_abbrev=False)
        add_options(parser, action)
        args = parser.parse_args(args)
    transport = args.transport or ("tcp" if args.tcp else "edl")
    if args.source == "installed" and transport != "edl":
        raise ValueError("--source installed 仅适用于 EDL 同版重装")
    data = getattr(args, "data_image", None)
    manifest = getattr(args, "ram_manifest", None)
    if manifest and transport != "ram-fastboot":
        raise ValueError("--ram-manifest requires --transport ram-fastboot")
    if data and (storage != "nvme" or transport not in ("edl", "tcp") or args.media or args.source):
        raise ValueError("--data-image is only for the legacy NVMe installer")
    if transport == "tcp":
        if args.location or bool(args.tcp) != bool(args.disk) or (not args.tcp and (args.yes or args.peer_ip)):
            raise ValueError("UEFI TCP requires --tcp BOARD_IP and --disk together, without --location")
    elif args.tcp or args.disk or args.peer_ip:
        raise ValueError("Use --tcp BOARD_IP and --disk together for UEFI TCP4, or --location for EDL")
    if transport == "ram-fastboot":
        if args.location and not manifest:
            raise ValueError("--location selects an EDL port and requires --ram-manifest for ram-fastboot")
        if args.media or args.source:
            raise ValueError("The development RAM bootstrap uses a local raw System")
    flags = []
    for key, value in (("--tcp", args.tcp), ("--disk", args.disk), ("--peer-ip", args.peer_ip),
                       ("--location", args.location), ("--media", args.media), ("--source", args.source),
                       ("--data-image", data), ("--ram-manifest", manifest)):
        if value is not None:
            flags.extend((key, value))
    flags.append("--yes" if args.yes else "--dry-run")
    return transport, flags
