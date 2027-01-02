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
TRIAL = TOP / "build/data-boot/trial"
sys.path.insert(0, str(TOP / "scripts/lib"))
from display_log_decoder import write_png  # noqa: E402
from persistent_signin_check import persistent_login  # noqa: E402
from uart_ipv4_peer import network_peer, write_payload  # noqa: E402

KEYS = {"enter": 40, "escape": 41, "backspace": 42, "tab": 43, "space": 44,
        "right": 79, "left": 80, "down": 81, "up": 82}
KEYS.update({chr(97 + n): 4 + n for n in range(26)})
KEYS.update({str((i + 1) % 10): 30 + i for i in range(10)})
PREVIEWS = {"small": (320, 180), "frame": (640, 360)}
POINTER_BUTTONS = {"move": 0, "click": 1, "right-click": 2}
REQUEST_TIMEOUT = 6

# The normal Ubuntu console can contain private text. Only fixed shutdown
# categories are allowed through to the host's monotonic event clock.
SHUTDOWN_MARKERS = {
    b"A stop job is running for ": "stop_job",
    b"stop-sigterm' timed out": "stop_timeout",
    b"systemd[1]: Shutting down.": "linux_shutdown",
    b"Journal stopped": "journal_stopped",
    b"systemd-shutdown[1]: Syncing filesystems": "linux_sync",
    b"systemd-shutdown[1]: Sending SIGTERM": "linux_term",
    b"systemd-shutdown[1]: Waiting for process:": "linux_wait",
    b"systemd-shutdown[1]: Sending SIGKILL": "linux_kill",
    b"systemd-shutdown[1]: Unmounting file systems": "linux_umount",
    b"systemd-shutdown[1]: All filesystems unmounted": "linux_unmounted",
    b"systemd-shutdown[1]: Powering off.": "linux_poweroff",
}
SHUTDOWN_DAEMONS = {
    b"(usbmoded)": "wait_usbmoded",
    b"(adbd)": "wait_adbd",
    b"(dbus-daemon)": "wait_dbus",
    b"(systemd-journal)": "wait_journal",
    b"(systemd-udevd)": "wait_udev",
}


def shutdown_events(row, record):
    # Only the final kernel line can confirm poweroff. Other categories
    # below are advisory and never release the supply.
    if re.fullmatch(rb"(?:\[ *[0-9]+\.[0-9]+\] *(?:\[ *[TC][ 0-9]+\] *)?)?reboot: Power down", row.strip()):
        record("kernel_poweroff")
        return
    if b"UEFI Ver" in row or b"Exit EBS" in row:
        record("firmware_restart")
        return
    for marker, event in SHUTDOWN_MARKERS.items():
        if marker not in row:
            continue
        record(event)
        if event == "linux_wait":
            for process, key in SHUTDOWN_DAEMONS.items():
                if process in row:
                    record(key)
        break


@contextmanager
def quiet_input(stream):
    """Do not echo manual HID commands. Keep normal piped input working."""
    if not stream.isatty():
        yield
        return
    fd = stream.fileno()
    before = termios.tcgetattr(fd)
    hidden = before.copy()
    hidden[3] &= ~(termios.ECHO | termios.ECHONL)
    termios.tcsetattr(fd, termios.TCSANOW, hidden)
    try:
        yield
    finally:
        termios.tcsetattr(fd, termios.TCSANOW, before)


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


def preview_dimensions(text):
    operation = text.lower().split(maxsplit=1)[0] if text.strip() else ""
    return PREVIEWS.get("frame" if operation == "detail" else operation)


def command(text, tag, sequence):
    match text.lower().split():
        case ["frame"]:
            payload = bytes((3, 3))
        case ["small"]:
            payload = bytes((3, 6))
        case ["detail", x, y] if x.isdecimal() and y.isdecimal():
            left, top = int(x), int(y)
            if left > 1280 or top > 720:
                raise ValueError("640×360 局部预览超出 1920×1080 桌面")
            payload = struct.pack("<BBHH", 3, 1, left, top)
        case ["key", key] if key in KEYS:
            payload = bytes((1, 0, KEYS[key]))
        case ["shift", key] if key in KEYS:
            payload = bytes((1, 2, KEYS[key]))
        case [operation, x, y] if operation in POINTER_BUTTONS:
            x, y = int(x), int(y)
            if not (0 <= x < 1920 and 0 <= y < 1080):
                raise ValueError("坐标超出 1920×1080")
            payload = struct.pack("<BBHH", 2, POINTER_BUTTONS[operation],
                                  round(x * 32767 / 1919), round(y * 32767 / 1079))
        case _:
            raise ValueError("支持 frame、small、detail x y、key 键名、shift 键名、move x y、click x y、right-click x y 和 quit")
    return request_packet(payload, tag, sequence)


def request_packet(payload, tag, sequence):
    msg = struct.pack("<4s8sI8s", b"Q8I1", tag[4:].encode(), sequence, payload)
    return msg + struct.pack("<I", zlib.crc32(msg))


def unpack_preview(width, height, packed, checksum):
    if (width, height) not in PREVIEWS.values() or zlib.crc32(packed) != checksum:
        raise ValueError("串口预览尺寸或 CRC32 不符")
    expected = width * height * 2
    decoder = zlib.decompressobj()
    pixels = decoder.decompress(packed, expected + 1)
    if len(pixels) != expected or not decoder.eof or decoder.unused_data:
        raise ValueError("串口预览压缩数据无效")
    return pixels


def save_preview(path, width, height, pixels):
    bgrx = bytearray(len(pixels) * 2)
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


def login_progress(display):
    fields = re.search(rb" createerr=(\d{1,3}) acctdone=([01]) acctstatus=(\d{1,10})(?: |$)", display)
    if not fields:
        return ()
    error, done, status = map(int, fields.groups())
    notes = []
    if 0 < error <= 255:
        notes.append(f"APFS 创建卷解锁记录失败，errno={error}")
    read = re.search(rb" geterr=(\d{1,3})(?: |$)", display)
    if read and 0 < int(read[1]) <= 255:
        notes.append(f"APFS 读取卷密钥包失败，errno={int(read[1])}")
    if done:
        if not status & 255 and status <= 0xff00:
            notes.append(f"账户观察器退出码 {status >> 8}")
        else:
            notes.append("账户观察器异常退出")
    return tuple(notes)


def monitor(fd, tag, directory, network=None, *, finished=None, on_live=None, guide=None, on_shutdown=None,
            wifi=None):
    if wifi and network:
        raise ValueError("MT7925 和串口网络不能同时占用 en0")
    prefix = b"Q8B " + tag.encode() + b" "
    data = bytearray()
    commands = deque()
    input_buffer = bytearray()
    sequence = 0
    pending = None
    expected = None
    guided = None
    preview_data = None
    deadline = 0
    live = None
    screen = None
    previous = b""
    read_stdin = True
    join_request = None

    def discard_wifi():
        nonlocal wifi
        if wifi is not None:
            wifi[:] = bytes(len(wifi))
            wifi = None

    print(f"监听 {tag} 115200 8N1，等待板端 LIVE。输入 help 查看命令。")
    with (directory / "boot.log").open("ab") as log:
        while not finished or not finished():
            readers = [fd, sys.stdin] if read_stdin else [fd]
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
                if join_request is not None and pending == join_request:
                    discard_wifi()
                if guided:
                    guide.stop("串口请求超时")
                guided = preview_data = expected = None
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
                        try:
                            pixels = unpack_preview(width, height, data[:count], checksum)
                            if guided:
                                # Guide previews stay in memory and require the matching ACK.
                                preview_data = (number, pixels)
                            else:
                                path = directory / f"frame-{number}.png"
                                archive = directory / f"preview-{request}-{number}-{width}x{height}.png"
                                save_preview(archive, width, height, pixels)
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
                    if on_shutdown:
                        shutdown_events(row, on_shutdown)
                    if b"[Q8BStart]" in row or b"DARWINBOOT:" in row or b"Exit EBS" in row:
                        log.write(row + b"\n")
                        log.flush()
                        print(row[:82].decode(errors="replace"))
                    if b"UEFI Ver" in row or b"Exit EBS" in row:
                        if live is not None or join_request is not None:
                            discard_wifi()
                        if guide and guide.started:
                            guide.stop("板卡已重新启动")
                        guided = preview_data = expected = None
                        live = None
                        pending = None
                        commands.clear()
                        input_buffer.clear()
                        previous = b""
                        if network:
                            network.reset()
                    continue
                body = row[len(prefix):]
                if on_shutdown and body in (b"BENCH READY", b"BENCH USB STOPPED", b"BENCH USB FAILED"):
                    on_shutdown({b"BENCH READY": "bench_ready", b"BENCH USB STOPPED": "usb_stopped",
                                 b"BENCH USB FAILED": "usb_stop_failed"}[body])
                    continue
                # A network record is consumed in memory even if the host
                # adapter is off. Never append Ethernet payloads to boot.log.
                if body.startswith(b"NET "):
                    if network and network.up:
                        network.from_guest(body)
                    continue
                if body.startswith(b"READY "):
                    if network and body == f"READY {pending}".encode():
                        network.ready(fd)
                    if (wifi and join_request is not None and join_request == pending and
                            body == f"READY {pending}".encode()):
                        try:
                            sent = write_payload(fd, wifi)
                        finally:
                            discard_wifi()
                        if not sent:
                            print("Wi-Fi 请求短写，丢弃本次关联参数")
                    continue
                log.write(row + b"\n")
                log.flush()
                if re.fullmatch(rb"(USB|GPU) point=\d{1,3}|\[q8b-(gpu|dpu|vb|radio|vpu)\] [a-z0-9=/ .-]+", body):
                    print(body.decode())
                    if (wifi and join_request is None and pending is None and live is not None and
                            time.monotonic() - live < REQUEST_TIMEOUT and
                            body.startswith(b"[q8b-radio] stage=7 rc=0 ")):
                        sequence += 1
                        join_request = sequence
                        header = struct.pack("<BBHI", 5, 1, len(wifi), zlib.crc32(wifi))
                        packet = request_packet(header, tag, sequence)
                        try:
                            written = os.write(fd, packet)
                        except BlockingIOError:
                            written = 0
                        except OSError:
                            discard_wifi()
                            raise
                        if written == len(packet):
                            pending = sequence
                            deadline = time.monotonic() + REQUEST_TIMEOUT
                        else:
                            discard_wifi()
                            print("Wi-Fi 请求头短写")
                    continue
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
                    if on_live:
                        on_live(state[2])
                    if guide:
                        guide.heartbeat(state[2], live)
                    awaiting_input = pending is not None and (not network or network.pending is None)
                    if display != previous or awaiting_input:
                        print(body.decode())
                        for event in login_progress(display):
                            if event not in login_progress(previous):
                                print(f"[UART 实时] {event}")
                        previous = display
                    continue
                ack = re.fullmatch(rb"ACK (\d{1,10}) (OK|ERR)", body)
                if ack and int(ack[1]) == pending:
                    if pending == join_request:
                        discard_wifi()
                    if ack[2] == b"OK" and expected is not None:
                        print(f"请求 {pending} 缺少有效画面")
                    if guided:
                        if guided == "small":
                            if ack[2] == b"OK" and preview_data:
                                guide.preview(*preview_data, time.monotonic())
                            elif ack[2] == b"OK":
                                guide.stop("缺少校验通过的画面")
                            else:
                                guide.preview_failed()
                        else:
                            guide.acknowledged(ack[2] == b"OK")
                        guided = preview_data = None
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
                    if not finished:
                        return
                    read_stdin = False
                    continue
                for text in lines:
                    if guide and text != "net":
                        guide.stop("收到手动命令")
                    if text == "quit":
                        if finished:
                            read_stdin = False
                            print("已退出手动输入，继续监听关机、启动和回收")
                            break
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
                    preview = preview_dimensions(text) is not None
                    sending_network = network and network.pending is not None and not commands and not screen
                    if busy and not preview and not sending_network:
                        print("等待当前试验的 LIVE 或上一个命令完成")
                        continue
                    if live is None or (not busy and time.monotonic() - live > REQUEST_TIMEOUT):
                        print("等待当前试验的 LIVE 或上一个命令完成")
                        continue
                    commands.append((text, None if preview else time.monotonic() + 1))
            if ((commands or network or guide) and pending is None and screen is None
                    and live is not None and time.monotonic() - live <= REQUEST_TIMEOUT):
                guided = guide.request(time.monotonic()) if guide and not commands else None
                if commands or guided:
                    text, expires = (guided, None) if guided else commands.popleft()
                    if expires is not None and time.monotonic() > expires:
                        print("输入已超时，已丢弃")
                        continue
                    try:
                        packet = command(text, tag, sequence + 1)
                    except (ValueError, struct.error) as exc:
                        print(exc)
                        continue
                    expected = preview_dimensions(text)
                elif network:
                    payload = network.request(time.monotonic())
                    if payload is None:
                        continue
                    packet = request_packet(payload, tag, sequence + 1)
                    expected = None
                else:
                    continue
                sequence += 1
                pending = sequence
                deadline = time.monotonic() + REQUEST_TIMEOUT
                try:
                    written = os.write(fd, packet)
                except BlockingIOError:
                    written = 0
                if written != len(packet):
                    print("串口短写，等待板端重新同步")
                    if guided:
                        guide.stop("串口短写")
                    guided = preview_data = None
                    pending = live = None
                    if network:
                        network.reset()


@contextmanager
def session(trial, port, use_network):
    tag = trial["tag"]
    if not re.fullmatch(r"q8b-[0-9a-f]{8}", tag) or "q8b-uart=1" not in trial["boot_args"].split():
        raise ValueError("请先设置 TRIAL_UART=1 并执行 make trial-pack")
    adapter = TOP / "build/cpu-metal/qcom-macos-slirp" if use_network else None
    ram = (trial.get("ram_trial") == "setup" and trial.get("uart_ethernet") and
           {"q8b-ram=1", "data-persist=0", "ethernet=1"} <= set(trial["boot_args"].split()))
    if adapter and not persistent_login(trial) and not ram:
        raise ValueError("串口网络需要支持该协议的 setup 或 signin 试验包")
    ports = [Path(port)] if port else sorted(Path("/dev").glob("cu.usbserial-*"))
    if len(ports) != 1:
        raise ValueError("请用 RADXA_Q8B_UART 指定调试串口")
    directory = TRIAL / tag
    directory.mkdir(mode=0o700, exist_ok=True)
    with quiet_input(sys.stdin), serial_port(ports[0]) as fd, network_peer(adapter) as network:
        try:
            yield fd, tag, directory, network
        finally:
            if network:
                print(network.summary())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--port", default=os.getenv("RADXA_Q8B_UART"))
    parser.add_argument("--network", action="store_true", help="在限时图形试验中通过本机 libslirp 接入 IPv4")
    args = parser.parse_args()
    trial = json.loads((TRIAL / "trial.json").read_text())
    try:
        with session(trial, args.port, args.network) as connection:
            monitor(*connection)
    except KeyboardInterrupt:
        pass
    except ValueError as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
