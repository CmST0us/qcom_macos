"""Send one locally approved QcomMacos installation to a UEFI TCP4 receiver."""
from __future__ import annotations

from contextlib import contextmanager
import hashlib
from ipaddress import IPv4Address
import re
import socket
from struct import Struct
import time

from apfs_partition import MAX_BLOCKS
from nvme_layout import NvmeLayout
from release_names import INSTALLER_EFI
from storage_geometry import NativeGeometry, native_layout
from storage_plan import CHECK, MEDIA, WRITE, ZERO, Plan

PORT = 54572
MESSAGE = Struct("<II")
LENGTH = Struct("<I")
TOTAL = Struct("<Q")
DISK = re.compile(r"(512|4096):([1-9][0-9]{0,19}):([0-9a-fA-F]{64})")


def _unicast(address):
    ip = IPv4Address(address)
    if (ip.is_unspecified or ip.is_loopback or ip.is_multicast or int(ip) >= 0xf0000000
            or int(ip) >> 24 == 0):
        raise ValueError("Expected a unicast IPv4 address")
    return str(ip)


def _probe(address, disk, peer_ip, command):
    """Parse the single token printed by the local, read-only EFI probe."""
    board = _unicast(address)
    if peer_ip is not None and _unicast(peer_ip) == board:
        raise ValueError("Board and peer must have distinct addresses")
    match = DISK.fullmatch(disk) if isinstance(disk, str) else None
    if not match:
        raise ValueError(f"Use the complete --disk value printed by {command}")
    identity = bytes.fromhex(match[3])
    if not any(identity):
        raise ValueError("Expected a nonzero storage fingerprint")
    return int(match[1]), int(match[2]), identity


def target(address: str, disk: str, peer_ip=None) -> tuple[NvmeLayout, bytes]:
    """Original J3 installer with prebuilt sparse APFS Data."""
    size, count, identity = _probe(address, disk, peer_ip, "Q8BNvmeInstall.efi")
    layout = NvmeLayout(size, count)
    if layout.data_pages > MAX_BLOCKS:
        raise ValueError("Unsupported NVMe capacity or fingerprint")
    return layout, identity


def storage_target(storage: str, address: str, disk: str, peer_ip=None) -> tuple[NativeGeometry, bytes]:
    """Use the explicitly selected probe even when both media have 4 KiB sectors."""
    if storage not in MEDIA:
        raise ValueError("Specify --storage ufs or --storage nvme")
    size, count, identity = _probe(address, disk, peer_ip, f"{INSTALLER_EFI} {storage}")
    return native_layout(storage, size, count), identity


def _receive(connection, count):
    result = bytearray()
    while len(result) < count:
        chunk = connection.recv(count - len(result))
        if not chunk:
            raise ConnectionError("UEFI disconnected before the final readback acknowledgement")
        result.extend(chunk)
    return bytes(result)


def _message(connection, index, allowed):
    kind, number = MESSAGE.unpack(_receive(connection, MESSAGE.size))
    if number != index or kind not in allowed:
        raise ValueError(f"Unexpected UEFI response {kind}/{number} at {index}")
    return kind


@contextmanager
def _connect(address, source):
    """A socket can open and immediately close while the board is still in the shell.

    Retry only before receiving the first greeting byte. After that point the
    one-shot receiver owns the session and the operation must not be replayed.
    """
    deadline = time.monotonic() + 180
    while time.monotonic() < deadline:
        try:
            connection = socket.create_connection((address, PORT), timeout=3, source_address=(source, 0))
        except (TimeoutError, socket.timeout, ConnectionRefusedError, ConnectionResetError):
            time.sleep(1)
            continue
        with connection:
            connection.settimeout(5)
            try:
                greeting = connection.recv(1, socket.MSG_PEEK)
            except (TimeoutError, socket.timeout, ConnectionResetError):
                greeting = b""
            if greeting:
                yield connection
                return
        time.sleep(1)
    raise TimeoutError("UEFI did not send the installation greeting in time")


def _require_tcp_plan(plan: Plan) -> None:
    # The V2 receiver accepts only WRITE/ZERO for System during installation.
    if not plan.legacy and plan.action == "install" and any(record.op == CHECK for record in plan.records):
        raise ValueError("TCP4 install requires a System image. Use EDL to reuse an installed System.")


def transmit(connection, plan: Plan, progress) -> dict:
    """UEFI requests sequential WRITE payloads only. A final F follows media flush and recheck."""
    _require_tcp_plan(plan)
    plan.check_inputs()
    digest = hashlib.sha256(plan.manifest).digest()
    _message(connection, 1, b"H")
    if _receive(connection, 64) != plan.fingerprint + digest:
        raise ValueError("UEFI target or locally approved plan differs")
    connection.sendall(LENGTH.pack(len(plan.manifest)) + plan.manifest)

    count = len(plan.records)
    matched = written = sent = 0
    start = time.monotonic()
    for index, record in enumerate(plan.records):
        allowed = {CHECK: b"S", WRITE: b"SD", ZERO: b"SV"}[record.op]
        response = _message(connection, index, allowed)
        if response == ord("S"):
            matched += record.size
        else:
            if response == ord("D"):
                connection.sendall(plan.payload(index))
                sent += record.size
                _message(connection, index, b"V")
            written += record.size
        if (index + 1) % 128 == 0 or index + 1 in (1, plan.commit, count):
            progress(f"Records {index + 1}/{count}, matched={matched}, sent={sent} bytes")

    _message(connection, count, b"R")
    plan.check_inputs()
    progress("Confirming buffered EFI after verification")
    connection.sendall(digest)
    _message(connection, count, b"F")
    actual, = TOTAL.unpack(_receive(connection, TOTAL.size))
    if written != actual:
        raise ValueError("Board write accounting differs from the acknowledged records")
    return dict(records=count, written=written, matched=matched, sent=sent,
                elapsed=round(time.monotonic() - start, 2))


def transfer(address: str, plan: Plan, progress, *, peer_ip=None, ready=None) -> dict:
    """Only retry opening the socket. Re-running an interrupted operation needs local approval."""
    _require_tcp_plan(plan)
    command = "Q8BNvmeInstall.efi" if plan.legacy else f"{INSTALLER_EFI} {plan.storage}"
    mode = plan.action
    digest = hashlib.sha256(plan.manifest).hexdigest()
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as route:
        route.connect((address, PORT))
        source = route.getsockname()[0]
    # With source NAT, the local bind address and the address observed by
    # the EFI listener differ. Preserve both restrictions independently.
    peer = _unicast(peer_ip) if peer_ip is not None else source
    if source == address or peer == address:
        raise ValueError("Board and host must have distinct addresses")
    if mode == "reset":
        progress("恢复出厂设置会清除账户与文件。请在目标板 UEFI Shell 运行下方 reset 命令。")
    else:
        progress("Run this command in the target board's UEFI Shell")
    progress(f"{command} {mode} {address} {peer} {digest}")
    # Preconnecting through a NAT can leave half-open flows queued ahead
    # of the real client on a one-shot EFI listener.
    if ready is not None:
        ready()
    with _connect(address, source) as connection:
        connection.settimeout(180)
        connection.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        return transmit(connection, plan, progress)
