#!/usr/bin/env python3
"""监听一次 Q8B 常驻启动。调试 ESP 首次收到 LIVE 后开放键鼠、预览和有序重启。"""
import argparse
from contextlib import ExitStack
import os
from pathlib import Path
import re
import runpy
import select
import sys
import tempfile
import time
import zlib

TRIAL_UART = runpy.run_path(str(Path(__file__).with_name("trial-uart-console.py")))
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import mt7925_radio_verify as radio  # noqa: E402
import tc9563_lan_verify as lan  # noqa: E402
from setup_assistant_guide import SetupGuide  # noqa: E402
TIMEOUT = TRIAL_UART["REQUEST_TIMEOUT"]
MAX_SEQ = (1 << 32) - 1
TAGGED = re.compile(rb"Q8B (q8b-[0-9a-f]{8}) (.+)")
RECEIPT = re.compile(
    rb"Q8B (?:(q8b-[0-9a-f]{8}) )?QBH1 attempt=0x([0-9a-f]{16}) ready=(\d{1,10}) "
    rb"rounds=(\d{1,10}) observed=15 data=([23]) hdr=([01]) uptime=(\d{1,10})")
FRAME = re.compile(rb"FRAME (\d{1,10}) (\d{1,10}) (\d{3}) (\d{3}) (\d{1,6}) ([0-9a-f]{8})")
LIVE = re.compile(rb"LIVE (\d{1,10}) \[q8b-ui\] (.+)")
ACK = re.compile(rb"ACK (\d{1,10}) (OK|ERR)")
HELP = "small / frame / key 键名 / shift 键名 / move x y / click x y / restart / quit"
UI_KEYS = set(b"ws login setup finder dock systemui render chooser usb uerr udev urx ukbd umouse "
              b"uopen uke upe frame free wire ram fail restart "
              b"createerr geterr acctdone acctstatus".split())
STOP_KEYS = set(b"mode stage stop ack irq reply power rsc reset gxstop retain drained errors last rc "
                b"detail base flip copy err pin vb".split())
LAN_PREFIX = b"[q8b-lan] "
# Q8BLan.cpp also reports the fixed failure strings from Q8BLanPcie and Q8BLanLink.
LAN_STATES = {
    "init", "poll", "done", "link-lost", "master", "ports", "bridge",
    "maps", "port-maps", "link", "root", "ecam", "upstream", "downstream", "root-bar", "atu", "decode", "tamap",
    "fabric", "GDSC", "core clocks", "TLMM mapping", "TLMM owner", "PERST/CLKREQ/WAKE", "REF/RCHNG",
    "PHY reset", "PCS", "PCS status", "QMP assert", "QMP release", "QMP power", "PIPE votes", "QMP start",
    "19.2/100 MHz", "core reset/PARF", "TC9563 rails/RESX", "DBI setup", "pre-PERST clocks", "PERST release",
    "training", "mapping", "TCSR x2 split", "BCR", "PARF clocks", "PARF state", "ambiguous LTSSM",
    "firmware RC/PHY", "firmware blocker", "decoder restore", "firmware DBI/link",
}
LAN_RATE = r"(?:0|10|100|1000|2500)"
LAN_PORT_STATS = rf"{LAN_RATE}/{lan._COUNTER}/{lan._COUNTER}"
LAN_LIVE = re.compile(
    rf"live=([^=]+) mask=([0-3]) p0={LAN_PORT_STATS} p1={LAN_PORT_STATS}(?: phy={LAN_RATE}/{LAN_RATE})?")
LAN_STOP = re.compile(r"stop=([01]) ready=([0-3]) idle=([0-3]) master=(0|unknown)")
LAN_SERVICE = re.compile(
    r"port=[01] service=(?:missing|created|dhcp|manual|disabled|unavailable|failed|refresh) "
    r"up=[01] running=[01] result=(0|-?[1-9][0-9]{0,9})")


def lan_evidence(data):
    """Accept only complete driver or helper records safe to print verbatim."""
    if len(data) > 255 or not data.isascii():
        return False
    text = data.decode("ascii")
    live = LAN_LIVE.fullmatch(text)
    if live:
        state, mask, *counts = live.groups()
        if state not in LAN_STATES or (state == "poll" and mask == "0") or (state == "init" and mask != "0"):
            return False
        return all(int(count) < 1 << 64 for count in counts)
    stop = LAN_STOP.fullmatch(text)
    if stop:
        success, ready, idle, master = stop.groups()
        if int(idle) & ~int(ready):
            return False
        return success == "0" or (ready != "0" and ready == idle and master == "0")
    service = LAN_SERVICE.fullmatch(text)
    if service:
        return -(1 << 31) <= int(service[1]) < 1 << 31

    # Use the replay verifier's note_lan schema. UART can skip samples between
    # heartbeats, so only check the counters within this report.
    payload, separator, primary = text.partition(" primary=")
    try:
        report = radio._fields(payload, lan._REPORT)
        lan._check_report(report)
    except ValueError:
        return False
    if separator and (primary not in ("0", "1") or report["stage"] != "online"):
        return False
    if report["port"] not in (0, 1) or report["errors"] + report["online"] > report["probes"]:
        return False
    if report["stage"] in ("dns", "http", "content"):
        return report["errors"] > 0
    # A path can change during a probe or after an earlier success.
    return report["stage"] != "path_changed" or report["probes"] > 0


def telemetry(data, allowed, pattern):
    """Only known counters may reach the terminal or the on-disk receipt."""
    fields = {}
    for item in data.split():
        key, _, value = item.partition(b"=")
        if key in allowed:
            if key in fields or not re.fullmatch(pattern, value):
                return {}
            fields[key] = value
    return fields


def counters(fields):
    return b" ".join(key + b"=" + value for key, value in fields.items())


class Console:
    def __init__(self, fd, log, directory, *, output=None, save_frames=False, guide=None):
        self.fd = fd
        self.log = log
        self.directory = directory
        self.output = output
        self.save_frames = save_frames
        self.guide = guide
        self.guided = None
        self.tag = None
        self.attempt = None
        self.sequence = 0
        self.last_live = None
        self.pending = None
        self.expected = None
        self.frame = None
        self.header = None
        self.buffer = bytearray()
        self.deadline = 0
        self.restarting = False
        self.stopping = False

    def record(self, line):
        self.log.write(line + b"\n")
        self.log.flush()
        print(line.decode("ascii"), flush=True)

    def send(self, text, *, guided=False):
        if not self.tag or self.restarting or self.stopping:
            return
        text = text.lower()
        if not guided and text == "help":
            print(HELP, flush=True)
            return
        if not guided and self.guide:
            self.guide.stop("收到手动命令")
        if (self.pending is not None or self.header or self.last_live is None or
                time.monotonic() - self.last_live > TIMEOUT):
            if not guided:
                print("请等待新的 LIVE 或当前请求的 ACK", flush=True)
            return
        if self.sequence >= MAX_SEQ:
            raise ValueError("本轮序号已用尽")
        sequence = self.sequence + 1
        if text == "restart":
            packet = TRIAL_UART["request_packet"](bytes((6, 1)), self.tag, sequence)
        else:
            try:
                packet = TRIAL_UART["command"](text, self.tag, sequence)
            except ValueError:
                # int() can include a private argument in ValueError.
                print(HELP, flush=True)
                return
        self.sequence = sequence
        if os.write(self.fd, packet) != len(packet):
            raise ValueError("串口短写，已停止本轮发送")
        self.pending = sequence
        self.guided = text if guided else None
        self.expected = TRIAL_UART["PREVIEWS"].get(text)
        self.restarting = text == "restart"
        self.deadline = time.monotonic() + TIMEOUT

    def expire(self):
        if time.monotonic() < self.deadline:
            return
        if self.header:
            # A partial binary reply has no safe text boundary for rediscovery.
            raise ValueError("画面接收超时，已停止本轮发送")
        if self.pending is not None:
            if self.guided and self.guide:
                self.guide.stop("串口请求超时")
            self.pending = self.guided = self.frame = self.expected = self.last_live = None
            print("ACK 超时，已丢弃本次请求", flush=True)

    def receive(self, chunk):
        self.buffer.extend(chunk)
        while self.buffer:
            if self.header:
                request, number, width, height, count, checksum = self.header
                if len(self.buffer) < count:
                    break
                payload = self.buffer[:count]
                del self.buffer[:count]
                self.header = None
                if request == self.pending and (width, height) == self.expected:
                    try:
                        pixels = TRIAL_UART["unpack_preview"](width, height, payload, checksum)
                        self.frame = number, pixels
                    except (ValueError, zlib.error):
                        print("画面校验失败", flush=True)
                    self.deadline = time.monotonic() + TIMEOUT
                continue
            end = self.buffer.find(b"\n")
            if end < 0:
                if len(self.buffer) > 8192:
                    del self.buffer[:-1024]
                break
            row = bytes(self.buffer[:end]).rstrip(b"\r")
            del self.buffer[:end + 1]
            result = self.line(row)
            if result is not None:
                return result

    def receipt(self, row, match):
        tag, attempt = match[1], match[2]
        ready, rounds, state, header, uptime = map(int, match.groups()[2:])
        if (not int(attempt, 16) or not 3 <= ready <= rounds <= MAX_SEQ or
                state != header + 2 or uptime > MAX_SEQ):
            return
        if not tag:
            if self.tag:
                return "tag-changed"
            self.record(row)
            return "health"
        if tag[4:] != attempt[-8:]:
            return "invalid-receipt"
        if self.attempt and self.attempt != attempt:
            return "tag-changed"
        if not self.attempt:
            # A tagged receipt can precede the next heartbeat on a late attach.
            self.tag = tag.decode()
            self.attempt = attempt
            self.record(row)

    def line(self, row):
        if self.tag and any(marker in row for marker in (b"UEFI Ver", b"Exit EBS", b"[Q8BStart]", b"DARWINBOOT:")):
            return "firmware"
        tagged = TAGGED.fullmatch(row)
        if tagged and self.tag and tagged[1].decode() != self.tag:
            return "tag-changed"
        receipt = RECEIPT.fullmatch(row)
        if receipt:
            return self.receipt(row, receipt)
        if not tagged:
            return
        tag, body = tagged.groups()
        prefix = b"Q8B " + tag + b" "
        if body.startswith(b"FRAME "):
            header = FRAME.fullmatch(body)
            if not header:
                raise ValueError("无效画面头")
            request, number, width, height, count = map(int, header.groups()[:5])
            if ((width, height) not in TRIAL_UART["PREVIEWS"].values() or
                    not 0 < count <= width * height * 2 + 4096):
                raise ValueError("无效画面长度或尺寸")
            # Drain late and unsolicited payloads too. They can contain LF and Q8B records.
            self.header = request, number, width, height, count, int(header[6], 16)
            self.deadline = time.monotonic() + 10 + count / 6000
            return
        state = LIVE.fullmatch(body)
        if state:
            fields = telemetry(state[2], UI_KEYS, rb"\d{1,10}")
            if b"ws" not in fields or b"frame" not in fields or int(state[1]) > MAX_SEQ:
                return
            self.tag = tag.decode()
            # A lost ACK is ambiguous. Reopen only when the board confirms
            # processing our sequence and explicitly reports no queued reboot.
            if (self.restarting and self.pending is None and int(state[1]) >= self.sequence
                    and fields.get(b"restart") == b"0"):
                self.restarting = False
                print("板端确认重启未调度，可重新发送命令", flush=True)
            self.sequence = max(self.sequence, int(state[1]))
            self.last_live = time.monotonic()
            sanitized = b"[q8b-ui] " + counters(fields)
            self.record(prefix + b"LIVE " + state[1] + b" " + sanitized)
            if self.guide:
                self.guide.heartbeat(sanitized, self.last_live)
            return
        if body == b"RESTART ERR" and self.restarting and self.pending is None:
            # The board acknowledges the packet before trying to start the reboot thread.
            self.record(row)
            self.restarting = False
            self.last_live = time.monotonic()
            return
        if body in (b"GPU point=55", b"GPU point=59"):
            self.record(row)
            return "gpu-stop" if body.endswith(b"55") else "gpu-failed"
        if not self.tag:
            return
        if body.startswith(LAN_PREFIX):
            if lan_evidence(body[len(LAN_PREFIX):]):
                self.record(row)
            return
        ack = ACK.fullmatch(body)
        if ack and int(ack[1]) == self.pending:
            self.record(row)
            self.last_live = time.monotonic()
            if ack[2] == b"ERR":
                self.restarting = False
            if self.guided and self.guide:
                if self.guided == "small":
                    if ack[2] == b"OK" and self.frame:
                        self.guide.preview(*self.frame, self.last_live)
                    elif ack[2] == b"OK":
                        self.guide.stop("缺少校验通过的画面")
                    else:
                        self.guide.preview_failed()
                else:
                    self.guide.acknowledged(ack[2] == b"OK")
            elif ack[2] == b"OK" and self.expected:
                if self.frame:
                    number, pixels = self.frame
                    path = self.directory / "preview.png"
                    pending = self.directory / "preview.tmp"
                    TRIAL_UART["save_preview"](pending, *self.expected, pixels)
                    pending.replace(path)
                    if self.save_frames and self.output is not None:
                        saved = self.output / f"frame-{number}.png"
                        saved.write_bytes(path.read_bytes())
                        path = saved
                    print(f"FRAME {self.pending} {number} {os.path.relpath(path)}", flush=True)
                else:
                    print("ACK 缺少有效画面", flush=True)
            self.pending = self.guided = self.frame = self.expected = None
            return
        if re.fullmatch(rb"(USB|GPU) point=\d{1,3}", body):
            self.record(row)
            # Points 18/19/21 also indicate xHCI init failure, before shutdown.
            if body in (b"USB point=16", b"USB point=17", b"USB point=20"):
                self.stopping = True
        if body.startswith((b"[q8b-gpu] ", b"[q8b-dpu] ")) and b" stop=" in body:
            self.stopping = True
            name, data = body.split(b" ", 1)
            fields = telemetry(data, STOP_KEYS, rb"client|-?[0-9a-f]{1,20}(?:/[0-9a-f]{1,20}){0,4}")
            if b"stop" in fields:
                self.record(prefix + name + b" " + counters(fields))


def monitor(fd, output, *, save_frames=False, guide_mode="off"):
    output.mkdir(parents=True, exist_ok=True, mode=0o700)
    guide = (None if guide_mode == "off"
             else SetupGuide.commissioning(guide_mode, lambda page: print(f"[Setup 引导] {page}", flush=True)))
    with ExitStack() as stack:
        directory = stack.enter_context(tempfile.TemporaryDirectory(prefix="commissioning-", dir=output))
        log = stack.enter_context((output / "boot.log").open("ab"))
        console = Console(fd, log, Path(directory), output=output, save_frames=save_frames, guide=guide)
        partial = bytearray()
        readers = [fd]
        if sys.stdin is not None:
            readers.append(sys.stdin)
        interactive = False
        while True:
            ready, _, _ = select.select(readers, [], [], 0.5)
            console.expire()
            # Process the entire serial burst before accepting any keyboard input.
            attached = console.last_live is not None
            if fd in ready:
                chunk = os.read(fd, 16384)
                if not chunk:
                    return "disconnected"
                result = console.receive(chunk)
                if result is not None:
                    return result
                if not interactive and console.last_live is not None and sys.stdin in readers:
                    stack.enter_context(TRIAL_UART["quiet_input"](sys.stdin))
                    interactive = True
            if sys.stdin in ready:
                lines = TRIAL_UART["read_commands"](sys.stdin, partial)
                if lines is None:
                    readers.remove(sys.stdin)
                    continue
                # Discard input from before the first LIVE instead of replaying
                # it when switching from passive listening to commissioning.
                if not attached or len(partial) > 1024:
                    partial.clear()
                    continue
                for text in lines:
                    if text == "quit":
                        return "quit"
                    if text:
                        console.send(text)
            if (console.guide and console.pending is None and not console.header
                    and console.last_live is not None and not console.restarting and not console.stopping):
                action = console.guide.request(time.monotonic())
                if action:
                    console.send(action, guided=True)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, epilog=HELP, allow_abbrev=False)
    parser.add_argument("--port", required=True, help="Q8B 调试串口，115200 8N1")
    parser.add_argument("--output", required=True, type=Path, help="状态日志目录，手动预览仅在会话中保留")
    parser.add_argument("--save-frames", action="store_true", help="将手动校验通过的预览帧保留到输出目录")
    parser.add_argument("--guide", choices=("off", "chooser", "form"), default="off",
                        help="可选自动导航空白盘语言选择器与设置助理前置页")
    args = parser.parse_args(argv)
    try:
        with TRIAL_UART["serial_port"](args.port) as fd:
            result = monitor(fd, args.output, save_frames=args.save_frames, guide_mode=args.guide)
    except KeyboardInterrupt:
        return 130
    except (OSError, ValueError) as exc:
        print(f"Resident {type(exc).__name__}" if isinstance(exc, OSError) else str(exc), file=sys.stderr)
        return 1
    if result != "health":
        print(f"Resident {result}", flush=True)
    return int(result in ("disconnected", "gpu-failed", "invalid-receipt"))


if __name__ == "__main__":
    raise SystemExit(main())
