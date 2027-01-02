"""Validate MT7925 evidence in one recovered RAM trial, without opening live devices."""
from collections import deque
from contextlib import redirect_stdout
from io import StringIO
from itertools import combinations
from pathlib import Path
import re
import runpy
import stat
import struct
from typing import NamedTuple
from uuid import UUID

import display_log_decoder as graphics
import boot_observation_timeline as timeline
from login_diagnostics import _STAMP
from resident_package_policy import radio_trial, video_trial


GOALS = ("scan", "peer", "online", "full", "corewlan", "manager", "system", "system-online")
VERIFY = Path(__file__).resolve().parents[1] / "50-verify/verify-boot-logs.py"
DIGESTS = ("sha256", "kernel_sha256", "base_sha256", "addon_sha256", "loader_sha256",
           "trustcache", "vroot", "seed_identity", "esp_before", "esp_after", "store_before", "store_after")


class Event(NamedTuple):
    at: float
    text: str


def _recovered(tag, trial, *, video=False):
    actual, timer = timeline._metadata(trial)
    selected = video_trial(trial) if video else radio_trial(trial)
    if (actual != tag or trial.get("profile") not in ("data-resume", "m3b-resume") or not selected
            or not 100 <= timer <= 1440 or trial.get("ram_policy") != 3 or trial.get("delta_format") != "QFD3"
            or not trial["boot_args"].isascii() or "log-sys=1" not in trial["boot_args"].split()
            or type(trial.get("delta_blocks")) is not int or not re.fullmatch("[0-9a-f]{8}", trial.get("crc32", ""))
            or any(trial.get(k) is not True for k in ("display", "ram_seed_report", "ram_io_report"))
            or "offline-legacy-validate" in {w.partition("=")[0] for w in trial["boot_args"].split()}):
        raise ValueError("需要同标签的 VIDEO_CODEC 独立 RAM 续启试验" if video else "需要同标签的 RADIO_TRIAL 独立 RAM 续启试验")
    for key in DIGESTS:
        value = trial.get(key)
        if not isinstance(value, str) or not re.fullmatch("[0-9a-f]{64}", value) or value == "0" * 64:
            raise ValueError(f"回收清单缺少有效的 {key}")
    for key in ("boot_id", "boot_id_after", "data_uuid"):
        value = trial.get(key)
        try:
            identifier = UUID(value)
        except (ValueError, TypeError, AttributeError):
            raise ValueError("回收清单中的引导或 Data UUID 无效") from None
        if not identifier.int or str(identifier) != value.lower():
            raise ValueError("回收清单中的引导或 Data UUID 无效")
    boot = trial.get("boot_before")
    changed = trial.get("changed")
    before, after = trial.get("host_utc_before"), trial.get("host_utc_after")
    if (not isinstance(boot, str) or boot != trial.get("boot_after") or "BootNext:" in boot
            or len(re.findall(r"^BootCurrent: [0-9a-fA-F]{4}$", boot, re.M)) != 1
            or len(re.findall(r"^BootOrder: [0-9a-fA-F]{4}(?:,[0-9a-fA-F]{4})*$", boot, re.M)) != 1
            or trial["boot_id"].lower() == trial["boot_id_after"].lower()
            or type(before) is not int or type(after) is not int or before <= 0 or after - before < timer
            or trial["store_before"] != trial["store_after"] or type(trial.get("store_generation")) is not int
            or trial["esp_before"] == trial["esp_after"]
            or changed not in (["efi/q8b/xnu_preboot.log"], ["efi/q8b/q8bstart.efi", "efi/q8b/xnu_preboot.log"])):
        raise ValueError("缺少 Ubuntu 重启、ESP 比对或原始 Data 全区一致性证据")
    return timer


def ram_capture(directory, tag, *, video=False):
    inputs = ("trial.json", "XNU_PREBOOT.LOG", "early.bin", "store.bin", "logwin.bin")
    if any(p.is_symlink() for p in (directory.parent.parent, directory.parent, directory)):
        raise ValueError("采集目录含软链接")
    for name in inputs:
        path = directory / name
        if path.is_symlink() or not path.is_file():
            raise ValueError(f"缺少独立的 {name}")
    trial = timeline.read_manifest(directory / "trial.json")
    timer = _recovered(tag, trial, video=video)
    blob = (directory / "logwin.bin").read_bytes()
    header, messages = timeline._decode(tag, blob)
    layout = ("msg_first", "msg_blocks", "slot_first", "slot_blocks", "slot_count")
    if tuple(header[k] for k in layout) != (1, 1024, 1025, 16, 447):
        raise ValueError("SHLOG001 分区与板端 BootLog 布局不符")
    # Validate exactly the bytes being replayed. The graphics CLI would also write display.png.
    logs = runpy.run_path(str(VERIFY))
    errors = []
    with redirect_stdout(StringIO()):
        args = logs["preboot"]((directory / "XNU_PREBOOT.LOG").read_text(), trial, True, errors)
        early = (directory / "early.bin").read_bytes()
        logs["early"](early)
        if b'vm: "vm_compressor_mode" is 2' not in early:
            raise ValueError("缺少 XNU 压缩器启动记录")
        logs["store"]((directory / "store.bin").read_bytes(), trial, errors)
        logs["window"](blob, trial, True, errors, handoff_args=args)
    if errors:
        raise ValueError("本轮 UEFI、RAM、SHNGDATA 或启动检查失败")
    rtc = re.search(r" q8b-rtc=0x([0-9a-f]{8})[0-9a-f]{8}$", args)
    if rtc and not trial["host_utc_before"] <= int(rtc[1], 16) <= trial["host_utc_after"]:
        raise ValueError("固件时钟不在本轮回收区间")
    echo = f"[cmdline] len={len(args)} autoreset=1/{timer} tail={args[-80:]}\n"
    samples = []
    clocks = timeline._samples(tag, timer, blob, header)
    slots = graphics._slots(blob, header, tag)
    for index, (clock, sample) in enumerate(zip(clocks, slots, strict=True)):
        at, _, _, adjacent = clock
        slot = sample[-1]
        if echo not in slot or (index and not adjacent) or "[panic]" in slot:
            raise ValueError(f"槽 {index} 交接参数或采样间隔异常")
        if not index:
            start = re.search(r"^\[timebase\] frequency=(\d+) physical=(\d+) ", slot, re.M)
            if not start or not 0 <= int(start[2]) - header["boot_id"] < int(start[1]):
                raise ValueError("SHLOG001 启动计数与首槽不符")
        samples.append(Event(at, slot))
    return timer, samples, messages, trial


def _capture(directory, tag, *, manager=False):
    timer, samples, messages, trial = ram_capture(directory, tag)
    system = trial.get("radio_wmt_only") or trial.get("radio_bt_transport") == "h4"
    events = _events(messages, samples[-1].at, system=system, manager=manager)
    external = [i for i, event in enumerate(events) if event.text == "[q8b-bt] match=external"]
    if trial.get("radio_bt_auto"):
        if len(external) != 1 or not 0 < external[0] < len(events) - 1:
            raise ValueError("缺少唯一的 MT7925 自动匹配记录")
        index = external[0]
        if (not events[index - 1].text.endswith("[q8b-btusb] load=1 rc=0")
                or not events[index + 1].text.endswith("[q8b-bt] system=handoff owner=0 rc=0 wmt=1")):
            raise ValueError("MT7925 自动匹配与固件交接时序不符")
    elif external:
        raise ValueError("非自动启动混入 MT7925 自动匹配记录")
    return timer, samples, events, trial


# printk may append an exec or a diagnostic to an unterminated preceding message.
# Accept its complete suffix with one physical-line clock, never an unframed helper claim.
_MARKER = re.compile(rb"(?:exec|exit): pid \d+ QcomMacosRadio\b|QcomMacosEthernet: |\[q8b-bt\] match=external(?=\n$)|"
                     rb"\[q8b-lan\] (?:bridge|mac)=|"
                     rb"\[q8b-(?:helper|pcie|radio|wifi|mtdma|mtmcu)\]|WTLWireless: (?:command|reload)")
_SYSTEM_MARKER = re.compile(_MARKER.pattern + rb"|(?:exec|exit): pid \S+ bluetoothd\b")
_MANAGER_MARKER = (rb"(?:exec|exit): pid \S+ airportd\b|"
                   rb"\[q8b-wlan\] (?:get=1 type=(?:19|11)\b|set=|available=1 |scan=|manager=)")
_SCAN_GAP = "unclocked WLAN transaction boundary"
_NOTE = re.compile(rb"\[q8b-(?:btusb|bt|net)\]|\[q8b-lan\] port=")


def _events(messages, end, *, system=False, manager=False):
    events = []
    markers = _SYSTEM_MARKER if system else _MARKER
    if manager:
        markers = re.compile(markers.pattern + rb"|" + _MANAGER_MARKER)
    for line in messages.splitlines(keepends=True):
        marker = markers.search(line)
        if not marker:
            if _NOTE.search(line):
                raise ValueError("发现无进程来源的无线报告")
            continue
        stamp = _STAMP.match(line)
        # A SET or completion appended to an unclocked printk fragment breaks
        # the chain at the last known clock. Never infer a request or completion.
        if (manager and not stamp and marker.start() and events
                and line.startswith((b"[q8b-wlan] scan=", b"[q8b-wlan] set="), marker.start())
                and not _STAMP.search(line) and not markers.search(line, marker.end()) and not _NOTE.search(line)):
            events.append(Event(events[-1].at, _SCAN_GAP))
            continue
        if (not stamp or not line.endswith(b"\n") or b"\0" in line or b"\r" in line
                or (marker.start() != stamp.end() and line[marker.start() - 1:marker.start()].isspace())
                or b"q8b-" in line[:marker.start()] or b"m3b-" in line[:marker.start()]
                or _STAMP.search(line, stamp.end()) or markers.search(line, marker.end())
                or _NOTE.search(line, 0, marker.start())):
            raise ValueError("无线日志截断、拼接或缺少时间戳")
        # Form the exact integer timestamp before rounding to seconds. A
        # separate fractional addition can overshoot an equal slot clock.
        micros = int(stamp[1]) * 1_000_000 + int(stamp[2].ljust(6, b"0"))
        at = micros / 1_000_000
        if not 0 < at <= end or (events and at < events[-1].at):
            raise ValueError("无线日志时钟回退或超出本轮采样")
        events.append(Event(at, line[marker.start():-1].decode("ascii")))
    return events


def _sidecar(path, limit):
    try:
        info = path.lstat()
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(info.st_mode) or info.st_size > limit:
        raise ValueError(f"{path.name} 不是有效的独立回执")
    return path.read_bytes()


def host_receipt(directory, tag):
    rows = ("QCOM_MACOS_BLE_PEER READY", "QCOM_MACOS_BLE_PEER READ", "QCOM_MACOS_BLE_PEER PASS", "EXIT 0")
    expected = "".join(f"Q8B {tag} {row}\n" for row in rows).encode("ascii")
    try:
        raw = _sidecar(directory / "ble-peer.log", len(expected))
    except (OSError, ValueError):
        return "invalid"
    if raw is None:
        return "missing"
    return "valid" if raw == expected else "invalid"


def _count(value):
    if not re.fullmatch(r"0|[1-9][0-9]{0,9}", value) or int(value) > 0xffffffff:
        raise ValueError("无线计数超出 uint32 或格式错误")
    return int(value)


def _fields(text, names):
    fields = {}
    words = text.split(" ")
    if [word.partition("=")[0] for word in words] != names.split():
        raise ValueError("无线记录字段缺失、重复或次序错误")
    for word in words:
        key, _, value = word.partition("=")
        if key == "eapol":
            value = tuple(map(_count, value.split("/")))
            if len(value) != 4:
                raise ValueError("四次握手计数不完整")
        elif key in ("rc", "cleanup") and value.startswith("-"):
            value = -_count(value[1:])
            if not value:
                raise ValueError("无线返回码格式错误")
        elif key != "stage" or value.isdecimal():
            value = _count(value)
        fields[key] = value
    return fields


# Require ordered driver evidence as well as the periodically copied counters.
# W3 can reuse a resident patch. RAM still transfers 1,087,744 bytes with the pinned firmware.
_INIT = (
    ("[q8b-radio] stage=1 ", "rc=0"),
    ("[q8b-mtdma] pool ready ", "pages=256 page_size=16384"),
    ("[q8b-radio] stage=4 ", "rc=0"),
    ("[q8b-pcie] CFG0 ", r"\+[0-9a-f]+ root=10e17cb ep=792514c3"),
    ("[q8b-pcie] MEM ", r"\+[0-9a-f]+ bridge=40204000 command=[0-9a-f]{0,7}[23ab]/[0-9a-f]{0,7}[23ab] "
                        r"BAR0=410000000 BAR2=410200000"),
    ("[q8b-radio] stage=5 ", "rc=0"),
    ("[q8b-wifi] own=", r"(?:[1-9]|10)/(?:[1-9]|10) chip=[0-9a-f]{0,4}7925 lpctl=[0-9a-f]+"),
    ("[q8b-radio] stage=6 ", "rc=0"),
    ("[q8b-pcie] master=1 ", "ok=1"),
    ("[q8b-wifi] W2 pass: ", "WFDMA rings up"),
    ("[q8b-mtmcu] W3 patch ", "result=0 bytes=(?:0|187968)"),
    ("[q8b-mtmcu] W3 RAM ", "result=0 total=(?:1087744|1275712)"),
    ("[q8b-mtmcu] W3 N9 ", "ready=1 misc=[0-9a-f]{7}[37bf]"),
    ("[q8b-wifi] W3 pass: ", r"firmware running \(N9 ready\)"),
    ("[q8b-wifi] W4 pass: ", r"station ready \(MAC, domain, power\), scanning from the tick"),
    ("[q8b-wifi] W6 interface ", r"attached \(link down until a network is joined\)"),
    ("[q8b-radio] stage=7 ", "rc=0"),
)


def _startup(events):
    steps = [e.text for e in events if e.text.startswith("[q8b-radio] stage=")]
    expected = [f"[q8b-radio] stage={n} rc=0" for n in (1, 4, 5, 6, 7)]
    if steps not in (expected, expected + ["[q8b-radio] stage=8 rc=0"]):
        raise ValueError("Wi-Fi 初始化阶段或返回码异常，要求依次完成 1/4/5/6/7")
    stops = [e.text for e in events if e.text.startswith("[q8b-radio] stop")]
    if stops != (["[q8b-radio] stopped=1 chip=1 dma=1"] if len(steps) == 6 else []):
        raise ValueError("Wi-Fi 停机状态异常")
    driver = [e for e in events if not e.text.startswith("[q8b-helper]")]
    if any(re.search(r"fail|timeout|stall:| ok=0|misc=ffffffff|masterOff=0|idle=0|WTLWireless: ", e.text)
           for e in driver):
        raise ValueError("PCIe、DMA、MCU 或网络接口报告错误")
    registered = [e for e in driver if e.text == "QcomMacosEthernet: registered=1"]
    previous = -1
    for prefix, pattern in _INIT:
        rows = [(i, event) for i, event in enumerate(driver) if event.text.startswith(prefix)]
        if len(rows) != 1 or rows[0][0] <= previous or not re.fullmatch(pattern, rows[0][1].text[len(prefix):]):
            raise ValueError(f"无线初始化缺失、重复或异常 {prefix.strip()}")
        previous, current = rows[0]
    if len(registered) != 1 or registered[0].at > current.at:
        raise ValueError("缺少关联前注册的 QcomMacosEthernet 接口")
    patch, total = [int(e.text.rsplit("=", 1)[1]) for e in driver
                    if e.text.startswith(("[q8b-mtmcu] W3 patch ", "[q8b-mtmcu] W3 RAM "))]
    if total - patch != 1087744:
        raise ValueError("Wi-Fi 固件传输字节与补丁不符")
    shutdown = next((e.at for e in driver if e.text == "[q8b-radio] stage=8 rc=0"), None)
    return current.at, shutdown


_RADIO = "stage rc scans fail bss beacon events joins state result ch link port ptk eapol tx rx freed bad mcu"
_MONOTONIC = ("stage", "scans", "beacon", "events", "joins", "tx", "rx", "freed")
_CHANNELS = {*range(1, 14), *range(36, 65, 4), *range(100, 145, 4), *range(149, 166, 4)}


def _status(text, previous):
    row = _fields(text, _RADIO)
    if (row["stage"] not in (0, 1, 4, 5, 6, 7, 8) or any(row[k] for k in ("rc", "fail", "bad", "mcu"))
            or row["bss"] > min(row["beacon"], 128) or row["state"] > 5 or row["result"] > 1
            or any(row[k] > 1 for k in ("link", "port", "ptk"))):
        raise ValueError("无线阶段、扫描、MMIO 或 MCU 计数异常")
    if previous and any(row[k] < previous[k] for k in _MONOTONIC):
        raise ValueError("无线累计计数或阶段回退")
    if row["stage"] < 7 and any(row[k] for k in _MONOTONIC[1:]):
        raise ValueError("无线初始化完成前出现活动计数")
    m1, m2, m3, m4 = row["eapol"]
    if m2 > m1 or m4 > m3 or (previous and row["joins"] == previous["joins"]
                              and any(a < b for a, b in zip(row["eapol"], previous["eapol"]))):
        raise ValueError("EAPOL 计数不一致或回退")
    if not row["joins"] and (any(row[k] for k in ("state", "link", "ch", "tx", "rx", "freed")) or any(row["eapol"])):
        raise ValueError("Wi-Fi 关联之前出现链路或流量证据")
    if row["state"] == 5:
        if (not row["joins"] or row["result"] or row["ch"] not in _CHANNELS
                or not all(row[k] for k in ("link", "port", "ptk")) or not all(row["eapol"])):
            raise ValueError("Wi-Fi 关联、受控端口、PTK 或 EAPOL 四次握手不完整")
    elif row["port"] or row["ptk"] or row["link"] != (row["state"] == 4):
        raise ValueError("Wi-Fi 关联状态与端口或握手计数矛盾")
    return row


def _wifi(samples, events):
    ready, shutdown = _startup(events)
    active = []
    previous = None
    for at, slot in samples:
        rows = re.findall(r"^\[q8b-radio\] ([^\n]+)\n", slot, re.M)
        if not rows and previous is None and at < ready and "[q8b-radio]" not in slot:
            continue
        if len(rows) != 1 or slot.count("[q8b-radio]") != 1:
            raise ValueError("同槽无线记录缺失、截断或重复")
        row = _status(rows[0], previous)
        previous = row
        if row["stage"] == 8:
            if shutdown is None or at < shutdown:
                raise ValueError("无线停机快照缺少同轮排空事件")
        elif row["stage"] == 7:
            if at < ready:
                raise ValueError("无线活动早于驱动就绪")
            active.append((at, row))
        elif at > ready + 1:
            raise ValueError("无线驱动未持续运行")
    if len(active) < 3 or samples[-1].at - active[-1][0] > 5:
        raise ValueError("缺少连续的 Wi-Fi 就绪快照")
    end, last = active[-1]
    if (not all(last[k] for k in ("scans", "bss", "beacon", "events"))
            or last["scans"] > last["events"] + 1 or last["scans"] > end - ready + 1):
        raise ValueError("Wi-Fi 扫描缺少 BSS、信标或固件事件")
    if last["result"] or (last["joins"] and last["state"] != 5):
        raise ValueError("Wi-Fi 末槽关联未完成")
    # scans counts starts. Another scan or a join requires the previous scan to finish.
    if last["joins"]:
        _association(events, active)
    else:
        if any(e.text.startswith(("[q8b-wifi] W5 ", "QcomMacosEthernet: link=1")) for e in events):
            raise ValueError("关联事件与 Wi-Fi 计数不符")
        recent = [r for at, r in active if end - at <= 40]
        if last["scans"] < 2 or any(last[k] <= recent[0][k] for k in ("scans", "beacon", "events")):
            raise ValueError("Wi-Fi 扫描停滞，末段缺少新的扫描、信标或固件事件")
    return active


def _stop(directory, tag, last, *, required):
    # The serial checkpoint follows the final SHLOG001 commit. Only older trials can lack it.
    raw = _sidecar(directory / "radio-stop.log", 512)
    if raw is None:
        if required:
            raise ValueError("radio_hardware 试验缺少同轮 radio-stop.log 排空回执")
        return "missing"
    prefix = f"Q8B {tag} [q8b-radio] ".encode("ascii")
    if not raw.startswith(prefix) or raw.count(b"\n") != 1 or not raw.endswith(b"\n"):
        raise ValueError("radio-stop.log 格式或标签不符")
    row = _status(raw[len(prefix):-1].decode("ascii"), last)
    if row["stage"] != 8 or any(row[k] != last[k] for k in ("joins", "state", "result", "ch", "link", "port", "ptk")):
        raise ValueError("radio-stop.log 未确认同轮 Wi-Fi 排空")
    return "valid"


def _relay_helper(events, timer):
    """An early exclusive USB pump overlaps the launchd network observer."""
    launches = [e for e in events if re.fullmatch(r"exec: pid [1-9]\d{0,4} QcomMacosRadio", e.text)]
    exits = [e for e in events if re.match(r"exit: pid \d+ QcomMacosRadio\b", e.text)]
    if len(launches) != 2 or len(exits) != 2:
        raise ValueError("H4 需要独立的转发进程和系统观察进程")
    relay, observer = [int(e.text.split()[2]) for e in launches]
    if (relay == observer or min(relay, observer) <= 1
            or not launches[0].at < 30 or not launches[0].at < launches[1].at < exits[0].at < exits[1].at
            or not timer - 14 <= exits[0].at < timer - 10 or not timer - 10 <= exits[1].at <= timer
            or exits[0].text != f"exit: pid {relay} QcomMacosRadio status 0"
            or exits[1].text != f"exit: pid {observer} QcomMacosRadio status 0"):
        raise ValueError("H4 进程生命周期或退出状态异常")
    notes = []
    started = {relay: "[q8b-bt] relay=1", observer: "[q8b-bt] helper=1"}
    ready = False
    for at, text in events:
        if not text.startswith("[q8b-helper]"):
            continue
        record = re.fullmatch(r"\[q8b-helper\] pid=([1-9]\d{0,4}) (\[q8b-(?:btusb|bt|net|lan)\] [ -~]+)", text)
        if not record or record[2].count("[q8b-") != 1 or not 11 <= len(record[2]) <= 255:
            raise ValueError("H4 报告正文或来源缺失")
        pid, body = int(record[1]), record[2]
        index = int(pid == observer)
        if pid not in (relay, observer) or not launches[index].at < at < exits[index].at:
            raise ValueError("H4 报告超出进程生命周期")
        if pid in started:
            if body != started.pop(pid):
                raise ValueError("H4 进程角色与启动顺序不符")
            continue
        if body.startswith("[q8b-bt] system=relay"):
            if pid != observer or ready or body != "[q8b-bt] system=relay rc=0":
                raise ValueError("H4 观察进程未读回控制器状态")
            ready = True
            continue
        transfer = body.startswith(("[q8b-btusb] ", "[q8b-bt] h4 ")) or re.match(
            r"\[q8b-bt\] system=(?:reopen|resume|recipient|legacy|address|h4|h4_close) ", body) is not None
        if transfer != (pid == relay) or (pid == observer and body.startswith("[q8b-bt] ") and not ready):
            raise ValueError("H4 传输和系统观测来自错误进程或时序异常")
        notes.append(Event(at, body))
    if started or not ready:
        raise ValueError("缺少 H4 转发或系统接管标记")
    return notes, exits[1].at, "0"


def _usb942(text):
    fields = "rc step usb cleanup reset version hci vendor"
    last_step = 15
    if " idle=" in text:
        fields += " commands idle active max_ms"
        last_step = 25
    elif " commands=" in text:
        fields += " commands"
        last_step = 18
    result = _fields(text, fields)
    step, rc = result["step"], result["rc"]
    if result["cleanup"]:
        raise ValueError("USB 942 预检未确认管道排空和接口释放")
    # CLOSE and DONE kept their original numbers when commands and SCO were added.
    closing = step in (14, 15)
    if (not 1 <= step <= last_step or not -(2**31) <= rc <= 0
            or (step == 15) != (rc == 0) or (not rc and result["usb"])
            or result["reset"] != int(step >= 11) or result["version"] != int(step >= 14)
            or (result["version"] and (result["hci"], result["vendor"]) != (13, 70))
            or ("commands" in result and result["commands"] != int(closing or step >= 19))):
        raise ValueError("异步 USB 控制器确认或预检阶段异常")
    if "idle" not in result:
        return

    # Each pass selects 0,1,2,3,4,5,6,0. A deadline can expire just after
    # a successful selection, before the worker advances to the next step.
    idle, active, max_ms = result["idle"], result["active"], result["max_ms"]
    if closing:
        valid = idle == active == 8
    elif step < 22:
        valid = idle == active == max_ms == 0
    elif step == 22:
        valid = idle <= 1 and not active
    elif step == 23:
        valid = 1 <= idle <= 8 and not active
    elif step == 24:
        valid = idle == 8 and not active
    else:  # IF0 interrupt read armed
        valid = idle == 8 and active <= 8
    # max_ms covers one selection. The shared HCI/SCO deadline can still
    # expire with a smaller maximum, in which case rc records the failure.
    if not valid or (not rc and max_ms >= 3000):
        raise ValueError("USB 942 SCO 预检阶段、切档计数或耗时异常")


def _helper(events, timer, *, preload=False):
    launches = [e for e in events if re.match(r"exec: pid \d+ QcomMacosRadio\b", e.text)]
    exits = [e for e in events if re.match(r"exit: pid \d+ QcomMacosRadio\b", e.text)]
    if preload:
        if (len(launches) != 2 or len(exits) != 2 or launches[0].text == launches[1].text
                or not launches[0].at < exits[0].at < launches[1].at < exits[1].at
                or exits[0].at - launches[0].at > 15):
            raise ValueError("WMT 装载进程与系统观察进程重叠、重复或超时")
        match = re.fullmatch(r"exec: pid ([1-9]\d{0,4}) QcomMacosRadio", launches[0].text)
        if not match or int(match[1]) <= 1 or exits[0].text != f"exit: pid {match[1]} QcomMacosRadio status 0":
            raise ValueError("提前装载蓝牙固件未正常退出")
        early = []
        prefix = f"[q8b-helper] pid={match[1]} "
        for event in events:
            if event.at > exits[0].at or not event.text.startswith("[q8b-helper]"):
                continue
            if (not launches[0].at < event.at < exits[0].at or not event.text.startswith(prefix)
                    or not 11 <= len(event.text) - len(prefix) <= 255 or event.text.count("[q8b-") != 2):
                raise ValueError("蓝牙预装载报告缺少匹配的 PID、时序或完整正文")
            early.append(Event(event.at, event.text.removeprefix(prefix)))
        if (len(early) not in (6, 7) or early[0].text != "[q8b-bt] preload=1"
                or not all(e.text.startswith("[q8b-btusb] ") for e in early[1:5])
                or early[-1].text != "[q8b-bt] system=handoff owner=0 rc=0 wmt=1"):
            raise ValueError("WMT 装载与 USB 所有权交接证据缺失")
        if len(early) == 7:
            probe = early[5]
            prefix = "[q8b-bt] system=usb942 "
            if (not probe.text.startswith(prefix) or early[4].text != "[q8b-btusb] load=1 rc=0"
                    or not early[4].at < probe.at < early[6].at):
                raise ValueError("异步 USB 探测未在 WMT 释放后、系统接管前完成")
            _usb942(probe.text.removeprefix(prefix))
        late, exit_at, status = _helper([e for e in events if e.at > exits[0].at], timer)
        if [e.text for e in late if e.text.startswith("[q8b-bt] system=preload ")] != ["[q8b-bt] system=preload rc=0"]:
            raise ValueError("蓝牙助手未读回本轮固件交接状态")
        return early[1:] + late, exit_at, status
    if len(launches) != 1 or len(exits) != 1:
        raise ValueError("需要唯一的 QcomMacosRadio 启动与退出记录")
    start, exit_event = launches[0], exits[0]
    match = re.fullmatch(r"exec: pid ([1-9]\d{0,4}) QcomMacosRadio", start.text)
    if not match or int(match[1]) <= 1:
        raise ValueError("无线助手 PID 无效")
    pid = match[1]
    status = re.fullmatch(rf"exit: pid {pid} QcomMacosRadio status (0|0x300)", exit_event.text)
    if not status or not timer - 10 <= exit_event.at <= timer:
        raise ValueError("无线助手退出码、PID 或运行期限异常")
    notes = []
    for event in events:
        if not event.text.startswith("[q8b-helper]"):
            continue
        record = re.fullmatch(rf"\[q8b-helper\] pid={pid} (\[q8b-(?:bt|btusb|net|lan)\] [ -~]+)", event.text)
        if (not record or not start.at < event.at < exit_event.at or not 11 <= len(record[1]) <= 255
                or record[1].count("[q8b-") != 1):
            raise ValueError("无线助手报告缺少匹配的 PID、时序或完整正文")
        notes.append(Event(event.at, record[1]))
    if not notes or notes[0].text != "[q8b-bt] helper=1":
        raise ValueError("缺少板端无线助手起始标记")
    return notes[1:], exit_event.at, status[1]


def _usb_activity(samples, begin, end, *, transactions=()):
    # Check continuity across the entire session, and require independent
    # progress in the slots bracketing each actual USB transaction.
    before = [s for s in samples if s.at <= begin]
    after = [s for s in samples if s.at >= end]
    if not before or not after:
        raise ValueError("USB 观测未覆盖蓝牙传输")
    first, last = before[-1].at, after[0].at
    activity = []
    for at, text in samples:
        fields = graphics.usb_fields(text)
        if fields and (fields.get("fsr") != "0" or fields.get("storms") != "0" or fields.get("dma") != "0"):
            raise ValueError("USB DMA 或中断错误")
        if not first <= at <= last:
            continue
        if (fields.get("stage") != "10" or fields.get("id") != "33313130" or fields.get("pm") != "3"
                or fields.get("hcs") != "6000340" or fields.get("src") != "7"
                or any(not re.fullmatch("[0-9a-f]{1,8}", fields.get(k, "")) for k in ("cmd", "sts"))
                or int(fields["cmd"], 16) & 5 != 5 or int(fields["sts"], 16) & 0x1805
                or not all(_count(fields.get(k, "")) for k in ("dev", "hubs", "ifs"))):
            raise ValueError("蓝牙传输期间 USB 主控、Hub 或接口未就绪")
        # The tree counts hubs and the HID receiver as devices too.
        if transactions and int(fields["dev"]) <= int(fields["hubs"]) + _count(fields.get("rx", "0")):
            raise ValueError("USB 快照缺少蓝牙设备")
        counts = _count(fields.get("irq", "")), _count(fields.get("progress", ""))
        if activity and any(a < b for a, b in zip(counts, activity[-1][1])):
            raise ValueError("USB 活动计数回退")
        activity.append((at, counts))
    for start, stop in transactions or [(begin, end)]:
        left = next((v for at, v in reversed(activity) if at <= start), None)
        right = next((v for at, v in activity if at >= stop and at > start), None)
        if not left or not right or any(a <= b for a, b in zip(right, left)):
            raise ValueError("蓝牙传输期间缺少 USB 中断或传输进展")


def _firmware(text, *, wmt_only=False):
    setup = _fields(text, "queries sections skipped blocks bytes retries warm resets versions")
    if (setup["resets"] != int(not wmt_only) or setup["retries"] or setup["warm"] > 1
            or setup["versions"] != (0 if wmt_only else 1 + setup["warm"])):
        raise ValueError("蓝牙控制器复位或版本查询未正常完成")
    if setup["warm"]:
        if any(setup[k] for k in ("queries", "sections", "skipped", "blocks", "bytes")):
            raise ValueError("蓝牙热启动混入固件下载记录")
        return
    # Nonempty sections of the pinned BT_RAM_CODE_MT7925_1_1_hdr.bin, WMT blocks <= 250 bytes.
    parts = (74176, 332224, 41472)
    if setup["sections"] + setup["skipped"] != len(parts) or not 3 <= setup["queries"] <= 60:
        raise ValueError("蓝牙固件分段或查询计数异常")
    sizes = {(sum(group), sum((n + 249) // 250 for n in group))
             for group in combinations(parts, setup["sections"])}
    if (setup["bytes"], setup["blocks"]) not in sizes:
        raise ValueError("蓝牙固件块数或传输字节不完整")


def _usb_attempt(usb):
    # launchd can beat hub enumeration. Only a complete no-device attempt with
    # zero activity may precede the single successful open (qcom_macos_radio.m).
    empty = "queries=0 sections=0 skipped=0 blocks=0 bytes=0 retries=0 warm=0 resets=0 versions=0"
    absent = ("stage=usb-open rc=-19 events=0 reports=0 malformed=0 stopped=0 matches=0 "
              "connected=0 nonce_reads=0 write_acks=0 disconnected=0")
    if len(usb) < 4 or (len(usb) - 4) % 3:
        raise ValueError("缺少完整的蓝牙 USB/HCI 探测")
    for i in range(0, len(usb) - 4, 3):
        interface, setup, probe = usb[i:i + 3]
        if (not re.fullmatch(r"interfaces=\d{1,5} matches=0 valid=1", interface.text)
                or setup.text != empty or probe.text != absent or probe.at > 76
                or usb[i + 3].at - probe.at < 2):
            raise ValueError("蓝牙打开前存在冲突或不完整的历史尝试")
    return usb[-4:]


def _bluetooth(notes, samples, status):
    # Future system transport observations are independent of this USB HCI/ATT proof.
    counts = dict(transport=0, system=0, other=0)
    usb, summaries = [], []
    for note in notes:
        if note.text.startswith("[q8b-btusb] "):
            usb.append(Event(note.at, note.text.removeprefix("[q8b-btusb] ")))
        elif note.text.startswith("[q8b-bt] "):
            text = note.text.removeprefix("[q8b-bt] ")
            key = text.partition("=")[0]
            if key == "rc":
                summaries.append(Event(note.at, text))
            elif key == "helper":
                raise ValueError("重复的蓝牙助手起始标记")
            else:
                counts[key if key in counts else "other"] += 1
    print(f"[MT7925 BT] transport={counts['transport']} system={counts['system']} other={counts['other']}")
    if len(summaries) != 1:
        raise ValueError("缺少唯一的板端蓝牙汇总")
    interface, interrupt, setup, probe = _usb_attempt(usb)
    summary = summaries[0]
    if (not re.fullmatch(r"interfaces=[1-9]\d{0,4} matches=1 valid=1", interface.text)
            or interrupt.text != "interrupt=0" or probe.at - interrupt.at < 5
            or not setup.at <= probe.at <= summary.at or summary.at - setup.at > 1):
        raise ValueError("蓝牙接口、事件管道或扫描时序异常")
    _firmware(setup.text)
    _usb_activity(samples, interrupt.at, probe.at)
    detail = _fields(probe.text, "stage rc events reports malformed stopped matches connected "
                     "nonce_reads write_acks disconnected")
    result = _fields(summary.text, "rc hci vendor reports complete")
    reports, events = detail["reports"], detail["events"]
    if (not 0 < events <= reports <= 25 * events or detail["malformed"] or detail["stopped"] != 1
            or result["reports"] != reports or result["rc"] != detail["rc"]
            or result["hci"] != 13 or result["vendor"] != 70):
        raise ValueError("BLE 广播、HCI 版本、厂商、停止状态或汇总计数异常")
    exchange = tuple(detail[k] for k in ("connected", "nonce_reads", "write_acks", "disconnected"))
    peer = (detail["stage"] == "done" and detail["rc"] == 0 and 0 < detail["matches"] <= reports
            and exchange == (1, 1, 1, 1) and result["complete"] == 1 and status == "0")
    # -ENOENT with a clean stop is the deliberate no-peer scan result. The helper exits with code 3.
    scan = (detail["stage"] == "scan" and detail["rc"] == -2 and not detail["matches"]
            and exchange == (0, 0, 0, 0) and result["complete"] == 0 and status == "0x300")
    if not (peer or scan):
        raise ValueError("BLE 板端连接、读取、写入确认、断开或退出码不一致")
    print(f"[MT7925 BLE] board={'peer' if peer else 'scan'} events={events} reports={reports} "
          f"matches={detail['matches']} nonce_reads={detail['nonce_reads']} write_acks={detail['write_acks']}")
    return peer


def _daemon(events, name):
    # The counters cover the entire boot. A second lifetime makes attribution ambiguous.
    daemon = [e for e in events if re.match(rf"(?:exec|exit): pid \S+ {name}\b", e.text)]
    if len(daemon) != 1:
        raise ValueError(f"{name} 缺少唯一启动记录、已退出或发生重启")
    launch = daemon[0]
    match = re.fullmatch(rf"exec: pid ([1-9]\d{{0,4}}) {name}", launch.text)
    if (not match or int(match[1]) <= 1
            or any(e != launch and e.text.startswith(f"exec: pid {match[1]} ") for e in events)):
        raise ValueError(f"{name} 启动记录或 PID 异常")
    return int(match[1]), launch.at


def _bluetooth_daemon(events, preload):
    _, launched = _daemon(events, "bluetoothd")
    if preload:
        released = next(e.at for e in events if e.text.startswith("exit: "))
        if released >= launched:
            raise ValueError("蓝牙固件交接必须先于 bluetoothd 首次启动")
    return launched


def _system_start(rows, trial, timer):
    # Both helper channels share a clock. Consume in physical order so a
    # timestamp tie cannot move an address, resume or handoff past its use.
    def take(prefix):
        if not rows or not rows[0].text.startswith(prefix):
            raise ValueError(f"系统蓝牙记录缺失或乱序，预期 {prefix.strip()}")
        event = rows.popleft()
        return Event(event.at, event.text.removeprefix(prefix))

    def opened(interface):
        if not re.fullmatch(r"interfaces=[1-9]\d{0,4} matches=1 valid=1", interface.text):
            raise ValueError("缺少本轮唯一的蓝牙 USB 接口")
        interrupt = take("[q8b-btusb] ")
        if interrupt.text != "interrupt=0":
            raise ValueError("蓝牙事件管道打开失败")
        return interrupt

    h4 = trial.get("radio_bt_transport") == "h4"
    interface = take("[q8b-btusb] ")
    # qcom_macos_btusb_open reports only the enumeration on -ENODEV. No probe
    # summary, error, matched device or second chance after a successful open.
    while h4 and re.fullmatch(r"interfaces=(?:0|[1-9]\d{0,4}) matches=0 valid=1", interface.text):
        retry = take("[q8b-btusb] ")
        if interface.at >= 75 or round(retry.at - interface.at, 6) < 2 or retry.at >= timer - 35:
            raise ValueError("H4 首次打开前的 USB 枚举重试时序异常")
        interface = retry
    interrupt = opened(interface)
    reopened = h4 and bool(rows) and rows[0].text.startswith("[q8b-btusb] interfaces=")
    if trial.get("radio_h4_reopen") and not reopened:
        raise ValueError("本轮 H4 清单要求重新打开同一 USB 接口")
    if reopened:
        second = take("[q8b-btusb] ")
        opened(second)
        reopen = take("[q8b-bt] system=reopen ")
        resume = take("[q8b-bt] system=resume ")
        if (second.at <= interrupt.at or reopen.at >= resume.at or reopen.text != "rc=0"
                or resume.text != "rc=0 stage=version"):
            raise ValueError("蓝牙重开接口后未确认真实 HCI 版本或时序异常")
        # The current helper emits both checks on success. Unmarked captures
        # may predate the recipient checks or the entire reopening sequence.
        if trial.get("radio_h4_reopen") or (rows and rows[0].text.startswith("[q8b-bt] system=recipient ")):
            recipient = _fields(take("[q8b-bt] system=recipient ").text, "device_ms ep0 rc intf_ms")
            legacy = _fields(take("[q8b-bt] system=legacy ").text, "ep0 rc ms")
            if recipient["ep0"] or recipient["rc"] or legacy["ep0"] or legacy["rc"]:
                raise ValueError("H4 重开后版本查询失败")
    firmware = take("[q8b-btusb] ")
    if interrupt.at >= firmware.at:
        raise ValueError("蓝牙固件装载时序异常")
    _firmware(firmware.text, wmt_only=not h4)
    if h4:
        if reopened and take("[q8b-bt] system=address ").text != "rc=0":
            raise ValueError("H4 未在接管前发布真实蓝牙控制器地址")
        start = take("[q8b-bt] system=h4 ")
        if start.text != "rc=0 hci=13 vendor=70":
            raise ValueError("H4 串口或控制器版本异常")
    else:
        if take("[q8b-btusb] ").text != "load=1 rc=0":
            raise ValueError("WMT 固件装载失败")
        if rows and rows[0].text.startswith("[q8b-bt] system=usb942 "):
            if not trial.get("radio_preload") or trial.get("radio_bt_auto"):
                raise ValueError("异步 USB 诊断仅适用于提前装载的内置传输")
            # A drained probe failure still permits handoff. Only system traffic proves takeover.
            probe = take("[q8b-bt] system=usb942 ")
            if not probe.text.startswith("rc=0 "):
                print(f"[MT7925 Bluetooth] usb942 {probe.text}")
        start = take("[q8b-bt] system=handoff ")
        if not re.fullmatch(r"owner=[01] rc=0 wmt=1", start.text):
            raise ValueError("缺少 WMT 释放接口及系统接管确认")
        if trial.get("radio_preload") and take("[q8b-bt] system=preload ").text != "rc=0":
            raise ValueError("蓝牙助手未确认预载固件")
        if trial.get("radio_bt_auto") and take("[q8b-bt] system=auto ").text != "rc=0":
            raise ValueError("蓝牙自动枚举观测与所选 USB 模式不符")
    return interrupt.at, firmware.at, start


def _takeover(event, h4, daemon_at, start):
    t = _fields(event.text, "samples matched interfaces device interface tool other owned first_ms last_ms "
                            "device_ms interface_ms drops first_drop_ms")
    samples = t["samples"]
    if (samples < 2 or t["matched"] != samples or t["interfaces"] != samples
            or t["drops"] or t["first_drop_ms"] or t["tool"] or t["other"] > samples):
        raise ValueError("系统接管期间 USB 蓝牙设备、接口或所有权中断")
    if h4:
        if any(t[key] for key in ("device", "interface", "owned", "first_ms", "last_ms", "device_ms", "interface_ms")):
            raise ValueError("H4 转发期间 bluetoothd 同时占用 USB")
        return t
    # 'owned' is the union of device and interface claims. An open device
    # would mask a lost interface in 'drops', so require interface zero in
    # every owned sample, including the first and last.
    if (t["other"] or not 2 <= t["owned"] <= samples or t["interface"] != t["owned"]
            or t["device"] > t["owned"] or t["first_ms"] != t["interface_ms"]
            or not t["first_ms"] < t["last_ms"] <= (event.at - start.at) * 1000 + 1
            or (t["device"] and not t["first_ms"] <= t["device_ms"] <= t["last_ms"])
            or (not t["device"] and t["device_ms"])):
        raise ValueError("未确认 bluetoothd 持续占用蓝牙接口")
    first_owner = event.at - (t["last_ms"] - t["first_ms"]) / 1000
    already_owned = start.text.startswith("owner=1 ")
    if daemon_at > first_owner or (already_owned and (daemon_at >= start.at or t["owned"] != samples)):
        raise ValueError("蓝牙接口所有权与 bluetoothd 生命周期或接管采样不符")
    return t


def _usb_clients(data, sco, takeover):
    clients = _fields(data, "dev_only bt_x bt_c tool_x tool_c other_x other_c other_only "
                            "usbd_x usbd_c proxy_x proxy_c comp_x comp_c unk_x unk_c "
                            "if0_x if0_c if1_n if1_x if1_c")
    exclusive = clients["bt_x"] + clients["tool_x"] + clients["other_x"]
    if (max(clients.values()) > takeover["samples"] or clients["if1_n"] > sco["samples"]
            or max(clients["if1_x"], clients["if1_c"]) > clients["if1_n"]
            or clients["other_x"] + clients["other_only"] != sco["other_device"]
            or clients["other_only"] > clients["other_c"]
            or clients["dev_only"] + exclusive > takeover["samples"]):
        raise ValueError("USB 设备和语音接口的所有者计数矛盾")
    for role, field in (("bt", "device"), ("if0", "interface")):
        pair = clients[role + "_x"], clients[role + "_c"]
        if not max(pair) <= takeover[field] <= sum(pair):
            raise ValueError("蓝牙设备和 HCI 接口的系统客户端计数矛盾")
    for suffix in ("_x", "_c"):
        counts = [clients[role + suffix] for role in ("usbd", "proxy", "comp", "unk")]
        if not max(counts) <= clients["other" + suffix] <= sum(counts):
            raise ValueError("USB 客户端角色计数矛盾")


_BRIDGE = ("[q8b-bt] h4 ", "[q8b-bt] system=h4_close ")


def _system_controller(rows, h4, daemon_at, start):
    observations = {}
    sco = claims = None
    for event in rows:
        if h4 and event.text.startswith(_BRIDGE):
            continue
        kind, _, data = event.text.removeprefix("[q8b-bt] ").partition(" ")
        if kind in ("system=takeover", "system=profiler", "system=log", "system=bm3_usb"):
            if kind in observations:
                raise ValueError("重复的系统蓝牙观测")
            observations[kind] = Event(event.at, data)
        elif kind == "system=first":
            failure = _fields(data, "window open config start control interrupt bulk usb_init usb_other uart "
                                    "hci stack power timeout stall no_response exclusive restart")
            if failure.pop("window") not in (0, 1) or any(failure.values()):
                raise ValueError("系统蓝牙传输或协议栈启动失败")
        elif kind == "system=route":
            route = _fields(data, "ext int default never switched init_failed reset_sent expired reset_expired")
            if any(route[k] for k in ("switched", "init_failed", "expired", "reset_expired")):
                raise ValueError("系统蓝牙传输切换、初始化失败或超时")
        elif kind == "system=power":
            power = _fields(data, "off failed timeouts tool_errors usb_events")
            if power["off"] or power["failed"]:
                raise ValueError("系统蓝牙已断电或上电失败")
        elif kind == "system=kernel":
            clients = _fields(data, "samples controller client")
            if not 0 <= clients["client"] <= clients["controller"] <= clients["samples"]:
                raise ValueError("系统蓝牙内核控制器观测计数异常")
        elif kind == "system=sco":
            if sco is not None:
                raise ValueError("重复的蓝牙语音接口观测")
            sco = _fields(data, "samples known mask other_device other_interface")
            if (sco["known"] > sco["samples"] or sco["mask"] > 127
                    or bool(sco["known"]) != bool(sco["mask"])):
                raise ValueError("蓝牙音频接口切档观测异常")
        elif kind == "system=clients":
            if claims is not None or sco is None or "system=takeover" not in observations:
                raise ValueError("蓝牙 USB 客户端观测重复或时序错误")
            claims = data
        elif kind == "system=heartbeat":
            pulse = _fields(data, "start received setup_failed manager_expired fatal orphan complete")
            if pulse["complete"] != 1 or pulse["setup_failed"] or pulse["manager_expired"] or pulse["fatal"]:
                raise ValueError("系统蓝牙启动异常或日志采集未完成")
        elif kind == "system=progress":
            progress = _fields(data, "registered configured runloop version commands features address "
                                     "stack_lock stack_timeout xpc_timeout rx_timeout heartbeat_lost")
            if any(progress[k] for k in ("stack_lock", "stack_timeout", "xpc_timeout", "rx_timeout", "heartbeat_lost")):
                raise ValueError("系统蓝牙看门狗超时或丢失控制器心跳")
        elif kind == "system=compat":
            compat = _fields(data, "profile_missing boot_errors last mt_unsupported")
            if compat["boot_errors"] or compat["last"] or compat["mt_unsupported"]:
                raise ValueError("系统蓝牙启动脚本失败或控制器不受支持")
        elif kind not in ("system=options", "system=request", "system=usb_pm", "transport=log",
                          "system=policy", "system=bluetool", "system=tool", "system=scripts"):
            raise ValueError("系统蓝牙混入其他探测、传输或异常记录")
    if list(observations) != ["system=takeover", "system=profiler", "system=log", "system=bm3_usb"]:
        raise ValueError("系统蓝牙接管、控制器或协议栈观测缺失或乱序")
    takeover, profiler, stack, bm3 = observations.values()
    ownership = _takeover(takeover, h4, daemon_at, start)
    if claims is not None:
        _usb_clients(claims, sco, ownership)
    state = _fields(profiler.text, "rc controller on off usb uart owner")
    print(f"[MT7925 Bluetooth] controller={state['controller']} on={state['on']} usb={state['usb']} "
          f"uart={state['uart']} owner={state['owner']}")
    if (profiler.at <= max(start.at, daemon_at)
            or state != dict(rc=0, controller=1, on=1, off=0, usb=int(not h4), uart=int(h4), owner=int(not h4))):
        raise ValueError("系统控制器上电、传输或 USB 所有者不符")
    values = _fields(stack.text, "valid count vm virtual usb h4 found absent unsupported open serial ready failed")
    faults = _fields(bm3.text, "open config start control interrupt bulk init other restart pid_changes "
                               "timeout stall no_response exclusive")
    transport, other = ("h4", "usb") if h4 else ("usb", "h4")
    if (values["valid"] != 1 or not 0 < values["ready"] <= values["count"] or values["vm"] or values["virtual"]
            or values["failed"] or any(faults.values()) or not 0 < values[transport] <= values["count"]
            or values[other] or (not h4 and (values["absent"] or values["unsupported"]))):
        raise ValueError("缺少同一 bluetoothd 持续有效的协议栈启动证据")
    return profiler.at


def _h4_exchange(rows, start, daemon_at, profiler_at):
    bridge = [e for e in rows if e.text.startswith(_BRIDGE)]
    if len(bridge) < 2 or not bridge[-2].text.startswith("[q8b-bt] h4 rc="):
        raise ValueError("H4 缺少传输汇总或关闭回执")
    finish, close = bridge[-2:]
    transfer = _fields(finish.text.removeprefix("[q8b-bt] h4 "), "rc commands events acl_in acl_out")
    if (profiler_at >= finish.at or close.text != "[q8b-bt] system=h4_close rc=0" or transfer["rc"]):
        raise ValueError("H4 串口、传输计数或收尾状态异常")
    pending = {}
    confirmed = set()
    transactions = []
    commands = replies = 0
    for event in bridge[:-2]:
        match = re.fullmatch(r"\[q8b-bt\] h4 opcode=0x([0-9a-f]{4})( status=0x00)?", event.text)
        if not match or event.at <= max(start.at, daemon_at):
            raise ValueError("H4 控制器命令、应答或发送时序异常")
        opcode, reply = match.groups()
        if reply:
            replies += 1
        else:
            commands += 1
        if opcode not in ("0c03", "1001"):
            continue
        if event.at >= profiler_at:
            raise ValueError("H4 初始化未在系统控制器观测前完成")
        if reply:
            if next(iter(pending), None) != opcode:
                raise ValueError("H4 初始化应答缺少对应命令或次序不符")
            transactions.append((pending.pop(opcode), event.at))
            confirmed.add(opcode)
        else:
            if opcode in pending:
                raise ValueError("H4 初始化命令在应答前重复发送")
            pending[opcode] = event.at
    if (pending or confirmed != {"0c03", "1001"}
            or commands > transfer["commands"] or replies > transfer["events"]):
        raise ValueError("H4 缺少实际控制器的初始化应答或传输计数不足")
    return transactions


def _system_bluetooth(notes, samples, trial, status, events, timer, exit_at):
    if status != "0":
        raise ValueError("系统蓝牙需要助手正常退出")
    h4 = trial.get("radio_bt_transport") == "h4"
    daemon_at = _bluetooth_daemon(events, trial.get("radio_preload"))
    rows = deque(e for e in notes if e.text.startswith(("[q8b-btusb] ", "[q8b-bt] ")))
    opened, firmware, start = _system_start(rows, trial, timer)
    if trial.get("radio_h4_relay") and start.at >= daemon_at:
        raise ValueError("H4 转发未在 bluetoothd 启动之前就绪")
    profiler_at = _system_controller(rows, h4, daemon_at, start)
    transactions = [(opened, firmware)]
    if h4:
        transactions.extend(_h4_exchange(rows, start, daemon_at, profiler_at))
    else:
        # Exclude the last WMT transfer from the system driver's progress.
        after_release = next((s.at for s in samples if s.at >= max(start.at, daemon_at)), None)
        if after_release is None or after_release >= profiler_at:
            raise ValueError("USB 接管与控制器观测之间缺少独立快照")
        transactions.append((after_release, profiler_at))
    _usb_activity(samples, opened, exit_at, transactions=transactions)


_CW_LOG = {
    "sample": "rc",
    "restart": "rc",
    "frames": "threads sync reply location bluetooth security prefs iokit config wifi",
    "log": "valid capped timeout airportd agent wifid clocksyncd",
    "scan": "request perform enter live ioctl exit done early timeout failed",
    "cache": "query daemon family cached updated empty delayed cancelled no_channels",
    "wifi": "no_if unpowered denied filtered assoc assoc_ok assoc_fail",
    "service": "state state_error xpc interrupted invalidated xpc_error",
    "clock": "missing lookup manager sync",
    "driver": "attach detach flags kev_fail callback bsd_init bsd_fail monitor_fail reg_fail "
              "event available unavailable action",
    "decision": "coex_wait coex_sent coex_fail scan_wait done_wait live_choice",
    "power": "up down pref on off issuing issued failed",
    "denied": "airportd agent wifid scan entitlement power filtered_airportd filtered_agent filtered_wifid",
}


def _corewlan(notes, enabled, required):
    rows = []
    scans = []
    diagnostics = set()
    origins = set()
    service = None
    for at, text in notes:
        if text.startswith("[q8b-net] service="):
            if service is not None or not enabled:
                raise ValueError("CoreWLAN 服务记录重复或与启动模式不符")
            service = _fields(text.removeprefix("[q8b-net] "), "service active sc_ok ieee enabled")
            if (service["service"] != 1 or service["active"] not in (0, 1) or service["sc_ok"] not in (0, 1)
                    or service["enabled"] > service["ieee"] or (service["ieee"] and not service["sc_ok"])):
                raise ValueError("CoreWLAN 网络服务状态矛盾")
            print(f"[CoreWLAN] active={service['active']} ieee={service['ieee']} enabled={service['enabled']}")
            continue
        if text.startswith("[q8b-net] diag="):
            kind, _, data = text.removeprefix("[q8b-net] diag=").partition(" ")
            if kind == "origin":
                if (not enabled or "frames" not in diagnostics or data in origins or len(origins) >= 60
                        or not re.fullmatch(r"(rpc|sync) [A-Za-z0-9]{1,32} [A-Za-z0-9 .:+?\[\]_-]{1,156}", data)):
                    raise ValueError("无线服务调用来源格式或时序异常")
                origins.add(data)
                continue
            if not enabled or kind not in _CW_LOG or kind in diagnostics:
                raise ValueError("CoreWLAN 诊断重复或与启动模式不符")
            _fields(data, _CW_LOG[kind])
            diagnostics.add(kind)
            continue
        if text.startswith("[q8b-net] scan="):
            reply = _fields(text.removeprefix("[q8b-net] "), "scan rc count")
            if (not rows or not rows[-1][1]["cw"] or not rows[-1][1]["power"]
                    or reply["scan"] != len(scans) + 1 or len(scans) >= 2 or (reply["rc"] and reply["count"])
                    or (scans and (scans[-1][0] >= rows[-1][0] or rows[-1][1]["cached"]
                                  or not rows[-1][1]["cache_ok"]))):
                raise ValueError("CoreWLAN 扫描顺序、接口状态或结果矛盾")
            scans.append((at, reply))
            print(f"[CoreWLAN] scan={reply['scan']} rc={reply['rc']} count={reply['count']}")
            continue
        if not text.startswith("[q8b-net] cw="):
            continue
        row = _fields(text.removeprefix("[q8b-net] "),
                      "cw enum_ok interfaces matches power channels_ok channels cache_ok cached")
        if (not enabled or any(row[key] > 1 for key in ("cw", "enum_ok", "power", "channels_ok", "cache_ok"))
                or row["matches"] > row["interfaces"] or (row["interfaces"] and not row["enum_ok"])
                or (row["cw"] and row["matches"] != 1)
                or (not row["cw"] and (row["power"] or row["channels_ok"] or row["cache_ok"]))
                or (row["channels"] and not row["channels_ok"]) or (row["cached"] and not row["cache_ok"])
                or (rows and at - rows[-1][0] < 14) or (scans and at - scans[-1][0] < 14)):
            raise ValueError("CoreWLAN 接口归属、观测时序或计数矛盾")
        rows.append((at, row))
    if rows:
        last = rows[-1][1]
        print(f"[CoreWLAN] samples={len(rows)} interfaces={last['interfaces']} matched={last['cw']} "
              f"power={last['power']} channels={last['channels']} cached={last['cached']}")
    if required and service is not None and (not service["active"] or not service["enabled"]):
        raise ValueError("匹配的 IEEE80211 系统网络服务未启用")
    if required and scans and not any(reply["count"] and not reply["rc"] for _, reply in scans):
        raise ValueError("CoreWLAN 主动扫描未返回网络")
    if required and (len(rows) < 2 or not all(row["cw"] and row["power"] and row["channels"] and row["cached"]
                                                for _, row in rows[-2:])):
        raise ValueError("缺少连续两次 CoreWLAN 真机接口、上电、支持信道及扫描缓存证据")


def _manager(events, active):
    pid, launched = _daemon(events, "airportd")
    ready = next(e.at for e in events if e.text == "[q8b-radio] stage=7 rc=0")
    queried = available = powered = result = None
    requested = completed = None
    scan = lists = delivered = batches = records = 0
    for at, text in events:
        if text == _SCAN_GAP:
            requested = completed = None
            continue
        if not text.startswith("[q8b-wlan] "):
            continue
        text = text.removeprefix("[q8b-wlan] ")
        if not ready < at <= active[-1][0]:
            raise ValueError("系统 Wi-Fi 请求或回执超出驱动活动区间")
        if text.startswith("get="):
            # The manager trace identifies airportd at GET19 and the first
            # complete GET11 copyout. Both must match the same live PID.
            row = _fields(text, "get type len rc pid")
            if row["pid"] != pid or at <= launched or row["rc"]:
                raise ValueError("airportd GET 请求的 PID、时序或返回码异常")
            if row["type"] == 19:
                if queried is not None or row["len"] < 24:
                    raise ValueError("airportd GET19 上电查询重复或长度异常")
                queried = at
            else:
                if result is not None or not powered or at <= powered or row["len"] < 0x8e8:
                    raise ValueError("airportd GET11 结果读取重复、过早或长度不足")
                result = at
        elif text.startswith("available="):
            row = _fields(text, "available post manager retry")
            if row["manager"]:
                if row["manager"] != pid or not queried or at <= queried or row["retry"] > 1:
                    raise ValueError("系统 Wi-Fi 可用通知与 airportd 身份或启动时序不符")
                if not row["post"] and not row["retry"]:
                    available = at
        elif text.startswith("set="):
            row = _fields(text, "set on cached rc pid")
            if row["pid"] != pid or row["rc"] or row["cached"]:
                continue
            if row["set"] == 19 and row["on"] == 1:
                if not queried or at <= queried:
                    raise ValueError("airportd SET19 早于电源查询")
                powered = at
            elif row["set"] in (10, 86) and not row["on"]:
                if not powered or not available or at <= max(powered, available):
                    raise ValueError("airportd 主动扫描缺少上电或可用通知")
                requested = at
        elif text.startswith("scan="):
            row = _fields(text, "scan post cache")
            # A completion can cover several merged requests. Compare its
            # sequence with starts in the next periodic radio snapshot.
            starts = next(r["scans"] for clock, r in active if clock >= at)
            if not scan < row["scan"] <= starts:
                raise ValueError("硬件扫描通知重复、回退或超过同期扫描次数")
            scan = row["scan"]
            completed = None
            if requested and requested < at and not row["post"] and not row["cache"]:
                completed = at
            requested = None
        elif text.startswith("manager="):
            # QcomMacosRadio counts successful GET11 copyouts and emits cumulative
            # totals at EIO (end of list), including cached and empty lists.
            row = _fields(text, "manager lists delivered")
            delta = row["delivered"] - delivered
            if (row["manager"] != pid or not result or at <= result
                    or row["lists"] != lists + 1 or row["lists"] > 64 or not 0 <= delta <= 128):
                raise ValueError("airportd GET11 列表 PID、时序或累计交付计数异常")
            lists, delivered = row["lists"], row["delivered"]
            if completed and completed < at and delta:
                batches += 1
                records += delta
            # A new SET can already be pending while this list is drained.
            completed = None
    if batches < 2:
        raise ValueError("缺少两次 airportd 主动扫描、硬件完成通知及其后的非空 GET11 列表")
    print(f"[Wi-Fi manager] airportd={pid} lists={lists} delivered={delivered} batches={batches} records={records}")


def _network(notes):
    # Flags emitted by qcom_macos_radio_net.c in IPv4, DHCP, DNS order. A path change
    # invalidates the just-probed lease and can trigger an immediate new probe.
    stages = {"interface": (0, 0, 0), "link": (0, 0, 0), "ipv4": (0, 0, 0), "dhcp": (1, 0, 0),
              "resolver": (1, 1, 0), "path_changed": (1, 1, 0), "dns": (1, 1, 0),
              "http": (1, 1, 1), "content": (1, 1, 1)}
    probes = []
    seen = False
    for at, text in notes:
        if not text.startswith("[q8b-net] ") or text.startswith(
                ("[q8b-net] cw=", "[q8b-net] scan=", "[q8b-net] diag=", "[q8b-net] service=")):
            continue
        seen = True
        text = text.removeprefix("[q8b-net] ")
        if text.startswith("stage=online "):
            result = _fields(text, "stage dhcp ipv4 dns http content tx rx online")
            # qcom_macos_radio_net.c sends a fixed 106-byte request and reads a bounded, complete Success page.
            if (not all(result[k] == 1 for k in ("dhcp", "ipv4", "dns", "content", "online"))
                    or result["http"] != 200 or result["tx"] != 106 or not 85 <= result["rx"] <= 8192):
                raise ValueError("在线探测的 DHCP、IPv4、DNS、HTTP 或正文证据不完整")
            probes.append(at)
        else:
            result = _fields(text, "stage dhcp ipv4 dns timeout online")
            # The helper retries DNS and HTTP with backoff. A failed probe
            # invalidates older success, including on an unchanged lease.
            if (result["online"] or result["timeout"] not in (0, 1) or
                    (result["timeout"] and result["stage"] not in ("dns", "http"))):
                raise ValueError("联网探测阶段与超时或在线标志矛盾")
            if (result["ipv4"], result["dhcp"], result["dns"]) != stages.get(result["stage"]):
                raise ValueError("网络阶段与 DHCP、IPv4 或 DNS 标志矛盾")
            probes.clear()
    if not seen:
        raise ValueError("缺少同一无线助手的网络观测")
    return probes


def _association(events, active):
    joins = [e for e in events if e.text.startswith("[q8b-wifi] W5 ")]
    links = [e for e in events if e.text.startswith("QcomMacosEthernet: link=")]
    # The last committed window can extend into orderly shutdown. A link
    # down is expected only after DMA has stopped and before stage 8.
    if len(links) == 2 and links[1].text == "QcomMacosEthernet: link=0 ok=1":
        end = [e.text for e in events if e.at > active[-1][0] and
               e.text.startswith(("[q8b-pcie] master=", "[q8b-mtmcu] stop ", "QcomMacosEthernet: link=",
                                  "[q8b-radio] stopped=", "[q8b-radio] stage="))]
        if end == ["[q8b-pcie] master=0 ok=1",
                   "[q8b-mtmcu] stop shutdown drv=1 idle=1 reset=1 masterOff=1",
                   "QcomMacosEthernet: link=0 ok=1", "[q8b-radio] stopped=1 chip=1 dma=1",
                   "[q8b-radio] stage=8 rc=0"]:
            links.pop()
    traffic = [e for e in events if e.text == "[q8b-wifi] W6 Wi-Fi TX and RX active"]
    channel = active[-1][1]["ch"]
    if (len(joins) != 3 or not re.fullmatch(rf"\[q8b-wifi\] W5 joining ch {channel} rssi -?\d+", joins[0].text)
            or joins[1].text != "[q8b-wifi] W5 associated, 4-way handshake"
            or joins[2].text != f"[q8b-wifi] W5 associated ch {channel} protected 1"
            or len(links) != 1 or links[0].text != "QcomMacosEthernet: link=1 ok=1"
            or len(traffic) != 1 or not joins[-1].at <= links[0].at <= traffic[0].at):
        raise ValueError("缺少唯一的 WPA2 关联、链路开启和双向流量证据")
    if any(r["joins"] for at, r in active if at < joins[0].at):
        raise ValueError("Wi-Fi 关联计数早于本轮关联")
    connected = [r for at, r in active if at >= joins[-1].at + 1]
    if (len(connected) < 3 or any(r["state"] != 5 or r["joins"] != 1 or r["ch"] != channel for r in connected)):
        raise ValueError("WPA2 关联未持续到本轮末槽")


def _online(events, active, probes, exit_at):
    # qcom_macos_radio_net waits 60 s, polls at 1 s and allows up to three 2 s DNS attempts plus 5 s for HTTP.
    last = active[-1][1]
    if not probes or not last["joins"] or exit_at - probes[-1] > 72:
        raise ValueError("缺少近期的 WPA2 联网探测")
    # A path replaced between two polls can yield a fresh success on the next poll.
    if any(not 1 <= b - a <= 72 for a, b in zip(probes, probes[1:])):
        raise ValueError("重复或中断的联网探测")
    if not any(e.text == "[q8b-wifi] W6 Wi-Fi TX and RX active" and e.at <= probes[0] for e in events):
        raise ValueError("联网探测早于无线收发")
    for probe in probes:
        before = [r for at, r in active if at < probe - 7]
        after = [r for at, r in active if at >= probe + 1]
        if not before or not after or any(after[0][k] <= before[-1][k] for k in ("tx", "rx", "freed")):
            raise ValueError("在线报告缺少同期 Wi-Fi 收发和 TX 回收增量")
    print(f"[MT7925 WPA2] ch={last['ch']} tx={last['tx']} rx={last['rx']} freed={last['freed']} "
          f"dhcp=1 ipv4=1 dns=1 http=200 content=1 probes={len(probes)}")


def verify(tag, goal, *, require_host=False):
    timeline._check_tag(tag)
    if goal not in GOALS:
        raise ValueError("无线验收目标无效")
    directory = timeline.CAPTURES / tag
    try:
        timer, samples, events, trial = _capture(directory, tag, manager=goal == "manager")
        if goal == "manager" and not trial.get("radio_wlan"):
            raise ValueError("manager 需要本轮启用原生 Wi-Fi 接口 WLAN_PROBE=1")
        host = host_receipt(directory, tag)
        print(f"[MT7925 radio] {tag} SHLOG001 slots={len(samples)} BLE host={host}")
        if goal != "manager" or require_host:
            try:
                if trial.get("radio_h4_relay"):
                    notes, exit_at, status = _relay_helper(events, timer)
                else:
                    notes, exit_at, status = _helper(events, timer, preload=trial.get("radio_preload", False))
                exclusive = trial.get("radio_wmt_only") or trial.get("radio_bt_transport") == "h4"
                if bool(exclusive) != (goal in ("system", "system-online")):
                    raise ValueError("系统接管和独立蓝牙探测需要匹配的启动模式")
                if goal in ("system", "system-online"):
                    _system_bluetooth(notes, samples, trial, status, events, timer, exit_at)
                    peer = False
                else:
                    peer = _bluetooth(notes, samples, status)
            except ValueError as error:
                raise ValueError(f"BLE board=invalid  {error}") from error
        active = _wifi(samples, events)
        last = active[-1][1]
        stop = _stop(directory, tag, last, required=trial.get("radio_stop_report") or trial.get("radio_hardware"))
        print(f"[MT7925 Wi-Fi] scans={last['scans']} bss={last['bss']} beacon={last['beacon']} "
              f"events={last['events']} joins={last['joins']} stop={stop}")
        if require_host or goal in ("peer", "full"):
            if not peer:
                raise ValueError("缺少板端 BLE 受控往返")
            if host == "invalid" or (require_host and host != "valid"):
                raise ValueError("缺少有效的同轮宿主 ble-peer.log")
        if goal == "manager":
            _manager(events, active)
            return
        _corewlan(notes, trial.get("radio_wlan"), goal == "corewlan")
        probes = _network(notes)
        if probes or goal in ("online", "full", "system-online"):
            _online(events, active, probes, exit_at)
    except OSError as error:
        raise ValueError("无法读取本轮无线采集文件") from error
    except (KeyError, TypeError, IndexError, UnicodeError, struct.error, OverflowError) as error:
        raise ValueError("本轮无线采集格式或必需字段异常") from error
