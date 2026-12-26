"""Optional IPv4 peer for the Q8B RAM trial. Only counts survive a session."""
from collections import Counter, deque
from contextlib import contextmanager
import errno
import os
import re
import select
import socket
import struct
import subprocess
import time
import zlib


MAX_FRAME = 1514
_NET = re.compile(rb"NET ([1-9][0-9]{1,3}) ([0-9a-f]{8}) ([0-9a-f]{28,3028})")
DHCP_TYPES = {1: "discover", 2: "offer", 3: "request", 5: "ack", 6: "nak"}


def write_payload(fd, frame):
    # The board has a 64-byte FIFO and no hardware flow control. Never
    # catch up on a late write by sending two blocks back to back.
    data = memoryview(frame.hex().encode("ascii"))
    deadline = time.monotonic() + 1.5
    while data:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([], [fd], [], remaining)[1]:
            return False
        try:
            sent = os.write(fd, data[:32])
        except BlockingIOError:
            continue
        if not sent:
            return False
        data = data[sent:]
        if data:
            time.sleep(0.005)
    return True


def dhcp_class(payload):
    if payload[236:240] != b"\x63\x82\x53\x63":
        return "bootp"
    offset = 240
    while offset < len(payload):
        code = payload[offset]
        offset += 1
        if code == 0:
            continue
        if code == 255 or offset >= len(payload):
            break
        size = payload[offset]
        offset += 1
        if offset + size > len(payload):
            break
        if code == 53 and size == 1:
            return "dhcp_" + DHCP_TYPES.get(payload[offset], "other")
        offset += size
    return "dhcp"


def protocol(frame):
    """Count only Ethernet/IP transport classes. Keep addresses and data off disk."""
    if frame[12:14] == b"\x08\x06":
        return "arp"
    if len(frame) < 34 or frame[12:14] != b"\x08\x00" or frame[14] >> 4 != 4:
        return "other"
    offset = 14 + (frame[14] & 15) * 4
    if offset < 34 or len(frame) < offset + 8 or int.from_bytes(frame[20:22], "big") & 0x1fff:
        return "ipv4"
    if frame[23] == 17:
        source, destination, length = struct.unpack_from("!HHH", frame, offset)
        if length < 8 or offset + length > len(frame):
            return "ipv4"
        if {source, destination} == {67, 68}:
            return dhcp_class(frame[offset + 8:offset + length])
        if 53 in (source, destination):
            return "dns"
    if frame[23] == 6:
        return "tcp"
    return "ipv4"


class SerialNetwork:
    def __init__(self, peer, worker=None):
        self.peer = peer
        self.worker = worker
        self.stats = Counter()
        self.queue = deque(maxlen=32)
        self.reset()

    def reset(self):
        self.queue.clear()
        self.up = False
        self.next_heartbeat = 0
        self.pending = None
        self.sent = None

    def summary(self):
        counters = " ".join(f"{k}={v}" for k, v in sorted(self.stats.items()))
        return f"NETSTAT up={int(self.up)} {counters}".rstrip()

    def from_guest(self, body):
        match = _NET.fullmatch(body)
        if not match or len(match[3]) != 2 * int(match[1]):
            self.stats["invalid"] += 1
            return
        data = bytes.fromhex(match[3].decode("ascii"))
        if zlib.crc32(data) != int(match[2], 16):
            self.stats["invalid"] += 1
            return
        try:
            self.peer.send(data)
        except OSError as exc:
            if exc.errno not in (errno.ENOBUFS, errno.EAGAIN, errno.EWOULDBLOCK):
                raise
            self.stats["host_drops"] += 1
            return
        self.stats["tx_" + protocol(data)] += 1

    def from_host(self):
        data = self.peer.recv(MAX_FRAME + 1)
        if not 14 <= len(data) <= MAX_FRAME or len(self.queue) == self.queue.maxlen:
            self.stats["guest_drops"] += 1
            return
        self.queue.append(data)

    def request(self, now):
        if self.pending is not None:
            return None
        if now >= self.next_heartbeat:
            self.pending = b""
            return bytes((4, 1))
        if self.up and self.queue:
            self.pending = self.queue.popleft()
            self.sent = None
            return struct.pack("<BBHI", 4, 2, len(self.pending), zlib.crc32(self.pending))
        return None

    def ready(self, fd):
        if self.pending and self.sent is None:
            self.sent = write_payload(fd, self.pending)
            if not self.sent:
                self.stats["short"] += 1

    def acknowledge(self, ok, now):
        if self.pending == b"":
            if self.up != ok:
                print("串口网络已连接" if ok else "串口网络等待重连")
            self.up = ok
            self.next_heartbeat = now + (5 if ok else 2)
        elif self.pending:
            if ok and self.sent:
                self.stats["rx_" + protocol(self.pending)] += 1
            else:
                self.stats["rejected"] += 1
        self.pending = None


@contextmanager
def network_peer(program):
    if not program:
        yield None
        return
    peer, child = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    with peer, child:
        peer.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 64 * 1024)
        peer.setblocking(False)
        worker = subprocess.Popen([program], stdin=child)
        child.close()
        try:
            yield SerialNetwork(peer, worker)
        finally:
            if worker.poll() is None:
                try:
                    peer.send(b"")
                    worker.wait(timeout=2)
                except (OSError, subprocess.TimeoutExpired):
                    worker.terminate()
                    try:
                        worker.wait(timeout=2)
                    except subprocess.TimeoutExpired:
                        worker.kill()
                        worker.wait()
            if worker.returncode:
                print(f"串口网络进程退出码 {worker.returncode}")
