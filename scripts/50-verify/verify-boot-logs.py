#!/usr/bin/env python3
"""只读核验 Q8B M3b 启动采集，证据不全时输出诊断并返回 1。"""

import argparse
import json
import re
import runpy
import struct
import sys
import zlib
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from ram_trial_binding import configured_seed, snapshot_mode  # noqa: E402
from persistent_signin_check import persistent_login  # noqa: E402
from resident_package_policy import ADRENO_AUTH_FILES, MOTION_FILES, RADIO_FILES, RADIO_H4_FILES, VIDEO_FILES, radio_trial, video_trial  # noqa: E402

READER = ROOT / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"
BLOCK = 4096


def preboot(text, trial, resume, errors):
    from activation_diagnostics import handoff_arguments
    tag = trial["tag"]
    lines = text.splitlines()
    expected_args = handoff_arguments(trial, lines)
    for line in lines:
        if line.startswith(("QFD2 ", "QFD3 ", "QFB2 ", "Verified ", "BootMode:", "Ramdisk:", "BootArgs:", "Q8B RTC:", "DarwinBoot read", "Loader->Boot FAILED")):
            print("[UEFI]", line)
    for prefix, pattern in (
        ("Verified QFB2", r"Verified QFB2 crc32=(?:0x)?[0-9a-fA-F]{8}"),
        ("BootMode:", r"BootMode: (?:ONESHOT_BUNDLE|M3B_ONESHOT)"),
        ("Ramdisk:", r"Ramdisk: [1-9][0-9]* bytes"),
    ):
        values = [line for line in lines if line.startswith(prefix)]
        if len(values) != 1 or not re.fullmatch(pattern, values[0]):
            errors.append(f"UEFI {prefix} 缺失、重复或无效")
    if "Loader->Boot FAILED" in text:
        errors.append("Loader->Boot FAILED")
    if ("BOOT_XNU.FLAG consumed: YES" not in lines or "ArgsSource: QFB2" not in lines
            or "DarwinBoot read entire QFB2 kernel from memory" not in lines
            or "Verified QFB2 crc32=0x" + trial["crc32"] not in lines
            or "BootArgs: " + expected_args not in lines):
        errors.append("UEFI 交接记录与本轮发布清单不符")
    if trial.get("base_sha256"):
        delta = [line for line in lines if line.startswith(("QFD2 restored kernel ", "QFD3 restored kernel "))]
        if trial.get("delta_format", "QFD2") == "QFD3":
            kernel = re.search(r"^QFB2 kernel=(\d+) ", text, re.M)
            count = trial.get("delta_blocks")
            if (not kernel or not isinstance(count, int) or not 1 <= count <= 1024
                    or count != (int(kernel[1]) + 262143) // 262144
                    or delta != [f"QFD3 restored kernel blocks={count} base=142950400"]):
                errors.append("QFD3 分块还原记录或内核长度不符")
        elif (trial.get("delta_format", "QFD2") != "QFD2" or len(delta) != 1 or not re.fullmatch(
                r"QFD2 restored kernel prefix=\d+ tail=6291456 base=142950400", delta[0])):
            errors.append("QFD2 内核还原记录不完整")
    ids = re.findall(r"^QFB2 id=(\S+)", text, re.M)
    if ids != ["0x" + tag[4:]]:
        errors.append("QFB2 id 与 tag 不符")
    seed = re.search(r"^QFB2 kernel=.* seed=(\d+)", text, re.M)
    if not seed or f"Ramdisk: {seed[1]} bytes" not in lines:
        errors.append("QFB2 seed 与 Ramdisk 长度不符")
    args = [line.split()[1:] for line in lines if line.startswith("BootArgs:")]
    if len(args) != 1:
        raise ValueError("需要唯一的 BootArgs 行")
    reset = [a for a in args[0] if a.startswith(("data-reset=", "data-init-empty="))]
    if reset != ([] if resume else ["data-init-empty=1"]):
        errors.append("Data 初始化或续启参数不符")
    persist = "0" if trial.get("ram_trial") else "2"
    if [a for a in args[0] if a.startswith("q8b-ram=")] != (["q8b-ram=1"] if trial.get("ram_trial") else []):
        errors.append("内存 Data 模式与试验清单不符")
    if trial.get("ram_policy") in (2, 3) or trial.get("persistent_login"):
        if [a for a in args[0] if a.startswith("vm_compressor=")] != ["vm_compressor=2"]:
            errors.append("内存试验需要唯一的 vm_compressor=2")
    if trial.get("ram_policy") == 3 or trial.get("persistent_login"):
        sys.path.insert(0, str(ROOT / "scripts/lib"))
        from display_log_decoder import large_trial_args_match
        if trial.get("memory_mib") != 12256 or not large_trial_args_match(args[0]):
            errors.append("大内存试验的窗口或压缩器预算不符")
    for key, value in (("build-tag", tag), ("storage-probe", "1"), ("data-persist", persist),
                       ("log-reserve", "1024"), ("launchdsuffix", "release")):
        expected = f"{key}={value}"
        if [a for a in args[0] if a.startswith(key + "=")] != [expected]:
            errors.append(f"BootArgs 需要唯一的 {expected}")
    return expected_args


def early(raw):
    if len(raw) != 240 * BLOCK or not raw.startswith(b"Q8BLOG01\n"):
        raise ValueError("需要从 LBA 16 起含 Q8BLOG01 头的 240 块")
    header = raw[:BLOCK].split(b"\0", 1)[0].decode()
    fields = dict(line.split("=", 1) for line in header.splitlines()[1:])
    size = int(fields["total_bytes"])
    pos = int(fields["sec_pos"])
    print(f"[early] total_bytes={size} errs={fields['errs']} stage={fields.get('stage')}")
    if not (0 < size <= 239 * BLOCK and 0 <= pos < BLOCK and size == (int(fields["cur_lba"]) - 17) * BLOCK + pos):
        raise ValueError("Q8BLOG01 长度与写入位置不符")
    # 早期日志没有本轮标签，仅展示头部声明范围内的诊断。
    for line in raw[BLOCK:BLOCK + size].decode(errors="replace").splitlines():
        if "handing off UFSHC" in line or "Data mount failed" in line or line.startswith("panic("):
            print("[early]", line)
    if fields["errs"] != "0":
        raise ValueError("Q8BLOG01 写入出错")


def checkpoints(blob, h, tag, first):
    records = []
    for block in range(first, h["window_blocks"]):
        raw = blob[block * BLOCK:(block + 1) * BLOCK].split(b"\0", 1)[0]
        if not raw.startswith(b"SHSTG001\n"):
            continue
        fields = dict(line.split("=", 1) for line in raw.decode(errors="replace").splitlines() if "=" in line)
        if fields.get("tag") != tag:
            continue
        # boot_id 和 physical 都是 CNTPCT，早于写入器启动的记录属于旧轮次。
        if "physical" in fields and int(fields["physical"]) < h["boot_id"]:
            continue
        seq = int(fields["sequence"])
        if seq > 0:
            records.append((seq, fields["pid"], fields["stage"]))
    print(f"[SHSTG001] tag={tag} checkpoints={len(records)}")
    results = {}
    for seq, pid, stage in sorted(records):
        print(f"  sequence={seq} pid={pid} stage={stage}")
        name, sep, result = stage.partition(" result=")
        if pid == "1" and sep:
            results[name] = result
    return results


def ram_sample(lines, index, expected, require_io, last):
    if expected and [line for line in lines if line.startswith(b"[q8b-seed]")] != [expected]:
        return f"slot {index} 实际 RAM 种子身份缺失、重复或不匹配"
    io = [line for line in lines if line.startswith(b"[q8b-ram-io]")]
    if not require_io and not io:
        return
    match = re.fullmatch(rb"\[q8b-ram-io\] sync=(\d+) invalid=(\d+) offline=(\d+)", b"\n".join(io))
    if not match:
        return f"slot {index} 内存 Data 请求计数缺失、重复或无效"
    if int(match[2]) or int(match[3]):
        return f"slot {index} 内存 Data 有无效或离线的块请求"
    if last:
        print(io[0].decode())


def check_snapshot(trial, messages):
    mode = snapshot_mode(trial)
    if not mode:
        return
    result = trial.get("snapshot_result")
    if not isinstance(result, dict):
        raise ValueError("缺少独立 UFS 快照回读")
    source = result.get("source_tag")
    records = result.get("records")
    size = result.get("payload_bytes")
    digest = result.get("payload_sha256")
    if (not isinstance(source, str) or not re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", source)
            or (source == trial["tag"]) != (mode == "save")
            or result.get("seed") != (configured_seed(trial) or trial["seed_identity"])
            or not isinstance(digest, str) or not re.fullmatch("[0-9a-f]{64}", digest)
            or type(records) is not int or not 1 <= records <= 163840
            or type(size) is not int or not 9 * records <= size <= min(427007 * 4096, 65544 * records)):
        raise ValueError("快照标签、种子、载荷摘要或长度异常")
    opened = f"armed source={source}" if mode == "save" else f"restored source={source} records={records} bytes={size}"
    marker = f"marker mode={1 if mode == 'save' else 2} source={source}"
    events = re.findall(r"\[Q8B\] snapshot (armed [^\n]*|restored [^\n]*|marker [^\n]*)", messages)
    exits = re.findall(r"exit: pid [1-9][0-9]* apfs_boot_util status (0x[0-9a-f]+)\b", messages)
    if events != [opened, marker] or exits != ["0x5100" if mode == "save" else "0x5200"]:
        raise ValueError("快照打开记录与 Data 卷上的跨启动文件标记不一致")
    print(f"[RAM 快照] {mode} 来源 {source}，{records} 组，{size} 字节，Data 文件标记已确认")


def runtime_gpu_mode(trial):
    words = trial["boot_args"].split()
    selectors = [word for word in words if word.partition("=")[0] == "q8b-gpu"]
    metal = [word for word in words if word.partition("=")[0] == "q8b-metal"]
    if "gpu_mode" not in trial:
        if selectors or "q8b-metal=2" in metal:
            raise ValueError("GPU 运行组件缺少试验模式")
        return 0
    mode = trial["gpu_mode"]
    if (type(mode) is not int or mode not in range(1, 5) or selectors != [f"q8b-gpu={mode}"]
            or metal != [f"q8b-metal={2 if mode == 4 else 1}"]):
        raise ValueError("GPU 运行组件与启动参数不符")
    if mode in (3, 4) and (trial.get("ram_trial") != "setup" or "snapshot" in trial
                           or any(trial.get(key) is not True for key in
                                  ("login_trace", "account_check", "account_policy", "login_log"))):
        raise ValueError("硬件 Metal 需要完整的 RAM auth 组件")
    return mode


def check_login_runtime(slot, messages, expected, *, gpu_mode=0, motion=False, radio=False, h4_userland=False, video=False):
    # An interrupted installation can leave old files and still launch helpers.
    rows = re.findall(r"^A files=(-?\d+) wr=(\d+) same=(\d+) fail=0 err=0 mount=5/0(?: |$)", slot, re.M)
    if len(rows) != 1 or slot.count("A files=") != 1:
        raise ValueError("图形组件安装记录缺失、重复或失败")
    files, written, same = map(int, rows[0])
    if type(expected) is not int or not 0 < expected <= 4096 or files != expected or written + same != files:
        raise ValueError("图形组件安装数量与一次性包不符")
    if type(motion) is not bool or (motion and gpu_mode != 4):
        raise ValueError("动态画面需要原生 Metal 的桌面试验")
    if type(radio) is not bool or (radio and (motion or gpu_mode != 4)):
        raise ValueError("无线组件需要独立的原生 Metal 试验")
    if type(h4_userland) is not bool or (h4_userland and not radio):
        raise ValueError("H4 系统蓝牙运行组件需要无线试验")
    extra = len(MOTION_FILES) if motion else 0
    if radio:
        extra = len(RADIO_FILES) + (len(RADIO_H4_FILES) if h4_userland else 0)
    if video:
        extra += len(VIDEO_FILES)
    if gpu_mode in ADRENO_AUTH_FILES and files != len(ADRENO_AUTH_FILES[gpu_mode]) + extra:
        raise ValueError("图形组件安装数量与 GPU 模式不符")
    report = re.findall(r"owner Data: GPU addon (\d+) files, (\d+) written, (\d+) same, "
                        r"0 failed \(0\); GPUBundles stage 5, status 0, protected [1-9]\d* \(0\)", messages)
    renderd = re.search(r"exec: pid [1-9]\d* QcomMacosRender\b", messages)
    if report != rows or bool(renderd) != (gpu_mode != 4):
        raise ValueError("组件保护、挂载或渲染服务启动记录与运行模式不符")
    if h4_userland and (
        "owner Data: addon /private/var/ngpu/lib over /usr/lib: 0" not in messages
        or "owner Data: addon /private/var/ngpu/sbin over /usr/sbin: 0" not in messages
    ):
        raise ValueError("缺少 H4 系统蓝牙运行组件 /usr/lib 或 /usr/sbin 联合挂载成功记录")
    if gpu_mode in (3, 4):
        probes = re.findall(r"exec: pid ([1-9]\d*) QcomMacosMetal$", messages, re.M)
        if len(probes) != 1 or not 1 < int(probes[0]) <= 99999:
            raise ValueError("缺少唯一的 QcomMacosMetal 启动记录")
    label = f"Adreno GPU={gpu_mode}" if gpu_mode else "CPU Metal UFS"
    print(f"[{label}] 运行组件 {files} 项，写入 {written} 项，复用 {same} 项")


def persistence(blob, h, tag, resume, errors, ram=False, memory_mib=6144, ram_identity=None,
                ram_io_report=False):
    # 只读最后一次已提交的快照，NUL 后可能仍有上一轮较长的正文。
    n = h["slots_written"] - 1
    if n < 0:
        raise ValueError("没有已提交的 native_data 快照")
    start = (h["slot_first"] + n % h["slot_count"] * h["slot_blocks"]) * BLOCK
    slot = blob[start:start + h["slot_blocks"] * BLOCK].split(b"\0", 1)[0].decode(errors="replace")
    if not re.match(rf"^#slot {n} t=\d+s tag={tag}(?:\s|$)", slot):
        errors.append(f"slot {n} 序号或 tag 不符")
        return
    if "[initproc] pid=1 name=launchd" not in slot.splitlines():
        errors.append("最后一个完整快照未观察到 PID 1 launchd")
    else:
        print(f"[slot {n}] PID 1 launchd at {h['uptime_s']}s")
    row = re.search(r"^\[data\]\n(D st=.+)$", slot, re.M)
    if not row:
        errors.append(f"slot {n} 缺少 native_data [data] 行，检查 log-sys=1")
        return
    print(f"[slot {n}] {row[1]}")
    counters = dict(item.split("=", 1) for item in row[1].split()[1:])
    large = memory_mib == 12256
    mem = re.search(r"^\[mem\] max=(\d+)MiB actual=(\d+)MiB sane=(\d+)MiB", slot, re.M)
    if memory_mib not in (6144, 12256) or (large and (not mem or int(mem[3]) < 11 * 1024)):
        errors.append("XNU 可用内存与试验窗口不符")
    if ram:
        if any(counters.get(k) != "0" for k in ("st", "lba", "pres", "ld", "wr", "cm", "er", "pages")):
            errors.append("内存试验访问了持久化 Data 或计数缺失")
        disk = re.search(r"^\[q8b-ram\] bytes=([1-9]\d*) wr=[1-9]\d* fail=0$", slot, re.M)
        if not disk:
            errors.append("缺少可写内存 Data 的成功证据")
        elif int(disk[1]) > (3 if large else 2) * 1024**3:
            errors.append("内存 Data 超过本轮驻留上限")
    else:
        state = "2" if resume else "3"
        if counters.get("st") != state or counters.get("er") != "0" or counters.get("gpt") != "0/0":
            errors.append(f"native_data 需要 st={state} er=0 且 GPT 检查正常")
        if int(counters.get("lba", "0"), 16) != 28362415 or counters.get("pages") != "2621440":
            errors.append("持久化页数或起始 LBA 与双系统 Data 布局不符")
        if int(counters.get("wr", 0)) <= 0 or int(counters.get("cm", 0)) <= 0:
            errors.append("native_data 缺少本轮写入和提交证据 (wr>0 cm>0)")
    count = seed_samples = 0
    expected = b"[q8b-seed] identity=" + ram_identity.encode() if ram_identity else None
    for index in range(max(0, n + 1 - h["slot_count"]), n + 1):
        pos = (h["slot_first"] + index % h["slot_count"] * h["slot_blocks"]) * BLOCK
        sample = blob[pos:pos + h["slot_blocks"] * BLOCK].split(b"\0", 1)[0]
        lines = sample.splitlines()
        current = re.match(rb"^#slot %d t=\d+s tag=%s(?:\s|$)" % (index, re.escape(tag.encode())), sample)
        launchd = current and b"[initproc] pid=1 name=launchd" in lines
        # The disk can already be online while PID 1 is still pending.
        if ram and current and (launchd or re.search(rb"^\[q8b-ram\] bytes=[1-9]", sample, re.M)):
            error = ram_sample(lines, index, expected, ram_io_report, index == n)
            if error:
                errors.append(error)
                break
            seed_samples += 1
        if launchd:
            count += 1
        elif count:
            errors.append(f"slot {index} 的 PID 1 观测中断")
            break
    print(f"[initproc] {count} consecutive launchd samples")
    if count < 2:
        errors.append("缺少连续 PID 1 快照")
    elif expected and not errors:
        print(f"[RAM Seed] 已核实 {seed_samples} 槽的实际种子身份 {ram_identity}")


def processes(messages, stages, errors):
    launchd = False
    spawned = stages.get("kern.initproc_spawned") == "1"
    services = set()
    for number, line in enumerate(messages.splitlines(), 1):
        body = re.sub(r"^\[\s*\d+\.\d+\]:\s*", "", line)
        # XNU prints system_is_base_system without a trailing newline.
        body = re.sub(r"^system_is_base_system: [01](?=exec: )", "", body)
        if body == "exec: pid 1 launchd":
            launchd = True
        elif re.fullmatch(r"(?:\[Q8B\] )?pid 1 kern\.initproc_spawned=1", body):
            spawned = spawned or launchd
        elif launchd and spawned and (match := re.fullmatch(r"exec: pid ([1-9][0-9]*) ([\w.+-]+)", body)):
            if match[1] == "1" or match[2] == "launchd" or match[1] in services:
                continue
            services.add(match[1])
            if len(services) > 5:
                continue
        elif not body.startswith(("[panic]", "exit: pid 1 ", "NativeRamBlock:", "offline scratch Data mount failed")):
            continue
        print(f"[msgbuf:{number}] {line}")
    print(f"[XNU] launchd={launchd} initproc_spawned={spawned} service_pids={len(services)}")
    stages_ok = all(f"[Event: {name}] Doing boot task" in messages
                    for name in ("mount-phase-1", "mount-phase-2", "init-with-data-volume"))
    mounts = re.findall(r"exit: pid (\d+) apfs_boot_util status 0$", messages, re.M)
    if len(set(mounts)) < 2 or not stages_ok:
        errors.append("缺少两阶段挂载成功及 init-with-data-volume 记录")
    print(f"[mount] successful apfs_boot_util pids={mounts} tasks={stages_ok}")
    login_exits = re.findall(r"exit: pid \d+ loginwindow status (0x[0-9a-f]+)", messages)
    if login_exits:
        print(f"[loginwindow] nonzero wait statuses={len(login_exits)} last_status={login_exits[-1]}")
    if not launchd:
        errors.append("缺少 exec: pid 1 launchd")
    if not spawned:
        errors.append("缺少 PID 1 的 kern.initproc_spawned=1 或成功检查点")
    if not services:
        errors.append("缺少 launchd 之后的服务进程 exec (PID > 1)")


def account_status(messages, *, policy=False, configured=False, persistent=False):
    # A normal exit is only attributable to this launch when the PID and
    # executable match in both events. Ignore the same PID's xpcproxy exit.
    # Count even a record joined to the preceding printk. A trailing "0"
    # without a newline can be the first byte of a truncated 0x100 failure.
    events = list(re.finditer(r"(exec|exit): pid ([0-9]+) QcomMacosUser\b", messages))
    if (len(events) != 2 or events[0][1] != "exec" or events[1][1] != "exit"
            or events[0][2] != events[1][2] or not 1 < int(events[0][2]) <= 99999
            or not messages.startswith("\n", events[0].end())):
        return "缺少本轮唯一且配对的启动与退出记录"
    match = re.match(r" status (0x[0-9a-f]{1,8}|0)(?: reason \d+:\d+ flags (?:0x[0-9a-f]+|0)[^\n]*)?\n",
                     messages[events[1].end():])
    if not match:
        return "账户观察进程的退出记录不完整"
    status = int(match[1], 0)
    if status & 0xff:
        return f"观察进程异常退出，等待状态={status:#x}"
    code = status >> 8
    if persistent and policy and code == 18:
        return "首次查询已存在持久化管理员，主目录属主、认证节点身份和账户策略核验通过"
    if persistent and 10 <= code <= 16:
        return f"持久化账户的认证节点或策略核验失败，退出码 {code}"
    if configured and code == 17 and policy:
        return "预置管理员、主目录属主、认证节点身份和账户策略核验通过"
    if configured and (code == 0 or 10 <= code <= 16):
        return f"配置卷账户检查退出码 {code}，缺少预置管理员完整核验证据"
    confirmed = "已观察到新建本地用户、主目录属主一致且属于管理员组"
    if policy:
        checks = {
            0: "认证节点用户一致，账户策略允许认证",
            10: "认证节点未找到相同 UID",
            11: "认证节点有多个相同 UID",
            12: "本地与认证节点用户标识不一致",
            13: "认证节点查询或用户标识读取失败",
            14: "目录服务明确报告账户策略限制",
            15: "账户策略结果未知",
            16: "认证节点检查超时",
        }
        if code in checks:
            return f"{confirmed}。{checks[code]}"
    results = {
        0: confirmed,
        1: "首次查询已有账户，无法确认本轮创建",
        2: "未观察到首个本地账户",
        3: "用户已存在，尚未观察到管理员组成员身份",
        4: "目录服务查询失败",
        5: "组成员查询失败",
        6: "无法确认主目录及属主",
        7: "账户检查未启用",
        8: "目录或组查询超时",
        9: "同一 UID 对应多个本地账户，无法确认身份",
    }
    return results.get(code, f"未知退出码 {code}")


def window(blob, trial, resume, errors, directory=None, graphics_level=None, handoff_args=""):
    tag = trial["tag"]
    # decode() 会落盘并解包导出区。只调用原解析器的内存接口。
    reader = runpy.run_path(str(READER))
    if len(blob) != reader["LOG_BLOCKS"] * BLOCK:
        raise ValueError("需要完整的 32 MiB 日志窗口")
    h = reader["header"](blob)
    if h["magic"] != b"SHLOG001":
        raise ValueError("缺少 SHLOG001 头")
    actual = h["tag"].split(b"\0", 1)[0].decode()
    print(f"[SHLOG001] header.tag={actual!r} boot_id={h['boot_id']:x} state={h['state']} "
          f"gpt={h['gpt_open']:x}/{h['gpt_last']:x} uptime={h['uptime_s']}s "
          f"rounds={h['rounds']} slots={h['slots_written']} write_errors={h['write_errors']}")
    if actual != tag:
        raise ValueError(f"header.tag 与 {tag} 不符")
    msg_end = h["msg_first"] + h["msg_blocks"]
    slot_end = h["slot_first"] + h["slot_blocks"] * h["slot_count"]
    if not (h["window_blocks"] == reader["LOG_BLOCKS"] and h.get("msg_mode", 0) in (0, 1)
            and 0 < h["msg_first"] < msg_end <= h["slot_first"] < slot_end < h["window_blocks"]):
        raise ValueError("SHLOG001 消息、快照或检查点范围无效")
    if h["rounds"] < h["slots_written"] or h["write_errors"] or h["gpt_open"] or h["gpt_last"]:
        errors.append("SHLOG001 写入轮次、写入错误计数或 GPT 检查异常")
    if h["state"] != 2:
        errors.append(f"SHLOG001 末态 {h['state']}，要求正常写入态 2")
    timer = re.findall(r"(?:^| )autoreset=(\d+)(?: |$)", trial["boot_args"])
    if len(timer) != 1 or h["uptime_s"] < int(timer[0]):
        errors.append("未运行至本轮定时重启时刻")
    messages = reader["messages"](blob, h)
    if len(messages) != h["msg_bytes"]:
        raise ValueError("SHLOG001 消息长度不符")
    stages = checkpoints(blob, h, tag, slot_end)
    if stages.get("Data mount returned") != "0":
        errors.append("缺少 PID 1 的 Data mount returned result=0 检查点")
    text = messages.decode(errors="replace")
    processes(text, stages, errors)
    check_snapshot(trial, text)
    configured = configured_seed(trial)
    ram_identity = configured
    if not configured and trial.get("ram_trial") and trial.get("ram_seed_report"):
        ram_identity = trial["seed_identity"]
    signin = persistent_login(trial)
    gpu_mode = runtime_gpu_mode(trial)
    radio = radio_trial(trial)
    if signin and "[Q8B] persistent login period=" not in text:
        errors.append("内核未确认持久化登录模式")
    if signin or gpu_mode in (3, 4):
        last = (h["slot_first"] + (h["slots_written"] - 1) % h["slot_count"] * h["slot_blocks"]) * BLOCK
        slot = blob[last:last + h["slot_blocks"] * BLOCK].split(b"\0", 1)[0].decode(errors="replace")
        expected = trial.get("addon_files", 16 if signin else None)
        check_login_runtime(slot, text, expected, gpu_mode=gpu_mode, motion=trial.get("motion_test", False),
                            radio=radio, h4_userland=trial.get("radio_h4_userland", False), video=video_trial(trial))
    if trial.get("account_check") and trial.get("login_trace") and (trial.get("ram_trial") == "setup" or signin):
        provisioned = bool(configured) and not trial.get("ram_first_install")
        print("[Account]", account_status(text, policy=trial.get("account_policy") is True,
                                       configured=provisioned, persistent=signin))
        if trial.get("login_log") is True:
            from login_event_summary import report_loginlog
            print("[Login 诊断]", report_loginlog(text))
    activation = "exc-name=mobileactivationd" in trial["boot_args"].split()
    if activation or trial.get("login_trace"):
        from activation_diagnostics import report_activation, report_clock
        from display_log_decoder import _slots
        try:
            if activation:
                report_activation(blob, h, tag, text, bootlog=trial.get("bootlog_summary", False),
                                  timing=trial.get("bootlog_timing", False))
            report_clock(_slots(blob, h, tag), handoff_args, trial)
        except ValueError:
            print("[Trial] 快照格式或标签异常，无法配对诊断记录")
    if "[panic]" in text or "Boot task failed:" in text:
        errors.append("发现 panic 或 launchd 启动任务失败")
    persistence(blob, h, tag, resume, errors, bool(trial.get("ram_trial")), trial.get("memory_mib", 6144),
                ram_identity, trial.get("ram_io_report") is True)
    if graphics_level:
        from display_log_decoder import graphics
        try:
            graphics(directory, blob, h, trial, graphics_level in ("desktop", "usb"))
            if graphics_level == "usb":
                from display_log_decoder import _slots, check_usb_input
                from boot_observation_timeline import _decode
                if not configured or "q8b-usb=1" not in trial["boot_args"].split() or trial.get("ram_first_install"):
                    raise ValueError("实体键鼠登录需要预置管理员 RAM 卷和 q8b-usb=1")
                header, log = _decode(tag, blob)
                slots = list(_slots(blob, header, tag))
                check_usb_input(slots)
                signin_checks = runpy.run_path(str(Path(__file__).with_name("verify-two-boot-signin.py")))
                signin_checks["check_account"](log, 17)
                signin_checks["check_direct"](slots, log)
        except ValueError as exc:
            errors.append(f"Display {graphics_level} 验收失败 {exc}")


def store(data, trial, errors):
    if len(data) != 81 * BLOCK:
        raise ValueError("需要头部和 80 个位图块")
    magic, version, size, pages, identity, generation, crc = struct.unpack_from("<8sIIQ32sII", data)
    present = int.from_bytes(data[BLOCK:], "little").bit_count()
    print(f"[SHNGDATA] generation={generation} pages={pages} present={present}")
    if ((magic, version, size, pages) != (b"SHNGDATA", 1, 64, 2621440)
            or identity.hex() != trial["seed_identity"] or zlib.crc32(data[:60]) != crc
            or not generation or generation != trial.get("store_generation", generation) or not present):
        errors.append("Data 磁盘头、身份、CRC 或位图无效")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path, nargs="?")
    parser.add_argument("--tag")
    parser.add_argument("--graphics", choices=("display", "desktop", "usb"))
    parser.add_argument("--resume", action="store_true", help="验证恢复 (st=2)，默认验证首次初始化 (st=3)")
    args = parser.parse_args()
    if not args.tag:
        path = args.directory / "trial.json" if args.directory else ROOT / "build/data-boot/trial/armed.json"
        if not path.is_file():
            parser.error("请传入已采集的 --tag")
        args.tag = json.loads(path.read_text())["tag"]
    if not re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", args.tag):
        parser.error("--tag 需要 q8b- 加 8 位小写十六进制数")
    if not args.directory:
        args.directory = ROOT / "out/hardware-captures" / args.tag
    try:
        trial = json.loads((args.directory / "trial.json").read_text())
    except (OSError, ValueError) as exc:
        parser.error(f"读取 trial.json 失败 {exc}")
    if trial.get("tag") != args.tag or trial.get("profile") not in ("data-init", "data-resume", "m3b-init", "m3b-resume"):
        parser.error("启动清单标签或模式不匹配")
    if args.resume and trial["profile"] not in ("data-resume", "m3b-resume"):
        parser.error("启动清单不是续启模式")
    args.resume = trial["profile"] in ("data-resume", "m3b-resume")
    errors = []
    if trial.get("persistent_login"):
        if (not all(re.fullmatch("[0-9a-f]{64}", trial.get(key, "")) for key in ("store_before", "store_after"))
                or trial["store_before"] == trial["store_after"]):
            errors.append("持久化登录缺少可区分的前后 Data 全区摘要")
    if trial.get("ram_trial"):
        if (not args.resume or not trial.get("display") or not trial.get("base_sha256")
                or not re.fullmatch("[0-9a-f]{64}", trial.get("store_before", ""))
                or trial.get("store_before") != trial.get("store_after")):
            errors.append("内存试验缺少持久化 Data 全区一致性证据")
    if (not trial.get("boot_before") or trial.get("boot_before") != trial.get("boot_after")
            or not trial.get("boot_id") or not trial.get("boot_id_after")
            or trial["boot_id"] == trial["boot_id_after"] or "BootNext:" in trial["boot_after"]
            or "efi/q8b/xnu_preboot.log" not in trial.get("changed", ())
            or set(trial.get("changed", ())) - {"efi/q8b/q8bstart.efi", "efi/q8b/xnu_preboot.log"}):
        errors.append("Ubuntu 恢复或 ESP 比对异常")
    handoff_args = ""
    for name in ("XNU_PREBOOT.LOG", "early.bin", "logwin.bin", "store.bin"):
        try:
            raw = (args.directory / name).read_bytes()
            if name == "XNU_PREBOOT.LOG":
                handoff_args = preboot(raw.decode(errors="replace"), trial, args.resume, errors)
            elif name == "early.bin":
                early(raw)
                if (trial.get("ram_policy") in (2, 3) or trial.get("persistent_login")) and b'vm: "vm_compressor_mode" is 2' not in raw:
                    errors.append("缺少 XNU 压缩器内存模式启动证据")
            elif name == "store.bin":
                store(raw, trial, errors)
            else:
                window(raw, trial, args.resume, errors, args.directory, args.graphics, handoff_args)
        except (OSError, ValueError, KeyError, struct.error) as exc:
            errors.append(f"{name} 解析失败 {exc}")
    for error in errors:
        print(f"[FAIL] {error}")
    phase = "M4 " + args.graphics if args.graphics else ("M4 RAM" if trial.get("ram_trial") else "M3b")
    mode = trial.get("ram_trial") or ("resume" if args.resume else "init")
    print(f"[{phase}] {args.tag} {mode} {'FAIL' if errors else 'PASS'}")
    return int(bool(errors))


if __name__ == "__main__":
    raise SystemExit(main())
