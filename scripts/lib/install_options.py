"""Public installation arguments shared by unixnu and the Make adapter."""
import argparse


class SingleValue(argparse.Action):
    """A later option must never silently change the disk, channel or endpoint."""

    def __call__(self, parser, namespace, values, option_string=None):
        if getattr(namespace, self.dest, None) is not None or not values:
            raise argparse.ArgumentError(self, "Specify one non-empty value")
        setattr(namespace, self.dest, values)


def add_options(parser, action):
    parser.add_argument("--transport", action=SingleValue, choices=("edl", "tcp"), help="选择 EDL 或 UEFI TCP4")
    parser.add_argument("--location", action=SingleValue, help="EDL 下载口的 macOS USB locationID 或 Linux sysfs 端口")
    parser.add_argument("--tcp", "--board-ip", action=SingleValue, metavar="BOARD_IP", help="J3 安装器显示的板端 IPv4 地址")
    parser.add_argument("--peer-ip", action=SingleValue, help="地址转换时板端看到的发送主机 IPv4 地址")
    parser.add_argument("--disk", action=SingleValue, help="板端打印的 NVMe 扇区大小:扇区数:指纹")
    parser.add_argument("--media", action=SingleValue, help="UFS 安装包配套的系统 .simg.xz")
    if action == "install":
        parser.add_argument("--data-image", action=SingleValue, help="与目标 NVMe 容量匹配的空白 APFS 稀疏镜像")
    write = parser.add_mutually_exclusive_group()
    write.add_argument("--yes", action="store_true", help="执行设备写入")
    write.add_argument("--dry-run", action="store_true", help="仅在本地校验安装介质（默认）")


def resolve(storage, action, args):
    if not isinstance(args, argparse.Namespace):
        parser = argparse.ArgumentParser(prog=f"unixnu {action}", allow_abbrev=False)
        add_options(parser, action)
        args = parser.parse_args(args)
    transport = args.transport or ("tcp" if storage == "nvme" and args.location is None else "edl")
    flags = ["--yes" if args.yes else "--dry-run"]
    data = getattr(args, "data_image", None)
    if storage == "ufs":
        if transport != "edl" or any(v is not None for v in (args.tcp, args.disk, args.peer_ip, data)):
            raise ValueError("UFS requires EDL. Use --location and optionally --media")
        if args.location is not None:
            flags.extend(("--location", args.location))
        if args.media is not None:
            flags.extend(("--media", args.media))
    elif storage == "nvme":
        if args.media is not None:
            raise ValueError("--media applies to the UFS installation kit")
        if transport == "tcp":
            if args.location or bool(args.tcp) != bool(args.disk) or (not args.tcp and (args.yes or args.peer_ip)):
                raise ValueError("UEFI TCP requires --tcp BOARD_IP and --disk together, without --location")
            endpoint = ["--tcp", args.tcp, "--disk", args.disk] if args.tcp else []
            if args.peer_ip is not None:
                endpoint.extend(("--peer-ip", args.peer_ip))
            flags = endpoint + flags
        else:
            if any(v is not None for v in (args.tcp, args.disk, args.peer_ip)):
                raise ValueError("Use --tcp BOARD_IP and --disk together, or --location for EDL")
            if args.yes and not args.location:
                raise ValueError("Specify --location for NVMe writes over EDL")
            if args.location is not None:
                flags = ["--location", args.location, *flags]
        if data is not None:
            flags.extend(("--data-image", data))
    else:
        raise ValueError("Installation requires one disk type")
    return transport, flags
