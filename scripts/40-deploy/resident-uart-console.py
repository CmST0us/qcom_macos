#!/usr/bin/env python3
"""监听一次 Q8B 常驻启动。调试 ESP 首次收到 LIVE 后开放键鼠、预览和有序重启。"""
import argparse
from collections import deque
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
MAX_KEYS = 64
AKS_HISTORY = 32  # Match the board's event ring.
TAGGED = re.compile(rb"Q8B (q8b-[0-9a-f]{8}) (.+)")
RECEIPT = re.compile(
    rb"Q8B (?:(q8b-[0-9a-f]{8}) )?QBH1 attempt=0x([0-9a-f]{16}) ready=(\d{1,10}) "
    rb"rounds=(\d{1,10}) observed=15 data=([23]) hdr=([01]) uptime=(\d{1,10})")
FRAME = re.compile(rb"FRAME (\d{1,10}) (\d{1,10}) (\d{3}) (\d{3}) (\d{1,6}) ([0-9a-f]{8})")
LIVE = re.compile(rb"LIVE (\d{1,10}) \[q8b-ui\] (.+)")
ACK = re.compile(rb"ACK (\d{1,10}) (OK|ERR)")
HELP = "small / frame / detail x y / key 键名 / shift 键名 / move x y / click x y / right-click x y / restart / quit"
LOGIN = re.compile(rb"\[q8b-login\] up=(\d{1,4}) status=([0-5]) scanned=(\d{1,5}) kinds=([0-9a-f]{1,9}) "
                   rb"od=(\d{1,5}) pam=(\d{1,5}) (?:account_at=(0|[1-9][0-9]{0,3}) )?account=(\d{1,5})")
POLICY_FIELDS = (
    (b"up", 1, 1440),
    (b"utc", 0, 4102444799),
    (b"local", -4, 10003),
    (b"auth", -4, 10003),
    (b"wait", -1, 4294967295),
    (b"failed", -1, 65535),
    (b"last", 0, 4102444799),
    (b"limit", -1, 65535),
    (b"denied", -1, 65535),
    (b"aks", -1, 65535),
    (b"delay", -1, 4294967295),
)
POLICY = re.compile(rb"\[q8b-policy\] " + b" ".join(
    name + rb"=(0|-?[1-9][0-9]{0,9})" for name, _, _ in POLICY_FIELDS))
AKS_FIELDS = (
    (b"seq", 1, 4294967295),
    (b"up", 0, 4294967295),
    (b"pid", 0, 2147483647),
    (b"op", 1, 10),
    (b"scope", 0, 4),
    (b"result", 0, 7),
    (b"before", 0, 4294967295),
    (b"after", 0, 4294967295),
    (b"delay", 0, 4294967295),
)
AKS = re.compile(rb"\[q8b-aks\] " + b" ".join(
    name + rb"=(0|[1-9][0-9]{0,9})" for name, _, _ in AKS_FIELDS)
    + rb"(?: caller=[0-2] role=[0-5])?")


def login_results(body):
    match = LOGIN.fullmatch(body)
    if not match:
        return None
    uptime, status, scanned, mask, od, pam, stamp, account = match.groups()
    kinds = int(mask, 16)
    if not 0 < int(uptime) <= 1440 or int(scanned) > 65536 or kinds >= 1 << 34 or kinds & 1:
        return None
    if kinds.bit_count() > int(scanned) or (int(status) and int(scanned)):
        return None
    if stamp and int(stamp) > int(uptime):
        return None
    if ((int(od) and not kinds & ((1 << 1) | (1 << 22))) or
            (int(pam) and not kinds & (1 << 7)) or
            ((int(account) or int(stamp or 0)) and not kinds & (1 << 9))):
        return None
    return int(uptime), account, int(stamp) if stamp else None


def policy_results(body):
    """Return both directory results only after validating the entire sample."""
    match = POLICY.fullmatch(body)
    if not match:
        return None
    fields = {}
    for (name, low, high), raw in zip(POLICY_FIELDS, match.groups()):
        value = int(raw)
        if not low <= value <= high:
            return None
        fields[name] = value
    return fields[b"up"], fields[b"local"], fields[b"auth"]


def aks_sequence(body):
    match = AKS.fullmatch(body)
    if not match:
        return None
    for (_, low, high), raw in zip(AKS_FIELDS, match.groups()):
        if not low <= int(raw) <= high:
            return None
    return int(match[1])


AUDIO = re.compile(
    rb"\[q8b-audio\] step=-?\d{1,2} rc=-?\d{1,10} hal=\d{1,10}(?:/\d{1,20}){5} "
    rb"(?:client=\d{1,2} )?"
    rb"adsp=-?\d{1,3}(?:/-?\d{1,10}){6} graph=-?\d{1,3}(?:/-?\d{1,10}){4} "
    rb"pcm=\d{1,10}(?:/\d{1,10}){2} vtio=\d{1,10}(?:/\d{1,10}){3}/-?\d{1,10} "
    rb"dp=[0-9a-f]{1,8}/-?\d{1,10}/[012]/[0-9a-f]{1,8} clk=[0-9a-f]{1,8}(?:/[0-9a-f]{1,8}){3} "
    rb"rb=[0-9a-f]{1,8}(?:/[0-9a-f]{1,8}){7}"
    rb"(?: port=[012] played=\d{1,10}(?:/\d{1,10}){2})?")
NVME_FAILURE = re.compile(
    rb"\[q8b-nvme\] (?:timeout|controller|unexpected completion|command status) q=[01] cid=\d{1,5} "
    rb"op=(?:0x)?[0-9a-f]{1,2} nsid=\d{1,10} cdw10=(?:0x)?[0-9a-f]{1,8} cdw11=(?:0x)?[0-9a-f]{1,8} "
    rb"cdw12=(?:0x)?[0-9a-f]{1,8} sq=(?:0x)?[0-9a-f]{1,8} cqe=(?:0x)?[0-9a-f]{1,8} csts=(?:0x)?[0-9a-f]{1,8}"
    rb"(?: phase=(?:before|wait|complete) up=\d{1,10} us=\d{1,20})?")
NVME_HEALTH = re.compile(
    rb"\[q8b-nvme-health\] seq=\d{1,10} up=\d{1,10} k=\d{1,5} peak=\d{1,5} sensor=\d{1,5}(?:/\d{1,5}){2}"
    rb" warning=[0-9a-f]{1,2} limits=\d{1,5}/\d{1,5} range=\d{1,5}/\d{1,5} hctm=\d{1,5}/\d{1,5}"
    rb" ps=(?:-1|[0-9]|[12][0-9]|3[01]) apst=(?:-1|[01]) mins=\d{1,10}/\d{1,10}"
    rb" events=\d{1,10}/\d{1,10} secs=\d{1,10}/\d{1,10} unsafe=\d{1,20} media=\d{1,20}"
    rb" errors=\d{1,20} read=\d{1,20} written=\d{1,20} maxus=\d{1,10}/\d{1,10}"
    rb"(?: ps3=\d{1,10}/\d{1,10} idle=\d{1,10} pauses=\d{1,10})?")
NVME_LINK = re.compile(
    rb"\[q8b-nvme-link\] fault=[01] checks=[0-9a-f]{1,8} csts=[0-9a-f]{1,8} ltssm=[0-9a-f]{1,8}"
    rb" irq=[0-9a-f]{1,8} debug=[0-9a-f]{1,8}/[0-9a-f]{1,8}"
    + b"".join(b" " + name + rb"=[0-9a-f]{1,8}(?:/[0-9a-f]{1,8}){3}" for name in b"parf aer rc up down ep".split())
    + rb" bar=[0-9a-f]{1,16}/[0-9a-f]{1,16}")
UI_KEYS = set(b"ws login setup finder dock systemui render chooser usb uerr udev urx ukbd umouse "
              b"logstate rounds logerr rooterr dataerr wrmib wbegin wend wpages "
              b"uopen uke upe frame free wire ram fail restart "
              b"createerr geterr acctdone acctstatus".split())
STOP_KEYS = set(b"mode stage stop ack irq reply power rsc reset gxstop retain drained errors last rc "
                b"detail base flip copy err pin vb".split())
TYPEC = re.compile(
    rb"\[q8b-typec\] port=[01] glink=[01] known=[01] connected=[01] cc=[012] role=[012] source=[01] "
    rb"power=[0-7] rdo=[0-9a-f]{1,8} data=[01] pin=[03456] lanes=[024] hpd=[01] "
    rb"phy=-?\d{1,10} dma=-?\d{1,10} cb=\d{1,3} fsr=[0-9a-f]{1,8} usb=-?\d{1,10} "
    rb"hs=\d{1,2} ss=\d{1,2} irq=\d{1,10} src=[0-9a-f]{1,8} dp=-?\d{1,10} video=[01] events=\d{1,10}"
    rb"(?: dev=\d{1,4} hubs=\d{1,4} ifs=\d{1,4} ms=\d{1,4} media=\d{1,4})?"
    rb"(?: vbus_mv=\d{1,7} avg_ma=\d{1,7} peak_ma=\d{1,7})?")
LAN_PREFIX = b"[q8b-lan] "
# RadxaQ8BLan.cpp also reports the fixed failure strings from RadxaQ8BLanPcie and RadxaQ8BLanLink.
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


def bluetooth_evidence(text):
    match = re.fullmatch(r"ready=([01]) open=([01]) hci=(\d{1,3}) vendor=(\d{1,5}) "
                         r"tx=(\d{1,20}) rx=(\d{1,20}) reset=(\d{1,10}) version=(\d{1,10}) fail=(\d{1,10})", text)
    if not match:
        return False
    _, _, hci, vendor, tx, rx, reset, version, fail = map(int, match.groups())
    return hci < 256 and vendor < 65536 and max(tx, rx) < 1 << 64 and max(reset, version, fail) <= MAX_SEQ


def radio_evidence(text):
    # _status verifies a successful trial. A resident sample can also report
    # failed initialization (stages 2/3), a failed scan submission or shutdown.
    row = radio._fields(text, radio._RADIO)
    m1, m2, m3, m4 = row["eapol"]
    return (row["stage"] in range(9) and -(1 << 31) <= row["rc"] < 1 << 31
            and row["bss"] <= min(128, row["beacon"]) and row["result"] <= 14
            and (row["ch"] in radio._CHANNELS or (not row["ch"] and not row["state"]))
            and row["state"] <= 5 and (not row["state"] or row["joins"] > 0)
            and row["link"] == (row["state"] in (4, 5)) and row["port"] == (row["state"] == 5)
            and row["ptk"] <= row["link"] and m2 <= m1 and m4 <= m3)


def signed_code(text, bits=32):
    value = int(text)
    limit = 1 << (bits - 1)
    if str(value) != text or not -limit <= value < limit:
        raise ValueError("无线返回码格式或范围错误")
    return value


def wlan_evidence(text):
    summary, _, details = text.partition(" assoc=")
    row = radio._fields(summary, "kernel ioctl scan_req scan_ok scan_done get11 rows end joins op len rc link port")
    assoc, _, details = details.partition(" auth=")
    auth, _, event = details.partition(" event=")
    count, length, rc = assoc.split("/")
    count, length, rc = radio._count(count), radio._count(length), signed_code(rc)
    lower, upper, cipher = map(radio._count, auth.split("/"))
    result, post = event.split("/")
    result, post = radio._count(result), signed_code(post)

    # scan_done includes autonomous scans. Only compare requests counted
    # together under the driver's sample lock.
    if (row["scan_ok"] > row["scan_req"] or row["rows"] + row["end"] > row["get11"]
            or row["scan_req"] + row["get11"] + row["joins"] > row["kernel"] + row["ioctl"]
            or not row["port"] <= row["link"] <= 1 or not -(1 << 31) <= row["rc"] < 1 << 31
            or result not in (0, 1, 2, 9, 21) or (not result and post)):
        return False
    # A leave can follow a failed association before the next heartbeat.
    # Its op/len/rc replace only the last request, not the association tuple.
    if count > row["joins"] or (not count and (length or rc or lower or upper or cipher)):
        return False
    # An invalid request length is itself useful evidence. It fails before
    # the driver can populate the three format counters.
    if count and length not in (592, 656) and (not rc or lower or upper or cipher):
        return False
    if not row["joins"]:
        return not (row["op"] or row["len"] or row["rc"])
    if row["op"] == 20:
        return count > 0 and (length, rc) == (row["len"], row["rc"])
    return row["op"] in (22, 29) and count < row["joins"]


def wifi_client_evidence(text):
    row = radio._fields(text, "open clients methods rows end errors")
    return (row["clients"] <= row["open"] and (not row["methods"] or row["clients"] > 0)
            and row["rows"] + row["end"] + row["errors"] <= row["methods"])


def net_evidence(text):
    if text.startswith("stage="):
        # The replay verifier checks both the complete online probe and the
        # fixed failure stages, including their flags and timeout semantics.
        radio._network([(0, "[q8b-net] " + text)])
        return True
    if text.startswith("service="):
        row = radio._fields(text, "service active sc_ok ieee enabled")
        return (row["service"] == 1 and row["active"] <= 1 and row["sc_ok"] <= 1
                and row["enabled"] <= row["ieee"] and (not row["ieee"] or row["sc_ok"] == 1))
    if text.startswith("scan="):
        # NSError.code is printed as a signed long on arm64.
        match = re.fullmatch(r"scan=[12] rc=(-?[0-9]+) count=([0-9]+)", text)
        if not match:
            return False
        rc, count = signed_code(match[1], 64), radio._count(match[2])
        return not rc or not count
    if not text.startswith("cw="):
        return False
    row = radio._fields(text, "cw enum_ok interfaces matches power channels_ok channels cache_ok cached")
    return (all(row[key] <= 1 for key in ("cw", "enum_ok", "power", "channels_ok", "cache_ok"))
            and row["matches"] <= row["interfaces"] and (not row["interfaces"] or row["enum_ok"] == 1)
            and (not row["cw"] or row["matches"] == 1)
            and (row["cw"] == 1 or not (row["power"] or row["channels_ok"] or row["cache_ok"]))
            and (not row["channels"] or row["channels_ok"] == 1)
            and (not row["cached"] or row["cache_ok"] == 1))


WIRELESS_REPORTS = {
    b"[q8b-bt]": bluetooth_evidence,
    b"[q8b-radio]": radio_evidence,
    b"[q8b-wlan]": wlan_evidence,
    b"[q8b-wifi-client]": wifi_client_evidence,
    b"[q8b-net]": net_evidence,
}


def wireless_evidence(body):
    """Validate one complete anonymous heartbeat before recording any of it."""
    name, _, data = body.partition(b" ")
    validate = WIRELESS_REPORTS.get(name)
    if not validate or len(body) >= 512 or not data.isascii():
        return False
    try:
        return validate(data.decode("ascii"))
    except ValueError:
        return False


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
        self.live_deadline = 0
        self.lock_level = 0
        self.decision_up = 0
        self.policy_up = 0
        self.pam_up = 0
        self.pam_lock = None
        self.aks_last = 0
        self.aks_recent = {}
        self.partial = bytearray()
        # The head stays in place until its own ACK. No other request owns this queue.
        self.keys = deque()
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

    def clear_keys(self):
        self.keys.clear()
        self.partial.clear()

    def observe_pam(self, up, account, stamp):
        # The same failure can recur in every scan. New firmware also dates
        # the event so a later failure of the same kind can raise a fresh alert.
        if up < self.pam_up:
            return
        self.pam_up = up
        if account in (b"1024", b"1025") and (account, stamp) != self.pam_lock:
            self.pam_lock = account, stamp
            self.warn_lock(up, temporary=account == b"1024")

    def observe_policy(self, up, local, auth):
        if up <= self.policy_up:
            return
        self.policy_up = up
        if local == auth == 0 and up > self.decision_up:
            self.decision_up = up
            self.lock_level = 0
        elif 5305 in (local, auth) or 5304 in (local, auth):
            self.warn_lock(up, temporary=5305 not in (local, auth))

    def warn_lock(self, up, *, temporary):
        # A cumulative failure cannot override an equal or newer explicit allow.
        if up < self.decision_up or (up == self.decision_up and not self.lock_level):
            return
        self.decision_up = up
        level = 1 if temporary else 2
        if level <= self.lock_level:
            return
        self.lock_level = level
        self.clear_keys()
        reason = "账户暂时锁定" if temporary else "账户已锁定"
        print(f"{reason}，已停止待发按键。请查看登录窗口中的恢复提示。", flush=True)

    def record_aks(self, seq, row):
        if seq <= self.aks_last:
            if seq not in self.aks_recent:
                print(f"AKS 序号回退 seq={seq}，观测不完整", flush=True)
            elif self.aks_recent[seq] and self.aks_recent[seq] != row:
                self.aks_recent[seq] = None
                print(f"AKS 序号冲突 seq={seq}，观测不完整，请排除此序号", flush=True)
            return
        if seq > self.aks_last + 1:
            print(f"AKS 缺号 {self.aks_last + 1}-{seq - 1}，观测不完整", flush=True)
        self.aks_last = seq
        self.aks_recent[seq] = row
        if len(self.aks_recent) > AKS_HISTORY:
            del self.aks_recent[next(iter(self.aks_recent))]
        self.record(row)

    def manual(self, lines):
        overflow = False
        for text in lines:
            if text == "quit":
                return "quit"
            if not text or overflow:
                continue
            parts = text.lower().split()
            if len(parts) == 2 and parts[0] in ("key", "shift") and parts[1] in TRIAL_UART["KEYS"]:
                if len(self.keys) >= MAX_KEYS:
                    self.clear_keys()
                    print("按键队列已满，已丢弃待发按键", flush=True)
                    overflow = True
                    continue
                self.keys.append(" ".join(parts))
                if len(self.keys) > 1:
                    continue
            else:
                self.clear_keys()
            self.send(text)
        if self.header or self.restarting or self.stopping or (self.pending is not None and not self.keys):
            self.partial.clear()

    def send(self, text, *, guided=False):
        if not self.tag or self.restarting or self.stopping:
            self.clear_keys()
            return
        text = text.lower()
        if not guided and text == "help":
            print(HELP, flush=True)
            return
        if not guided and self.guide:
            self.guide.stop("收到手动命令")
        now = time.monotonic()
        if (self.pending is not None or self.header or self.last_live is None or
                now - self.last_live > TIMEOUT or (self.keys and now >= self.live_deadline)):
            self.clear_keys()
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
                self.clear_keys()
                print(HELP, flush=True)
                return
        self.sequence = sequence
        if os.write(self.fd, packet) != len(packet):
            raise ValueError("串口短写，已停止本轮发送")
        self.pending = sequence
        self.guided = text if guided else None
        self.expected = TRIAL_UART["preview_dimensions"](text)
        self.restarting = text == "restart"
        self.deadline = time.monotonic() + TIMEOUT

    def expire(self):
        now = time.monotonic()
        if now >= self.live_deadline:
            self.clear_keys()
        if now < self.deadline:
            return
        if self.header:
            # A partial binary reply has no safe text boundary for rediscovery.
            raise ValueError("画面接收超时，已停止本轮发送")
        if self.pending is not None:
            self.clear_keys()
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
            if self.header or self.restarting or self.stopping:
                self.clear_keys()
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
            if not self.tag and row.startswith(b"Q8B ") and (
                    TYPEC.fullmatch(row[4:]) or (row.startswith(b"Q8B [q8b-bt] ") and wireless_evidence(row[4:]))):
                self.record(row)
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
            fields = telemetry(state[2], UI_KEYS, rb"\d{1,20}")
            if any(int(value) > ((1 << 64) - 1 if key in (b"wbegin", b"wend", b"wpages") else MAX_SEQ)
                   for key, value in fields.items()):
                return
            sequence = int(state[1])
            if b"ws" not in fields or b"frame" not in fields or sequence > MAX_SEQ:
                return
            self.tag = tag.decode()
            if fields.get(b"restart", b"0") != b"0":
                self.restarting = True
            # A lost ACK is ambiguous. Reopen only when the board confirms
            # processing our sequence and explicitly reports no queued reboot.
            if (self.restarting and self.pending is None and sequence >= self.sequence
                    and fields.get(b"restart") == b"0"):
                self.restarting = False
                print("板端确认重启未调度，可重新发送命令", flush=True)
            if sequence > self.sequence:
                # An intervening request outside this console may have changed focus.
                self.clear_keys()
                self.sequence = sequence
            self.last_live = time.monotonic()
            # ACKs refresh request liveness, but only a real heartbeat authorizes more keys.
            self.live_deadline = self.last_live + TIMEOUT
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
        if (NVME_FAILURE.fullmatch(body) or NVME_HEALTH.fullmatch(body) or
                NVME_LINK.fullmatch(body) or AUDIO.fullmatch(body)):
            self.record(row)
            return
        if body.startswith(b"[q8b-nvme"):
            self.record(prefix + b"[q8b-nvme-invalid]")
            return
        if body.startswith(b"[q8b-login] "):
            results = login_results(body)
            if results is not None:
                self.record(row)
                self.observe_pam(*results)
            return
        if body.startswith(b"[q8b-policy] "):
            results = policy_results(body)
            if results is not None:
                self.record(row)
                self.observe_policy(*results)
            return
        if body.startswith(b"[q8b-aks] "):
            # Storage request numbers are independent of console commands and ACKs.
            seq = aks_sequence(body)
            if seq is not None:
                self.record_aks(seq, row)
            return
        if body.startswith(LAN_PREFIX):
            if lan_evidence(body[len(LAN_PREFIX):]):
                self.record(row)
            return
        if TYPEC.fullmatch(body) or wireless_evidence(body):
            self.record(row)
            return
        ack = ACK.fullmatch(body)
        if ack and int(ack[1]) == self.pending:
            self.record(row)
            self.last_live = time.monotonic()
            if ack[2] == b"ERR":
                self.clear_keys()
                self.restarting = False
            elif self.keys:
                self.keys.popleft()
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
        stack.callback(console.clear_keys)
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
                lines = TRIAL_UART["read_commands"](sys.stdin, console.partial)
                if lines is None:
                    console.clear_keys()
                    readers.remove(sys.stdin)
                    continue
                # Discard input from before the first LIVE instead of replaying
                # it when switching from passive listening to commissioning.
                if not attached or len(console.partial) > 1024:
                    console.clear_keys()
                    continue
                if console.manual(lines) == "quit":
                    return "quit"
            # A stop marker or focus change may have followed the ACK in this select cycle.
            if console.keys and console.pending is None:
                console.send(console.keys[0])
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
