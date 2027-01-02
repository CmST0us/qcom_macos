"""QcomMacos Installer 的只读设备清单，供 devices 和交互引导共用。"""
import subprocess
import sys
from xml.parsers.expat import ExpatError


_INVENTORY_ERRORS = (ImportError, OSError, RuntimeError, subprocess.SubprocessError,
                     ValueError, TypeError, LookupError, AttributeError, ExpatError)


def _edl_ports(warnings):
    if sys.platform not in ("darwin", "linux"):
        warnings.append("EDL 9008 端口查询需要 macOS 或 Linux。")
        return []

    # The EDL transport is optional in the installer and imports POSIX locking support.
    import qcom_macos_edl

    devices = list(qcom_macos_edl._usb_devices())
    ports = sorted(hex(port) if sys.platform == "darwin" else port
                   for product, port, _ in devices if product == 0x9008)
    if any(product == 0x900E for product, _, _ in devices):
        warnings.append("检测到 900E 崩溃转储设备，请断开该设备或让它重新进入 EDL 9008 模式。")
    if len(ports) > 1:
        warnings.append("检测到多个 9008 端口，使用 EDL 前请只连接一台目标设备。")
    return ports


def discover(*, include_edl: bool = True) -> dict:
    """按主机可用能力列出 EDL 端口和可移动盘，容量单位为字节。"""
    warnings = []
    edl = []
    usb = []
    if include_edl:
        try:
            edl = _edl_ports(warnings)
        except _INVENTORY_ERRORS as error:
            warnings.append(f"无法查询 EDL 9008 端口（{type(error).__name__}）。")

    try:
        import recovery_usb

        disks = sorted(recovery_usb.inventory(), key=lambda disk: disk.name)
        usb = [{"name": disk.name, "model": disk.model, "capacity": disk.capacity} for disk in disks]
    except _INVENTORY_ERRORS as error:
        warnings.append(f"无法查询 USB 可移动盘（{type(error).__name__}）。")
    return {"edl": edl, "usb": usb, "warnings": warnings}
