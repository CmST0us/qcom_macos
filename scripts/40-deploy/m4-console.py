#!/usr/bin/env python3
"""Local Q8B debug UART. Bind commands to a live, tagged M4 trial."""
from collections import deque
from contextlib import contextmanager
import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import select
import struct
import sys
import termios
import time
import tty
import zlib

TOP = Path(__file__).resolve().parents[2]
TRIAL = TOP / "build/m3b/trial"
sys.path.insert(0, str(TOP / "scripts/lib"))
from m4_graphics import write_png  # noqa: E402
from m4_uart_net import network_peer  # noqa: E402

KEYS = {"enter": 40, "escape": 41, "backspace": 42, "tab": 43, "space": 44,
        "right": 79, "left": 80, "down": 81, "up": 82}
KEYS.update({chr(97 + n): 4 + n for n in range(26)})
KEYS.update({str((i + 1) % 10): 30 + i for i in range(10)})
PREVIEWS = {"small": (320, 180), "frame": (640, 360)}
REQUEST_TIMEOUT = 6


@contextmanager
def serial_port(path):
    fd = os.open(path, os.O_RDWR | os.O_NONBLOCK | os.O_NOCTTY)
    try:
        before = termios.tcgetattr(fd)
        fcntl.ioctl(fd, termios.TIOCEXCL)
        try:
            tty.setraw(fd)
            attrs = termios.tcgetattr(fd)
            attrs[4] = attrs[5] = termios.B115200
            attrs[2] |= termios.CLOCAL | termios.CREAD
            attrs[2] &= ~(termios.HUPCL | termios.CRTSCTS)
            termios.tcsetattr(fd, termios.TCSANOW, attrs)
            termios.tcflush(fd, termios.TCIFLUSH)
            yield fd
        finally:
            termios.tcsetattr(fd, termios.TCSANOW, before)
    finally:
        os.close(fd)


def command(text, tag, sequence):
    match text.lower().split():
        case ["frame"]:
            payload = bytes((3, 3))
        case ["small"]:
            payload = bytes((3, 6))
        case ["key", key] if key in KEYS:
            payload = bytes((1, 0, KEYS[key]))
        case ["shift", key] if key in KEYS:
            payload = bytes((1, 2, KEYS[key]))
        case [operation, x, y] if operation in ("click", "move"):
            x, y = int(x), int(y)
            if not (0 <= x < 1920 and 0 <= y < 1080):
                raise ValueError("坐标超出 1920×1080")
            payload = struct.pack("<BBHH", 2, int(operation == "click"),
                                  round(x * 32767 / 1919), round(y * 32767 / 1079))
        case _:
            raise ValueError("支持 frame、small、key 键名、shift 键名、move x y、click x y 和 quit")
    return request_packet(payload, tag, sequence)


def request_packet(payload, tag, sequence):
    msg = struct.pack("<4s8sI8s", b"Q8I1", tag[4:].encode(), sequence, payload)
    return msg + struct.pack("<I", zlib.crc32(msg))


def save_preview(path, width, height, packed, checksum):
    if (width, height) not in PREVIEWS.values() or zlib.crc32(packed) != checksum:
        raise ValueError("串口预览尺寸或 CRC32 不符")
    expected = width * height * 2
    decoder = zlib.decompressobj()
    pixels = decoder.decompress(packed, expected + 1)
    if len(pixels) != expected or not decoder.eof or decoder.unused_data:
        raise ValueError("串口预览压缩数据无效")
    bgrx = bytearray(expected * 2)
    for offset, (p,) in enumerate(struct.iter_unpack("<H", pixels)):
        r, g, b = p >> 11, (p >> 5) & 63, p & 31
        bgrx[offset*4] = b * 255 // 31
        bgrx[offset*4+1] = g * 255 // 63
        bgrx[offset*4+2] = r * 255 // 31
    write_png(path, bgrx, width, height)


def read_commands(stream, partial):
    # Read a pipe's entire available chunk. TextIOWrapper.readline() can hide
    # the next command in its own buffer where select() cannot see it.
    source = getattr(stream, "buffer", None)
    chunk = source.read1(4096) if source is not None else stream.readline().encode()
    if not chunk:
        return None
    partial.extend(chunk)
    lines = partial.split(b"\n")
    partial[:] = lines.pop()
    return [line.decode(errors="replace").strip() for line in lines]


def monitor(fd, tag, directory, network=None):
    prefix = b"Q8B " + tag.encode() + b" "
    data = bytearray()
    commands = deque()
    input_buffer = bytearray()
    sequence = 0
    pending = None
    expected = None
    deadline = 0
    live = None
    screen = None
    previous = b""
    print(f"监听 {tag} 115200 8N1，等待板端 LIVE。输入 help 查看命令。")
    with (directory / "boot.log").open("ab") as log:
        while True:
            readers = [fd, sys.stdin]
            if network and network.worker is not None and network.worker.poll() is not None:
                print("主机网络进程已退出，板端链路会在心跳超时后断开")
                network.reset()
                network = None
            if network and len(network.queue) < network.queue.maxlen:
                readers.append(network.peer)
            ready, _, _ = select.select(readers, [], [], 0.5)
            now = time.monotonic()
            if network and network.peer in ready:
                network.from_host()
            if (screen or pending is not None) and now >= deadline:
                print("画面接收超时，等待下一次 LIVE" if screen else f"请求 {pending} 超时，等待下一次 LIVE")
                screen = pending = None
                live = None
                data.clear()
                if network:
                    network.reset()
            if fd in ready:
                chunk = os.read(fd, 16384)
                if not chunk:
                    return
                data.extend(chunk)
            while data:
                if screen:
                    request, number, width, height, count, checksum = screen
                    if len(data) < count:
                        break
                    if request == pending and (width, height) == expected:
                        path = directory / f"frame-{number}.png"
                        archive = directory / f"preview-{request}-{number}-{width}x{height}.png"
                        try:
                            save_preview(archive, width, height, data[:count], checksum)
                            path.write_bytes(archive.read_bytes())
                            print("已校验", os.path.relpath(path, TOP))
                            expected = None
                        except (ValueError, zlib.error) as exc:
                            print(exc)
                        deadline = time.monotonic() + REQUEST_TIMEOUT
                    del data[:count]
                    screen = None
                    continue
                end = data.find(b"\n")
                if end < 0:
                    if len(data) > 8192:
                        del data[:-256]
                    break
                row = bytes(data[:end]).rstrip(b"\r")
                del data[:end + 1]
                if not row.startswith(prefix):
                    if b"[Q8BStart]" in row or b"DARWINBOOT:" in row or b"Exit EBS" in row:
                        log.write(row + b"\n")
                        log.flush()
                        print(row[:82].decode(errors="replace"))
                    if b"UEFI Ver" in row or b"Exit EBS" in row:
                        live = None
                        pending = None
                        commands.clear()
                        input_buffer.clear()
                        previous = b""
                        if network:
                            network.reset()
                    continue
                body = row[len(prefix):]
                # A network record is consumed in memory even if the host
                # adapter is off. Never append Ethernet payloads to boot.log.
                if body.startswith(b"NET "):
                    if network and network.up:
                        network.from_guest(body)
                    continue
                if body.startswith(b"READY "):
                    if network and body == f"READY {pending}".encode():
                        network.ready(fd)
                    continue
                log.write(row + b"\n")
                log.flush()
                state = re.fullmatch(rb"LIVE (\d{1,10}) (\[q8b-ui\] [a-z0-9= ]+)", body)
                if state:
                    # A heartbeat can already be in flight when a request is sent.
                    # Only the matching ACK settles the request, even after FRAME.
                    sequence = max(sequence, int(state[1]))
                    live = time.monotonic()
                    if network:
                        log.write(prefix + network.summary().encode() + b"\n")
                        log.flush()
                    display = state[2].split(b" frame=")[0]
                    awaiting_input = pending is not None and (not network or network.pending is None)
                    if display != previous or awaiting_input:
                        print(body.decode())
                        previous = display
                    continue
                ack = re.fullmatch(rb"ACK (\d{1,10}) (OK|ERR)", body)
                if ack and int(ack[1]) == pending:
                    if ack[2] == b"OK" and expected is not None:
                        print(f"请求 {pending} 缺少有效画面")
                    if network and network.pending is not None:
                        network.acknowledge(ack[2] == b"OK", time.monotonic())
                    else:
                        print(body.decode())
                    pending = None
                    live = time.monotonic()
                    continue
                header = re.fullmatch(rb"FRAME (\d{1,10}) (\d{1,10}) (640|320) (360|180) (\d{1,6}) ([0-9a-f]{8})", body)
                if header:
                    request, number, width, height, count = map(int, header.groups()[:5])
                    if 0 < count <= width * height * 2 + 4096:
                        # Drain late replies by length. Their binary data can contain newlines.
                        screen = request, number, width, height, count, int(header[6], 16)
                        wanted = request == pending and (width, height) == expected
                        if wanted or pending is None:
                            deadline = time.monotonic() + 10 + count / 6000
                        if wanted:
                            print(f"接收第 {number} 帧，{width}×{height}，{count} 字节")
            if sys.stdin in ready:
                lines = read_commands(sys.stdin, input_buffer)
                if lines is None:
                    return
                for text in lines:
                    if text == "quit":
                        recent = live is not None and time.monotonic() - live <= REQUEST_TIMEOUT
                        if network and network.up and pending is None and recent:
                            os.write(fd, request_packet(bytes((4, 0)), tag, sequence + 1))
                        return
                    if network and text == "net":
                        print(network.summary())
                        continue
                    # A network frame can occupy the wire for half a second.
                    # Grant one input the next turn, never past its deadline.
                    busy = pending is not None or screen is not None or bool(commands)
                    preview = text.lower() in PREVIEWS
                    sending_network = network and network.pending is not None and not commands and not screen
                    if busy and not preview and not sending_network:
                        print("等待当前试验的 LIVE 或上一个命令完成")
                        continue
                    if live is None or (not busy and time.monotonic() - live > REQUEST_TIMEOUT):
                        print("等待当前试验的 LIVE 或上一个命令完成")
                        continue
                    commands.append((text, None if preview else time.monotonic() + 1))
            if ((commands or network) and pending is None and screen is None
                    and live is not None and time.monotonic() - live <= REQUEST_TIMEOUT):
                if commands:
                    text, expires = commands.popleft()
                    if expires is not None and time.monotonic() > expires:
                        print("输入已超时，已丢弃")
                        continue
                    try:
                        packet = command(text, tag, sequence + 1)
                    except (ValueError, struct.error) as exc:
                        print(exc)
                        continue
                    expected = PREVIEWS.get(text.lower())
                else:
                    payload = network.request(time.monotonic())
                    if payload is None:
                        continue
                    packet = request_packet(payload, tag, sequence + 1)
                    expected = None
                sequence += 1
                pending = sequence
                deadline = time.monotonic() + REQUEST_TIMEOUT
                try:
                    written = os.write(fd, packet)
                except BlockingIOError:
                    written = 0
                if written != len(packet):
                    print("串口短写，等待板端重新同步")
                    pending = live = None
                    if network:
                        network.reset()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=os.getenv("Q8B_UART"))
    parser.add_argument("--network", action="store_true", help="在内存试验中通过本机 libslirp 接入 IPv4")
    args = parser.parse_args()
    trial = json.loads((TRIAL / "trial.json").read_text())
    tag = trial["tag"]
    if not re.fullmatch(r"m3b-[0-9a-f]{8}", tag) or "q8b-uart=1" not in trial["boot_args"].split():
        parser.error("请先设置 M4_UART=1 并执行 make m4-pack")
    adapter = TOP / "build/m4/q8b-slirp" if args.network else None
    if adapter and (trial.get("ram_trial") != "setup" or not trial.get("uart_ethernet") or
                    not {"q8b-ram=1", "data-persist=0", "ethernet=1"} <= set(trial["boot_args"].split())):
        parser.error("串口网络需要支持该协议的 M4_SESSION=setup 内存试验包")
    ports = [Path(args.port)] if args.port else sorted(Path("/dev").glob("cu.usbserial-*"))
    if len(ports) != 1:
        parser.error("请用 Q8B_UART 指定调试串口")
    directory = TRIAL / tag
    directory.mkdir(mode=0o700, exist_ok=True)
    with serial_port(ports[0]) as fd, network_peer(adapter) as network:
        try:
            monitor(fd, tag, directory, network)
        except KeyboardInterrupt:
            pass
        finally:
            if network:
                print(network.summary())


if __name__ == "__main__":
    main()
