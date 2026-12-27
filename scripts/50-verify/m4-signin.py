#!/usr/bin/env python3
"""离线核验同一台 Q8B 的首次设置和下一次持久卷登录。仅使用脱敏采集。"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import subprocess
import sys
import tempfile
from uuid import UUID


ROOT = Path(__file__).resolve().parents[2]
CAPTURES = ROOT / "out/hardware-captures"
VERIFY = Path(__file__).with_name("m3b-logs.py")
COMPONENTS = ("kernel_sha256", "loader_sha256", "addon_sha256", "base_sha256", "trustcache", "vroot")
sys.path.insert(0, str(ROOT / "scripts/lib"))
import m4_graphics as graphics  # noqa: E402
import m4_login as login  # noqa: E402
import m4_timeline as timeline  # noqa: E402
from m4_loginlog import report_loginlog  # noqa: E402
from m4_signin import persistent_login  # noqa: E402


def unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("清单字段重复")
    return fields


def manifest(tag):
    if not re.fullmatch(r"m3b-[0-9a-f]{8}", tag):
        raise ValueError("需要 m3b- 加 8 位小写十六进制数的采集标签")
    directory = CAPTURES / tag
    if directory.is_symlink() or (directory / "trial.json").is_symlink():
        raise ValueError("采集目录或清单为软链接")
    trial = json.loads((directory / "trial.json").read_text(), object_pairs_hook=unique_fields)
    if not isinstance(trial, dict) or trial.get("tag") != tag:
        raise ValueError(f"{tag} 清单与采集标签不符")
    if not persistent_login(trial):
        raise ValueError(f"{tag} 缺少 signin 持久卷或登录观察配置")
    keys = {word.partition("=")[0] for word in trial["boot_args"].split()}
    if any(re.fullmatch(r"auto[-_]?login(?:user)?", key, re.I) for key in keys | trial.keys()):
        raise ValueError(f"{tag} 混入自动登录配置")
    for key in ("store_before", "store_after", "seed_identity", *COMPONENTS):
        if not re.fullmatch("[0-9a-f]{64}", trial[key]) or trial[key] == "0" * 64:
            raise ValueError(f"{tag} 缺少完整的 {key}")
    for key in ("boot_id", "boot_id_after", "data_uuid"):
        value = trial[key]
        try:
            identifier = UUID(value)
        except (AttributeError, TypeError, ValueError):
            raise ValueError(f"{tag} 的 {key} 无效") from None
        if str(identifier) != value.lower() or not identifier.int:
            raise ValueError(f"{tag} 的 {key} 无效")
        trial[key] = str(identifier)
    if type(trial["store_generation"]) is not int or trial["store_generation"] <= 0:
        raise ValueError(f"{tag} Data 代次无效")
    boot = trial["boot_before"]
    if (not isinstance(boot, str) or boot != trial["boot_after"]
            or len(re.findall(r"^BootCurrent: [0-9A-Fa-f]{4}$", boot, re.M)) != 1
            or len(re.findall(r"^BootOrder: [0-9A-Fa-f]{4}(?:,[0-9A-Fa-f]{4})*$", boot, re.M)) != 1):
        raise ValueError(f"{tag} 缺少一致的引导顺序")
    return trial


def check_pair(first, second):
    # boot_id 是发布前的 Ubuntu 启动 UUID，SHLOG001 的同名字段是独立的计数器。
    if (first["boot_id_after"] != second["boot_id"]
            or len({first["boot_id"], second["boot_id"], second["boot_id_after"]}) != 3
            or first["boot_after"] != second["boot_before"]):
        raise ValueError("两次采集的 Ubuntu 启动标识或引导顺序无法连续衔接")
    times = [trial.get(key) for trial in (first, second) for key in ("host_utc_before", "host_utc_after")]
    if any(value is not None for value in times):
        if not all(type(value) is int and value > 0 for value in times) or times != sorted(times):
            raise ValueError("主机记录的两轮采集时间不完整或顺序冲突")
    for key in ("seed_identity", "data_uuid", "store_generation", *COMPONENTS):
        if first[key] != second[key]:
            raise ValueError(f"两次持久 Data 的 {key} 不一致")
    variable = {"autoreset", "build-tag", "q8b-shot"}
    fixed = [tuple(word for word in entry["boot_args"].split() if word.partition("=")[0] not in variable)
             for entry in (first, second)]
    if fixed[0] != fixed[1]:
        raise ValueError("两次采集的静态启动参数不同")
    if (first["store_after"] != second["store_before"]
            or len({first["store_before"], first["store_after"], second["store_after"]}) != 3):
        raise ValueError("完整 Data 摘要未连续衔接，或未观察到两次独立的持久化变更")


def verify_desktop(tag):
    # m3b-logs 会导出 display.png。只把六个输入文件映射到私有目录，保持原采集只读。
    with tempfile.TemporaryDirectory(prefix="q8b-signin-") as scratch:
        directory = Path(scratch).resolve()
        for name in ("trial.json", "XNU_PREBOOT.LOG", "early.bin", "logwin.bin", "store.bin", "display.bin"):
            source = CAPTURES / tag / name
            if source.is_symlink() or not source.is_file():
                raise ValueError(f"{tag} 缺少独立的 {name}")
            (directory / name).symlink_to(os.path.relpath(source, directory))
        result = subprocess.run(
            [sys.executable, "-B", str(VERIFY), scratch, "--graphics", "desktop", "--tag", tag],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, check=False,
        )
    if result.returncode:
        raise ValueError(f"{tag} 未通过 m3b-logs.py --graphics desktop 的启动、存储或桌面检查")


def check_account(messages, expected):
    # 保留内核 wait status 的低字节，避免将异常退出当成正常退出码。
    events = list(re.finditer(rb"(exec|exit): pid ([0-9]+) q8b-account\b", messages))
    if (len(events) != 2 or events[0][1] != b"exec" or events[1][1] != b"exit"
            or not 1 < int(events[0][2]) <= 99999 or events[0][2] != events[1][2]
            or not messages.startswith(b"\n", events[0].end())):
        raise ValueError("缺少唯一且同 PID 的 q8b-account 启动和退出记录")
    end = login._EVENT_END.match(messages, events[1].end())
    if not end or not end[1] or int(end[1], 0) != expected << 8:
        raise ValueError(f"需要 q8b-account 正常退出且退出码为 {expected}")


def confirmed_authorization(messages, starts, waits, desktop):
    # 仅延伸 authorizationhos 的启动窗口。登录页及另外两个辅助进程仍须在末次等待时成立。
    launches = login._direct_launches(messages, starts, (waits[0], desktop))
    if not launches or any(launches[name][0] > waits[-1].micros for name in ("SecurityAgent", "UserSelector")):
        return False
    times = launches["authorizationhos"]
    if len(times) != 1:
        return False
    # 第 35 轮汇总为空，授权进程已在末次等待前启动。晚于等待的启动必须有明确成功记录。
    successes = re.findall(rb"\[Q8B\] loginlog pid=(\d+) kind=20 code=(\d+) n=(\d+) first=(\d+) last=(\d+)\n", messages)
    if not successes:
        return times[0] <= waits[-1].micros
    # 两条路径的成功记录都须属于同一 loginwindow，且整秒落在授权启动和首次桌面观测之间。
    if len(successes) != 1:
        return False
    if not re.search(rb"\[Q8B\] loginlog status=0 [^\n]+ login=[1-9]\d*\n", messages):
        return False
    pid, code, count, first, last = successes[0]
    if pid.decode() != desktop.pair[1] or code != b"0" or count != b"1" or first != last:
        return False
    second = int(first)
    return times[0] <= second * 1_000_000 and (second + 1) * 1_000_000 <= desktop.micros


def check_direct(slots, messages):
    # m4_login 的授权等待栈仅适用于已核对的系统版本。
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages)
    if set(builds) != {b"26C5035r"}:
        raise ValueError("续启缺少可识别的 26C5035r 登录栈版本")
    if re.search(rb"(?:exec|exit): pid \d+ (?:Setup Assistant|Language Chooser)\b", messages):
        raise ValueError("续启仍有初始设置进程记录")
    starts = {}
    waits = []
    previous = None
    desktop = None
    for seconds, ui, _, slot in slots:
        ws, window, setup, chooser, finder, dock = graphics._session_pids(ui)
        if setup != "0" or chooser != "0" or ui.get("setupstatus") != "0" or login._SETUP_TRACE.search(slot):
            raise ValueError("续启检测到初始设置或缺少设置状态")
        if graphics._ORDERLY_REBOOT.search(slot):
            continue
        for name, pid in (("WindowServer", ws), ("loginwindow", window)):
            if name in starts and starts[name][0] != pid:
                raise ValueError("续启登录窗口与桌面属于不同会话")
        if desktop:
            continue
        sample = login._sample(seconds, ui, slot, previous)
        if (not sample or slot.count("[timebase]") != 1 or sample.ws_status not in (None, "0")
                or sample.login_status not in (None, "0")):
            raise ValueError("续启直接登录时钟中断或会话进程异常退出")
        if finder != "0" or dock != "0":
            desktop = sample
            continue
        lower = previous.micros if previous else 0
        for name, pid in (("WindowServer", ws), ("loginwindow", window)):
            if pid != "0":
                starts.setdefault(name, (pid, lower, sample.micros))
        if sample.authd and "0" not in sample.pair:
            waits.append(sample)
        previous = sample
    # 授权等待和辅助进程只能证明到达登录页。是否手动输入密码由观察者确认。
    if (not desktop or len(waits) < 2 or len({sample.authd for sample in waits}) != 1
            or not confirmed_authorization(messages, starts, waits, desktop)):
        raise ValueError("缺少同一会话从授权页等待到桌面的直接登录证据")


def check_storage(slots, identity):
    online = False
    for _, ui, _, slot in slots:
        rows = re.findall(r"^D st=.+$", slot, re.M)
        if len(rows) != 1:
            raise ValueError("持久卷采样缺失或重复")
        row = rows[0]
        if row.startswith("D st=2 hdr=0 gpt=0/0 ") and " er=0 pages=2621440" in row:
            if re.search(r"^\[q8b-(?:ram(?:-io)?|seed)\]", slot, re.M):
                raise ValueError("持久卷续启后出现 RAM 观测")
            online = True
            continue
        # The disk can be probed from its seed during early device matching.
        # It cannot accept writes before the existing UFS overlay attaches.
        lines = [line for line in slot.splitlines() if line.startswith(("[q8b-ram", "[q8b-seed]"))]
        if (online or any(pid != "0" for pid in graphics._session_pids(ui))
                or row != "D st=0 hdr=9 gpt=ff/ff lba=0 pres=0 ld=0 wr=0 cm=0 er=0 pages=0"
                or len(lines) != 3 or not re.fullmatch(r"\[q8b-ram\] bytes=\d+ wr=0 fail=0", lines[0])
                or lines[1] != f"[q8b-seed] identity={identity}"
                or lines[2] != "[q8b-ram-io] sync=0 invalid=0 offline=0"):
            raise ValueError("持久卷接管前出现写入、种子不符或采样状态异常")
    if not online:
        raise ValueError("缺少持久卷接管记录")


def slot_clock(slot):
    clocks = login._CLOCK.findall(slot)
    if (len(clocks) != 1 or slot.count("[timebase]") != 1
            or slot.count(" absolute=") != 1 or slot.count(" second=") != 1):
        raise ValueError("登录汇总缺少唯一的系统时钟")
    return tuple(map(int, clocks[0]))


def check_apfs(messages, slots):
    if not slots:
        raise ValueError("缺少 APFS 状态快照")
    absolute, frequency = slot_clock(slots[-1][3])
    errors = timeline.volume_errors(messages, absolute / frequency)
    if timeline.has_volume_error(errors) or any(
            ui.get(field, "0") != "0" for _, ui, _, _ in slots for field in ("createerr", "geterr")):
        raise ValueError("APFS 卷记录创建或读取失败")


def check_session(blob, header, messages, tag, first, *, identity, autoreset=None):
    if (header["magic"] != b"SHLOG001" or header["tag"].split(b"\0", 1)[0] != tag.encode()
            or not header["boot_id"] or header["write_errors"]
            or not 0 < header["slots_written"] <= header["slot_count"]
            or header.get("msg_mode") != 1 or header.get("msg_resyncs") != 0
            or not 0 < len(messages) == header["msg_bytes"] == header["msg_head"]):
        raise ValueError("本轮 SHLOG001、快照或消息起点不完整")
    check_account(messages, 0 if first else 18)
    summary = report_loginlog(messages.decode(errors="replace"))
    uptime = re.search(rb"\[Q8B\] loginlog status=0 up=(\d+) ", messages)
    if not summary.startswith("系统运行时间=") or not uptime:
        raise ValueError("本轮缺少有效且完整的登录汇总")
    # 汇总按整秒和 PID 聚合。无法将错误排除在验收会话之外时，保留未证实状态。
    # 3、6、8、20 分别为密码更改成功、开始 PAM、进入账户检查及会话标志更新成功。
    kinds = re.findall(rb"\[Q8B\] loginlog pid=\d+ kind=(\d+) ", messages)
    if any(int(kind) not in (3, 6, 8, 20) for kind in kinds):
        raise ValueError("登录汇总包含无法排除的失败事件")
    slots = list(graphics._slots(blob, header, tag))
    check_apfs(messages, slots)
    check_storage(slots, identity)
    if not first:
        check_direct(slots, messages)
    check_desktop_transition(slots, first, int(uptime[1]), autoreset=autoreset)


def check_desktop_transition(slots, first, uptime, *, autoreset=None):
    setup_seen = False
    previous = None
    desktop_start = None
    last = 0
    for seconds, ui, _, slot in slots:
        # verify_desktop 已核实有序关机。与图形验收使用相同的末段会话边界。
        if graphics._ORDERLY_REBOOT.search(slot):
            continue
        session = graphics._session_pids(ui)
        ws, window, setup, chooser, finder, dock = session
        if finder == dock == "0":
            setup_seen = setup_seen or setup != "0"
        elif first and not setup_seen:
            raise ValueError("首次桌面之前缺少设置助理快照")
        # BootLog 的 t 从写入器启动时起算。保留原始 tick，避免整秒边界丢失精度。
        absolute, frequency = slot_clock(slot)
        if previous is None:
            origin = absolute
            rate = frequency
        if absolute <= last or frequency != rate or abs(absolute - origin - seconds * rate) >= rate:
            raise ValueError("登录汇总与快照的系统时钟不一致")
        if session != previous:
            complete = "0" not in (ws, window, finder, dock) and setup == chooser == "0"
            desktop_start = absolute if complete else None
        previous, last = session, absolute
    # q8b_loginlog.m 在 autoreset - 50 秒后开始枚举，up 是枚举结束时刻。
    # 双轮入口使用清单给出的最早查询时刻，避免把枚举期间才出现的桌面算入覆盖范围。
    cutoff = autoreset - 50 if autoreset is not None else uptime
    if desktop_start is None or not desktop_start <= cutoff * rate <= uptime * rate <= last:
        raise ValueError("登录汇总未覆盖末段连续桌面首槽或超出本轮采样范围")


def home_identity(trial, header):
    # Match the actual APFS home across boots without exporting its name.
    path = CAPTURES / trial["tag"] / "volume-state.json"
    if path.is_symlink() or not path.is_file():
        raise ValueError(f"{trial['tag']} 缺少本轮只读卷回读")
    state = json.loads(path.read_text(), object_pairs_hook=unique_fields)
    if (not isinstance(state, dict) or state.get("header_sha256") != hashlib.sha256(header).hexdigest()
            or any(state.get(key) != trial[key] for key in ("tag", "boot_id_after", "store_after", "store_generation"))):
        raise ValueError("卷回读与对应的启动采集不匹配")
    home = state.get("first_home")
    if (state.get("setup_done") is not True or not isinstance(home, dict) or home.get("uid") != 501
            or type(home.get("file_id")) is not int or home["file_id"] <= 0):
        raise ValueError("缺少初装完成标记或正常的首用户主目录")
    return home["file_id"]


def check_volumes(first, second):
    """返回已配对的两轮清单，分别保留各自的观察窗口。"""
    if first == second:
        raise ValueError("需要两份不同标签的独立采集")
    initial, resumed = manifest(first), manifest(second)
    check_pair(initial, resumed)
    # The direct overlay only adds committed pages and keeps the same header.
    stores = [(CAPTURES / tag / "store.bin").read_bytes() for tag in (first, second)]
    if (any(len(store) != 81 * graphics.BLOCK for store in stores)
            or stores[0][:64] != stores[1][:64]
            or int.from_bytes(stores[0][graphics.BLOCK:], "little") &
               ~int.from_bytes(stores[1][graphics.BLOCK:], "little")):
        raise ValueError("两轮 SHNGDATA 卷头发生变化或已提交页丢失")
    if home_identity(initial, stores[0]) != home_identity(resumed, stores[1]):
        raise ValueError("续启后的主目录文件标识发生变化")
    return initial, resumed


def verify(first, second):
    trials = check_volumes(first, second)
    reader = runpy.run_path(str(ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
    boot_ids = set()
    for trial in trials:
        tag, autoreset = timeline._metadata(trial)
        verify_desktop(tag)
        blob = (CAPTURES / tag / "logwin.bin").read_bytes()
        if len(blob) != reader["LOG_BLOCKS"] * graphics.BLOCK:
            raise ValueError(f"{tag} 日志窗口长度异常")
        header = reader["header"](blob)
        if header["boot_id"] in boot_ids:
            raise ValueError("两份 SHLOG001 复用了相同的启动标识")
        boot_ids.add(header["boot_id"])
        check_session(blob, header, reader["messages"](blob, header), tag, tag == first,
                      identity=trial["seed_identity"], autoreset=autoreset)


def main(argv=None):
    parser = argparse.ArgumentParser(
        description=__doc__, allow_abbrev=False,
        epilog="只有两轮机器核验通过且观察者逐轮确认才返回 0。证据不足或相互矛盾时返回 1。",
    )
    parser.add_argument("--first", required=True, metavar="TAG", help="空白卷首次设置采集")
    parser.add_argument("--second", required=True, metavar="TAG", help="同设备紧接着的持久卷续启采集")
    parser.add_argument("--observed-setup", metavar="TAG", help="观察者确认该轮从空白卷设置助理新建账户并操作 Finder")
    parser.add_argument("--observed-login", metavar="TAG", help="观察者确认同机冷启动后直接手动输入同一账户的本地密码并操作 Finder")
    args = parser.parse_args(argv)
    try:
        verify(args.first, args.second)
    except (OSError, KeyError, TypeError, AttributeError, ValueError) as exc:
        detail = str(exc) if type(exc) is ValueError else "采集文件缺失、不可读或字段格式错误"
        print(f"[M4 signin] 未证实。{detail}")
        return 1
    print(f"[M4 signin] {args.first} 设置助理，账户从无到有（退出码 0），桌面采集通过。")
    print(f"[M4 signin] {args.second} 沿用上一轮 Data，首查已有管理员（退出码 18），授权页与桌面采集通过。")
    if (args.observed_setup, args.observed_login) != (args.first, args.second):
        print("[M4 signin] 未证实。需要观察者按标签确认首次建账、同机冷启动手动密码登录和两轮 Finder 交互。")
        return 1
    print("[M4 signin] PASS。空白卷建账、同机冷启动手动密码登录和两轮 Finder 交互依据观察者确认。")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
