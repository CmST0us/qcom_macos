"""从同轮 M6 RAM 启动、TC9563 计数和有线助手回执验证一个板载端口。"""
from decimal import Decimal, ROUND_DOWN
from itertools import pairwise
import re
import struct
from typing import NamedTuple

import boot_observation_timeline as timeline
import mt7925_radio_verify as radio


_REPORT = "port stage iface link dhcp ipv4 bound dns http content tx rx timeout online probes errors"
# 与 board/runtime/qcom_macos_radio_net.c 的 note_lan 一致，顺序为 iface、link、ipv4、dhcp、dns。
_STAGES = {
    "interface": (0, 0, 0, 0, 0),
    "link": (1, 0, 0, 0, 0),
    "ipv4": (1, 1, 0, 0, 0),
    "dhcp": (1, 1, 1, 0, 0),
    "resolver": (1, 1, 1, 1, 0),
    "path_changed": (1, 1, 1, 1, 0),
    "dns": (1, 1, 1, 1, 0),
    "http": (1, 1, 1, 1, 1),
    "content": (1, 1, 1, 1, 1),
    "online": (1, 1, 1, 1, 1),
}
_MAC_PERIOD = 5
_PROBE_SECONDS = 3 * 2 + 5  # 最多三个 DNS 服务器，每个 2 秒，HTTP 5 秒。
_LAN_RECHECK = 60 - _PROBE_SECONDS  # qcom_macos_radio_net.c 为另一端口预留一次完整事务。
_FRESH = 60 + 1 + _PROBE_SECONDS
# board/package/RadxaQ8BLan.cpp 的物理计数是 uint64_t，助手的 probes 和 errors 是 uint32_t。
_COUNTER = r"(0|[1-9][0-9]{0,19})"
_STATS = re.compile(rf"speed=(0|10|100|1000|2500) tx={_COUNTER} rx={_COUNTER} drop={_COUNTER}")


class _Sample(NamedTuple):
    at: Decimal
    speed: int
    tx: int
    rx: int
    drop: int


def _seconds(at):
    # 还原 SHLOG001 的十进制微秒，避免浮点相减把恰好 10 秒或 72 秒判成超时。
    return Decimal(str(at))


def _next_probe(at):
    # 助手用 now_ms() 截去不足一毫秒的部分后计算下一次探测期限。
    return at.quantize(Decimal("0.001"), rounding=ROUND_DOWN) + _LAN_RECHECK


def _stop(directory, tag, port):
    raw = radio._sidecar(directory / "lan-stop.log", 128)
    allowed = {
        f"Q8B {tag} [q8b-lan] stop=1 ready={mask} idle={mask} master=0\n".encode("ascii"): mask
        for mask in (1 << port, 3)
    }
    if raw not in allowed:
        raise ValueError("lan-stop.log 缺失或未确认本轮所选端口排空并关闭总线主控")
    return allowed[raw]


def _carrier(events, port, end):
    bridge = False
    ready = False
    observed = 0
    previous = None
    active = []
    for at, text in events:
        if text.startswith("[q8b-lan] bridge="):
            if bridge or text != "[q8b-lan] bridge=1 ports=2":
                raise ValueError("TC9563 双口桥初始化重复或失败")
            bridge = True
            continue
        if not text.startswith("[q8b-lan] mac="):
            continue
        mac, _, body = text.removeprefix("[q8b-lan] mac=").partition(" ")
        if mac not in ("0", "1"):
            raise ValueError("TC9563 MAC 端口号无效")
        # 只有已发布的 MAC 才会注册或上报计数。两口共用停机回执。
        if body == "ready=1" or body.startswith("speed="):
            observed |= 1 << int(mac)
        if int(mac) != port:
            continue
        if body == "ready=1":
            if not bridge or ready:
                raise ValueError("TC9563 MAC 注册重复或早于桥初始化")
            ready = True
            continue
        if not ready:
            raise ValueError("TC9563 计数缺少本端口 MAC 注册")
        match = _STATS.fullmatch(body)
        if not match:
            raise ValueError("TC9563 链路速率或物理计数格式无效")
        sample = _Sample(_seconds(at), *map(int, match.groups()))
        if max(sample.tx, sample.rx, sample.drop) >= 2**64:
            raise ValueError("TC9563 物理计数溢出")
        if previous and (sample.at <= previous.at or sample.tx < previous.tx
                         or sample.rx < previous.rx or sample.drop < previous.drop):
            raise ValueError("TC9563 时钟重复或物理计数回退")
        previous = sample
        # RadxaQ8BLanMac::setLink 在非零速率间切换也会停用并重建 DMA 环。
        if not sample.speed or (active and (sample.speed != active[-1].speed
                                            or sample.at - active[-1].at > 2 * _MAC_PERIOD)):
            active.clear()
        if sample.speed:
            active.append(sample)
    if not active or _seconds(end) - active[-1].at > 2 * _MAC_PERIOD:
        raise ValueError("缺少近期的 TC9563 注册、载波或物理计数")
    return active, observed


def _check_report(row):
    stage = row["stage"]
    flags = tuple(row[key] for key in ("iface", "link", "ipv4", "dhcp", "dns"))
    if (flags != _STAGES.get(stage) or row["bound"] not in (0, 1)
            or (stage != "dns" and row["bound"] != row["dns"])):
        raise ValueError("有线阶段与接口、载波、IPv4、DHCP、绑定或 DNS 标志矛盾")
    if stage == "online":
        # 固定探测请求和完整的 HTTP 200 Success 响应，收发字节数按单次事务计算。
        if (row["online"] != 1 or row["timeout"] or row["http"] != 200 or row["content"] != 1
                or row["tx"] != 106 or not 85 <= row["rx"] <= 8192):
            raise ValueError("有线 HTTP 在线探测缺少完整的成功响应")
    elif (any(row[k] for k in ("online", "http", "content", "tx", "rx"))
          or row["timeout"] not in (0, 1) or (row["timeout"] and stage not in ("dns", "http"))):
        raise ValueError("有线离线阶段与超时或收发证据矛盾")


def _probes(notes, port, exit_at, since):
    successes = []
    probes = errors = 0
    since = _seconds(since)
    exit_at = _seconds(exit_at)
    for at, text in notes:
        # _helper 和 _relay_helper 已消费观察进程的唯一启动标记。
        if text.startswith(("[q8b-bt] helper=", "[q8b-net] lan_thread=")):
            raise ValueError("有线助手重复启动或线程创建失败")
        if not text.startswith("[q8b-lan] "):
            continue
        row = radio._fields(text.removeprefix("[q8b-lan] "), _REPORT)
        if row["port"] not in (0, 1):
            raise ValueError("有线助手端口号无效")
        if row["port"] != port:
            continue
        _check_report(row)
        at = _seconds(at)
        # 上一条同端口报告为 online 时，轮询可在探测前报告换路。
        # 探测后复查发现换路、断链或租约失效时，仍计一次探测失败。
        delta = row["probes"] - probes
        requires_probe = row["stage"] in ("dns", "http", "content", "online") or (
            row["stage"] == "path_changed" and not successes)
        if (delta not in (0, 1) or (requires_probe and delta != 1)
                or row["errors"] != errors + delta - row["online"]):
            raise ValueError("有线探测次数或失败计数与报告序列不符")
        probes, errors = row["probes"], row["errors"]
        if row["online"]:
            successes.append(at)
        else:
            successes.clear()
            since = at
    if (len(successes) < 2 or exit_at - successes[-1] > _FRESH
            or not 1 <= successes[-1] - successes[-2] <= _FRESH):
        raise ValueError("所选有线端口缺少同一助手近期连续两次成功的绑定探测")
    first, second = successes[-2:]
    if len(successes) > 2:
        since = _next_probe(successes[-3])
    return [(since, first), (_next_probe(first), second)], probes, errors


def _traffic(active, successes):
    # 物理计数与探测完成异步。每次探测分别要求前后样本，两个区间只可共用边界。
    start = 0
    for since, probe in successes:
        if probe < since:
            raise ValueError("有线成功报告早于本口下一次探测期限")
        earliest = max(start, probe - _PROBE_SECONDS - _MAC_PERIOD)
        # 取与本次探测可能时段相交的首个采样区间，排除在启动、换路或重试前已完成的增量。
        begin = max(since, probe - _PROBE_SECONDS)
        before = next((a for a, b in pairwise(active) if earliest <= a.at < probe and b.at > begin), None)
        after = next((s for s in active if s.at > probe), None)
        if not before or not after or after.tx <= before.tx or after.rx <= before.rx:
            raise ValueError("有线探测缺少同期同端口的载波和物理 TX/RX 增量")
        start = after.at


def verify(tag, port=1):
    timeline._check_tag(tag)
    if type(port) is not int or port not in (0, 1):
        raise ValueError("TC9563 端口必须是 0 或 1")
    directory = timeline.CAPTURES / tag
    try:
        timer, samples, events, trial = radio._capture(directory, tag)
        selectors = [word for word in trial["boot_args"].split() if word.partition("=")[0] == "q8b-lan"]
        if trial.get("radio_lan") is not True or selectors != ["q8b-lan=1"]:
            raise ValueError("本轮需要 radio_lan=true 和唯一的 q8b-lan=1")
        if trial.get("radio_h4_relay"):
            notes, exit_at, _ = radio._relay_helper(events, timer)
        else:
            notes, exit_at, _ = radio._helper(events, timer, preload=trial.get("radio_preload", False))
        active, observed = _carrier(events, port, samples[-1].at)
        started = next(e.at for e in events if e.text.startswith("[q8b-helper] ")
                       and e.text.endswith(" [q8b-bt] helper=1"))
        successes, probes, errors = _probes(notes, port, exit_at, started)
        _traffic(active, successes)
        stopped = _stop(directory, tag, port)
        if stopped & observed != observed:
            raise ValueError("lan-stop.log 未覆盖本轮所有已注册的 TC9563 端口")
    except OSError as error:
        raise ValueError("无法读取本轮有线采集文件") from error
    except (KeyError, TypeError, IndexError, UnicodeError, struct.error, OverflowError) as error:
        raise ValueError("本轮有线采集格式或必需字段异常") from error
    last = active[-1]
    print(f"[TC9563 LAN] TC9563 port={port} speed={last.speed} tx={last.tx} rx={last.rx} drop={last.drop} "
          f"dhcp=1 ipv4=1 bound=1 dns=1 http=200 content=1 probes={probes} errors={errors} stop=valid")
