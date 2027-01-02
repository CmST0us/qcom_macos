"""从一轮已提交的 SHLOG001 采样提取 M4 观测时间，所有事件均用系统启动秒。"""
import json
from pathlib import Path
import re
import runpy

import display_log_decoder as graphics
import login_diagnostics as login
import login_event_summary as loginlog


ROOT = Path(__file__).resolve().parents[2]
CAPTURES = ROOT / "out/hardware-captures"
READER = ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"
_USER_LIMIT = 31246080
_MESSAGE_TAG = re.compile(rb"(?<![\w-])build-tag=([^\s\x00]*)")
# The kernel can concatenate an event directly after another message.
# Match the fixed diagnostic first, then check its errno and terminator.
_CREATE = re.compile(rb"apfs_keybag_create:\d+: failed to add apfs unlock records"
                     rb"(?: range in nx keybag, err = (-?\d+))?")
_GET = re.compile(rb"apfs_keybag_get:\d+: failed to get apfs volume keybag(?:, err = (-?\d+))?")
_EVENT = re.compile(rb"\[Q8B\] apfs-event id=([1-9]\d?) step=(get|create) error=([1-9]\d{0,2}) "
                    rb"pid=(\d{1,5}) at_us=([1-9]\d{0,15})\n")
_SCOPE = re.compile(rb"\[Q8B\] apfs-scope id=([1-9]\d?) via=(data|root|mount|volume|container|service) "
                    rb"bsd=(-|disk\d{1,4}(?:s\d{1,4})?)(?: registry=(\d{1,20})"
                    rb"(?: returned_us=([1-9]\d{0,15}) ok=([01]))?)?\n")
_CONTAINERS = re.compile(rb"\[Q8B\] apfs-containers data=([1-9]\d{0,19}) system=([1-9]\d{0,19})\n")
_DROPPED = re.compile(rb"\[Q8B\] apfs-dropped count=([1-9]\d{0,9})\n")
_SERVICES = re.compile(rb"\[Q8B\] storage-services at_us=([1-9]\d{0,15}) events=(\d{1,2}) "
                       rb"container=(-1|0|1) volume=(-1|0|1) bsd=(-1|0|1) "
                       rb"acm=(-1|0|1) aks=(-1|0|1) fde=(-1|0|1) sep=(-1|0|1)\n")
_ACCOUNT = re.compile(rb"(exec|exit): pid ([0-9]+) QcomMacosUser\b")
_FILECACHE = re.compile(rb"\[ *\d+\.\d+\]: filecache_entry_invalidate: invalidating 0x[0-9a-f]{16}")
# XNU sometimes appends the next event directly to the last TCP statistic.
# Match the complete record, including the exact end of its hex flow ID.
_TCP_SUMMARY = re.compile(
    rb"so_gencnt: \d+ t_state: [A-Z_]+ process: [\w.-]+:\d+ SYN in/out: \d+/\d+ "
    rb"bytes in/out: \d+/\d+ pkts in/out: \d+/\d+ rtt: \d+\.\d+ ms rttvar: \d+\.\d+ ms "
    rb"base_rtt: \d+ ms error: \d+ so_error: \d+ svc/tc: \d+ flow: 0x[0-9a-f]{8}")
_SANDBOX = re.compile(
    rb"\[ *\d+\.\d+\]: Sandbox: [\w.-]+\(\d+\) deny\(\d+\) "
    rb"(?:file-read-metadata /private/var/root/Library|file-write-create /[^/\s]+/[^/\s]+/Library/Caches)")
_GOP = re.compile(rb"\[Q8B\] GOP frame=([0-9]+) export=1 adler32=([0-9a-f]{8})\n")


def _unique_fields(pairs):
    fields = dict(pairs)
    if len(fields) != len(pairs):
        raise ValueError("清单字段重复")
    return fields


def read_manifest(path):
    try:
        manifest = json.loads(path.read_bytes(), object_pairs_hook=_unique_fields)
    except (ValueError, RecursionError):
        raise ValueError(f"{path.name} 格式无效") from None
    if not isinstance(manifest, dict) or "tag" not in manifest:
        raise ValueError(f"{path.name} 缺少采集标签")
    return manifest


def _check_tag(tag):
    if not isinstance(tag, str) or not re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", tag):
        raise ValueError("采集标签需要 q8b- 加 8 位小写十六进制数")


def _metadata(trial):
    if not isinstance(trial, dict) or not isinstance(trial.get("boot_args"), str):
        raise ValueError("试验清单或启动参数缺失")
    tag = trial.get("tag")
    _check_tag(tag)
    if any(type(trial.get(key, False)) is not bool for key in ("account_check", "login_log")):
        raise ValueError("试验观察标志无效")
    words = trial["boot_args"].split()
    timers = [word for word in words if word.startswith("autoreset=")]
    if ([word for word in words if word.startswith("build-tag=")] != ["build-tag=" + tag]
            or len(timers) != 1 or not re.fullmatch(r"autoreset=[1-9][0-9]{0,9}", timers[0])):
        raise ValueError("试验启动标签或定时参数无效")
    return tag, int(timers[0].split("=")[1])


def _decode(tag, blob):
    try:
        reader = runpy.run_path(str(READER))
    except OSError:
        raise ValueError("SHLOG001 读取器不可用") from None
    if not isinstance(blob, bytes) or len(blob) != reader["LOG_BLOCKS"] * reader["BLOCK"]:
        raise ValueError("需要完整的 SHLOG001 日志窗口")
    header = reader["header"](blob)
    layout = sum(reader[key].size for key in ("HEADER", "EXPORT", "EXPORT3", "DIAG4", "MSG5"))
    if (header["magic"] != b"SHLOG001" or header["tag"] != tag.encode().ljust(32, b"\0")
            or header["version"] != 5 or header["header_bytes"] not in (layout, (layout + 7) & ~7)
            or not header["boot_id"] or header["state"] != 2
            or header["write_errors"] or header["gpt_open"] or header["gpt_last"]):
        raise ValueError("SHLOG001 标签、版本或写入状态不符")
    # 起点已被覆盖时，留下的第一次观测无法代表本轮首次。
    msg_end = header["msg_first"] + header["msg_blocks"]
    slot_end = header["slot_first"] + header["slot_blocks"] * header["slot_count"]
    if (header["first_lba"] != _USER_LIMIT - reader["LOG_BLOCKS"]
            or header["window_blocks"] != reader["LOG_BLOCKS"]
            or not 0 < header["msg_first"] < msg_end <= header["slot_first"] < slot_end < header["window_blocks"]
            or not 0 < header["rounds"] == header["slots_written"] <= header["slot_count"]
            or header["msg_mode"] != 1 or header["msg_resyncs"]
            or not 0 < header["msg_head"] == header["msg_bytes"] <= header["msg_blocks"] * reader["BLOCK"]):
        raise ValueError("SHLOG001 快照或消息范围缺失、越界或已覆盖")
    messages = reader["messages"](blob, header)
    if len(messages) != header["msg_bytes"]:
        raise ValueError("SHLOG001 消息长度不符")
    if any(match[1] != tag.encode() for match in _MESSAGE_TAG.finditer(messages)):
        raise ValueError("SHLOG001 消息中的启动标签与清单不符")
    return header, messages


def _samples(tag, timer, blob, header):
    cmdline = re.compile(rf"^\[cmdline\] len=[0-9]+ autoreset=1/{timer} tail=(.*)$", re.M)
    expected = [f"build-tag={tag}", f"autoreset={timer}"]
    previous = None
    for seconds, ui, gop, slot in graphics._slots(blob, header, tag):
        echo = cmdline.search(slot)
        if slot.count("[cmdline]") != 1 or not echo:
            raise ValueError("快照启动参数回显缺失或与清单不符")
        args = [word for word in echo[1].split() if word.startswith(("build-tag=", "autoreset="))]
        slot_tags = [word for word in slot.partition("\n")[0].split() if word.startswith("tag=")]
        if args != expected or slot_tags != [f"tag={tag}"]:
            raise ValueError("快照启动标签或定时参数重复或与清单不符")
        clocks = login._CLOCK.findall(slot)
        if (len(clocks) != 1 or slot.count("[timebase]") != 1 or slot.count("#slot ") != 1
                or slot.count(" absolute=") != 1 or slot.count(" second=") != 1):
            raise ValueError("快照缺少唯一的时间基准或槽头")
        absolute, second = map(int, clocks[0])
        if not absolute or (previous is None and seconds != 0):
            raise ValueError("快照起始时间无效")
        adjacent = False
        if previous is None:
            origin = absolute
        else:
            old_seconds, old_absolute, old_second = previous
            elapsed = seconds - old_seconds
            # t 只有整秒精度，量化误差不能在相邻槽之间逐次累加。
            if (second != old_second or elapsed <= 0
                    or abs(absolute - origin - seconds * second) >= second
                    or abs(absolute - old_absolute - elapsed * second) >= second):
                raise ValueError("快照时间中断或系统时钟不一致")
            adjacent = absolute - old_absolute <= 5 * second
        previous = seconds, absolute, second
        # t 从 BootLog 写入器启动时起算。事件取自同槽的 mach_absolute_time。
        yield round(absolute / second, 6), ui, gop, adjacent
    if previous is None or previous[0] != header["uptime_s"] or previous[0] < timer:
        raise ValueError("末槽、SHLOG001 时长或定时参数不符")


def _snapshots(tag, timer, blob, header, messages, *, direct=False):
    first = dict(chooser_s=None, setup_s=None, setup_stable_s=None, four_processes_s=None,
                 gop_export_s=None, gop_frame=None)
    last_setup = None
    setup_run = 0
    generation = None
    last_copy = last_flip = 0
    published = None
    account_status = None
    for now, ui, gop, adjacent in _samples(tag, timer, blob, header):
        ws, window, setup, chooser, finder, dock = graphics._session_pids(ui)
        # qcom_macos_ui_process publishes the raw wait status independently of the
        # text stream. Once done it must stay consistent for the whole boot.
        if ui.get("acctdone") == "1":
            observed = ui.get("acctstatus")
            if not observed or account_status not in (None, observed):
                raise ValueError("账户观察器快照缺少退出状态或状态冲突")
            account_status = observed
        if chooser != "0" and first["chooser_s"] is None:
            first["chooser_s"] = now
        if not adjacent or setup != last_setup:
            setup_run = 0
        last_setup = setup
        if setup != "0":
            setup_run += 1
            if first["setup_s"] is None:
                first["setup_s"] = now
            if setup_run == 3 and first["setup_stable_s"] is None:
                first["setup_stable_s"] = now
        if "0" not in (ws, window, finder, dock) and first["four_processes_s"] is None:
            first["four_processes_s"] = now

        if not gop and generation is None:
            continue  # 驱动注册前没有 GOP 行。
        # Fallback boots are still useful for diagnosis. The driver's public
        # generation counts both paths. check_dpu separately rejects any copy.
        copies = graphics.display_generation(gop)
        flips = graphics.display_generation(gop, direct=True) if direct else 0
        previous, generation = generation, copies + flips
        shot = gop.get("shot")
        if generation > 0xffffffff or copies < last_copy or flips < last_flip:
            raise ValueError("GOP 显示帧计数回退或越界")
        last_copy, last_flip = copies, flips
        if published is None and shot == "0/0/00000000":
            continue
        if published is None:
            frame = header["export_generation"]
            graphics.check_export(header, _USER_LIMIT)
            records = _GOP.findall(messages)
            if (len(records) != 1 or messages.count(b"[Q8B] GOP frame=") != 1
                    or records[0][0] != str(frame).encode() or previous is None
                    or not previous <= frame <= generation):
                raise ValueError("GOP 导出消息、帧号或前后显示帧计数不符")
            published = f"1/{frame}/{records[0][1].decode()}"
            first.update(gop_export_s=now, gop_frame=frame)
        if shot != published:
            raise ValueError("GOP shot 与本轮导出不符")
    if published is None and (header["export_bytes"] or header["export_generation"]
                              or b"[Q8B] GOP frame=" in messages):
        raise ValueError("缺少与 GOP 导出对应的快照")
    first["last_sample_s"] = now
    return first, account_status


def _timestamp(messages, event, last_sample_s):
    start = messages.rfind(b"\n", 0, event.start()) + 1
    prefix = messages[start:event.start()]
    stamp = login._STAMP.match(prefix)
    rest = prefix[stamp.end():] if stamp else prefix
    if re.search(rb"\[ *[+-]?[0-9]+\.", rest):
        raise ValueError("内核事件的同行时间戳无效或有歧义")
    # 内核续行可能只保留完整事件。不能借用上一行或下一次事件的时刻。
    if not stamp or rest.strip():
        return None
    seconds = float(stamp[1] + b"." + stamp[2])
    if seconds > last_sample_s:
        raise ValueError("内核事件时间超出系统采样范围")
    return seconds


def _apfs_errors(messages, last_sample_s, pattern):
    count = 0
    first_s = previous_s = None
    other_errno = None
    for event in pattern.finditer(messages):
        if not event[1] or not messages.startswith((b"\n", b"\r\n"), event.end()):
            raise ValueError("APFS 卷记录错误被截断")
        seconds = _timestamp(messages, event, last_sample_s)
        if seconds is not None:
            if previous_s is not None and seconds < previous_s:
                raise ValueError("APFS 卷记录错误时间倒序")
            previous_s = seconds
        if event[1] != b"6":
            if other_errno is None and int(event[1]):
                other_errno = int(event[1])
            continue
        if count == 0:
            first_s = seconds
        count += 1
    return count, first_s, other_errno


def _storage_samples(messages, last_sample_s, events, original_positions):
    samples = []
    names = ("container", "volume", "bsd", "acm", "aks", "fde", "sep")
    for match in _SERVICES.finditer(messages):
        micros, count, *states = map(int, match.groups())
        at = micros / 1_000_000
        if (at > last_sample_s or count > len(events)
                or (count and (events[count - 1]["at_s"] > at or original_positions[count - 1] >= match.start()))
                or (samples and (at <= samples[-1]["at_s"] or count < samples[-1]["events"]))):
            raise ValueError("存储服务采样时序或事件计数无效")
        samples.append(dict(at_s=at, events=count, **dict(zip(names, states))))
    if messages.count(b"[Q8B] storage-services") != len(samples):
        raise ValueError("存储服务采样格式无效")
    return samples


def _volume_events(messages, last_sample_s):
    # The worker can emit a scope several rounds after the original message.
    # Pair by the kernel event ID only. A missing scope stays unknown.
    parents = {}
    mapping = _CONTAINERS.search(messages)
    if mapping:
        data, system = map(int, mapping.groups())
        if data == system or max(data, system) >= 2**64:
            raise ValueError("APFS 原始容器标识无效")
        parents = {data: "Data", system: "System"}
    events = []
    positions = []
    for match in _EVENT.finditer(messages):
        number, stage, error, pid, micros = match.groups()
        at = int(micros) / 1_000_000
        if (int(number) != len(events) + 1 or len(events) >= 64 or int(error) > 255
                or at > last_sample_s or (events and at < events[-1]["at_s"])):
            raise ValueError("APFS 来源事件序号、错误码或时间无效")
        events.append(dict(id=int(number), stage=stage.decode(), errno=int(error), pid=int(pid),
                           at_s=at, scope=None, bsd=None))
        positions.append(match.start())
    scopes = 0
    for match in _SCOPE.finditer(messages):
        number, scope, disk, registry, returned, ok = match.groups()
        index = int(number) - 1
        if index >= len(events) or events[index]["scope"] is not None or match.start() <= positions[index]:
            raise ValueError("APFS 调用来源缺少对应事件或重复")
        events[index].update(scope=scope.decode(), bsd=None if disk == b"-" else disk.decode())
        if registry is not None:
            entry = int(registry)
            iokit = scope in (b"volume", b"container", b"service")
            if entry >= 2**64 or bool(entry) != iokit:
                raise ValueError("APFS 调用来源的注册表标识无效")
            events[index]["registry"] = entry
            if scope == b"container":
                events[index]["container"] = parents.get(entry)
        if returned is not None:
            end = int(returned) / 1_000_000
            if not events[index]["at_s"] <= end <= last_sample_s:
                raise ValueError("APFS 调用返回时间超出事件与采样范围")
            events[index].update(returned_s=end, call_succeeded=ok == b"1")
        scopes += 1
    dropped = [int(n) for n in _DROPPED.findall(messages)]
    if (messages.count(b"[Q8B] apfs-event") != len(events)
            or messages.count(b"[Q8B] apfs-scope") != scopes
            or messages.count(b"[Q8B] apfs-containers") != int(bool(mapping))
            or messages.count(b"[Q8B] apfs-dropped") != len(dropped)
            or dropped != sorted(set(dropped))):
        raise ValueError("APFS 来源记录格式无效")
    result = {}
    if parents:
        result["apfs_containers"] = dict(data=data, system=system)
    if dropped:
        result["apfs_dropped"] = dropped[-1]
    originals = []
    if events:
        # A fragmented or interrupted diagnostic may have no thread match.
        # Every matched event must still have an original error in stream order.
        raw = sorted((m.start(), stage, int(m[1]))
                     for stage, pattern in (("get", _GET), ("create", _CREATE))
                     for m in pattern.finditer(messages))
        remaining = iter(raw)
        for event, position in zip(events, positions):
            original = next((offset for offset, stage, error in remaining
                             if stage == event["stage"] and error == event["errno"]), None)
            if original is None or original >= position:
                raise ValueError("APFS 来源与原始错误序列不符")
            originals.append(original)
        result["apfs_events"] = events
    if samples := _storage_samples(messages, last_sample_s, events, originals):
        result["storage_services"] = samples
        # The worker samples at the first round after observing a new event.
        # A periodic sample much later cannot stand in for a lost observation.
        for event in events:
            event["nearby_sample"] = any(sample["events"] >= event["id"] and
                                         0 <= sample["at_s"] - event["at_s"] <= 5 for sample in samples)
    return result


def volume_errors(messages, last_sample_s):
    result = {}
    for stage, pattern in (("create", _CREATE), ("get", _GET)):
        count, first, other = _apfs_errors(messages, last_sample_s, pattern)
        result[f"apfs_{stage}_err6_count"] = count
        result[f"apfs_{stage}_err6_s"] = first
        result[f"other_apfs_{stage}_errno"] = other
    result.update(_volume_events(messages, last_sample_s))
    return result


def has_volume_error(row):
    return any(row.get(f"apfs_{stage}_err6_count") or row.get(f"other_apfs_{stage}_errno")
               for stage in ("create", "get"))


def _account(messages, expected, last_sample_s, reported_status):
    events = list(_ACCOUNT.finditer(messages))
    if not events and not expected and reported_status is None:
        return None, None
    if (len(events) != 2 or events[0][1] != b"exec" or events[1][1] != b"exit"
            or events[0][2] != events[1][2] or not re.fullmatch(rb"[1-9][0-9]{0,4}", events[0][2])
            or events[0][2] == b"1"
            or not messages.startswith(b"\n", events[0].end())):
        raise ValueError("账户观察器启动和退出记录缺失或不配对")
    end = login._EVENT_END.match(messages, events[1].end())
    if not end or not end[1]:
        raise ValueError("账户观察器退出记录不完整")
    status = int(end[1], 0)
    if status & 0xff or status > 0xff00:
        raise ValueError("账户观察器异常退出")
    if reported_status is not None and reported_status != str(status):
        raise ValueError("账户观察器退出记录与同轮快照不符")
    for event in events:
        prefix = messages[messages.rfind(b"\n", 0, event.start()) + 1:event.start()]
        if re.search(rb"\w\Z", prefix):
            if event[1] == b"exec" and _TCP_SUMMARY.fullmatch(prefix):
                continue
            # Round 196 joined exec directly to the last hex digit of a cache invalidation.
            if event[1] == b"exec" and reported_status is not None and _FILECACHE.fullmatch(prefix):
                continue
            # Rounds 86 and 112 joined a complete Sandbox record to exec
            # or exit. An exit joined to a path also needs a matching UI slot.
            if _SANDBOX.fullmatch(prefix) and (event[1] == b"exec" or reported_status is not None):
                continue
            # Either event can follow a multi-field printk without a newline.
            # Corroborate a joined start with the independent process callback.
            # Older captures can only corroborate a joined exit with its start.
            if (len(re.findall(rb"\b\w+: ", prefix)) < 2
                    or (event[1] == b"exec" and reported_status is None)):
                raise ValueError("账户观察器事件名称无效")
    started, exited = (_timestamp(messages, event, last_sample_s) for event in events)
    if started is not None and exited is not None and exited < started:
        raise ValueError("账户观察器退出早于启动")
    return status >> 8, exited


def _login_events(messages, expected):
    result = dict(loginlog_up_s=None, od_unlock_write_error_s=None, od_unlock_read_error_s=None,
                  od_change_success_s=None, pam_account_s=None, session_authenticated_s=None,
                  od5103_s=None, pam9_s=None, pam9_last_s=None, other_login_failure_kind=None)
    if not expected and loginlog._PREFIX.encode() not in messages:
        return result
    text = messages.decode(errors="replace")
    if not loginlog.report_loginlog(text).startswith("系统运行时间="):
        raise ValueError("登录汇总缺失、不可用或记录不一致")
    # 先用完整汇总校验计数和边界，再从原始数字行取值。分组按 PID 排列，时间取极值。
    lines = re.findall(re.escape(loginlog._PREFIX) + r"([^\n]*)\n", text)
    result["loginlog_up_s"] = int(loginlog._HEADER.fullmatch(lines[0])[2])
    for line in lines[1:]:
        _, kind, code, _, first, last = map(int, loginlog._ROW.fullmatch(line).groups())
        if kind == 3:
            key = "od_change_success_s"
        elif kind == 8:
            key = "pam_account_s"
        elif kind == 20:
            key = "session_authenticated_s"
        elif kind == 24:
            key = "od_unlock_write_error_s"
        elif kind == 25:
            key = "od_unlock_read_error_s"
        elif (kind, code) == (23, 5103):
            key = "od5103_s"
        elif (kind, code) == (7, 9):
            key = "pam9_s"
            result["pam9_last_s"] = max(result["pam9_last_s"] or 0, last)
        else:
            # Keep explicit errors distinct from progress, missing-record
            # observations and the change-restriction log template.
            if kind not in (6, 26, 29) and result["other_login_failure_kind"] is None:
                result["other_login_failure_kind"] = kind
            continue
        if result[key] is None or first < result[key]:
            result[key] = first
    return result


def summarize_window(trial: dict, blob: bytes) -> dict:
    """回放内存中的清单和原始窗口。duration_s 为实采时长，事件为系统秒，缺席为 None。"""
    tag, timer = _metadata(trial)
    header, messages = _decode(tag, blob)
    result = dict(tag=tag, duration_s=header["uptime_s"])
    snapshots, account_status = _snapshots(tag, timer, blob, header, messages, direct=trial.get("dpu_mode") in (2, 3))
    result.update(snapshots)
    last_sample_s = result["last_sample_s"]
    result.update(volume_errors(messages, last_sample_s))
    result.update(_login_events(messages, trial.get("login_log")))
    if result["loginlog_up_s"] is not None and result["loginlog_up_s"] > result["last_sample_s"]:
        raise ValueError("登录汇总时间超出系统采样范围")
    result["account_exit_code"], result["account_exit_s"] = _account(
        messages, trial.get("account_check"), last_sample_s, account_status)
    return result


def summarize(tag: str) -> dict:
    """只读回放指定目录中的 trial.json 和 logwin.bin。"""
    _check_tag(tag)
    directory = CAPTURES / tag
    manifest = directory / "trial.json"
    window = directory / "logwin.bin"
    if any(path.is_symlink() for path in (CAPTURES.parent, CAPTURES, directory, manifest, window)):
        raise ValueError("采集路径含软链接")
    if not manifest.is_file() or not window.is_file():
        raise ValueError("缺少 trial.json 或 logwin.bin 原始采集")
    try:
        trial = read_manifest(manifest)
        if trial["tag"] != tag:
            raise ValueError("trial.json 与目录标签不符")
        with window.open("rb") as stream:
            blob = stream.read(graphics.LOG_BLOCKS * graphics.BLOCK + 1)
    except OSError:
        raise ValueError("无法读取原始采集") from None
    return summarize_window(trial, blob)
