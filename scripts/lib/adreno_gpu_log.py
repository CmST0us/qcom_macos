"""Verify A690 evidence from the current trial's BootLog slots and tagged shutdown report."""
from pathlib import Path
import re

READY = {1: 29, 2: 89, 3: 92, 4: 92}
NAMES = {1: "SMMU", 2: "CP", 3: "Turnip", 4: "NativeAdrenoMetal"}


def _numbers(fields, key, count, base=10):
    values = fields.get(key, "").split("/")
    pattern = r"[0-9a-f]{1,8}" if base == 16 else r"[0-9]{1,10}"
    if len(values) != count or any(not re.fullmatch(pattern, v) for v in values):
        raise ValueError(f"A690 字段 {key} 格式错误")
    return tuple(int(v, base) for v in values)


def _row(slot):
    rows = re.findall(r"^\[q8b-gpu\] (.*)$", slot, re.M)
    if not rows:
        return {}
    words = rows[0].split()
    fields = dict(w.split("=", 1) for w in words)
    if len(rows) != 1 or len(fields) != len(words):
        raise ValueError("A690 快照存在重复记录或字段")
    return fields


def _hardware(mode, data):
    id0, id1, id2 = _numbers(data, "id", 3, 16)
    global_status, cb0, cb1 = _numbers(data, "fsr", 3, 16)
    # ARM_SMMU_CB_FSR_FORMAT occupies bits 10:9. The Q8B reads 0x400
    # on both healthy, enabled AArch64 banks.
    if ((id0, id1, id2) != (0x4c017e09, 0x30000007, 0x5511) or
            data.get("routes") != "1/2" or data.get("irq") != "0" or
            global_status or (cb0 | cb1) & ~0x600 or data.get("va") != "48"):
        raise ValueError(f"A690 SMMU 识别、路由或故障状态异常 {data}")
    if mode < 2:
        return
    if (data.get("ack"), data.get("gx"), data.get("zap")) != ("5", "1", "6"):
        raise ValueError(f"A690 GMU、GX 或固件认证未完成 {data}")
    if (data.get("cp"), data.get("fence"), data.get("scratch"), data.get("rb"),
            data.get("fault")) != ("89", "2/2", "690c002", "40/40", "0"):
        raise ValueError(f"A690 缺少直接命令与 IB 的硬件回读 {data}")


def _metal(data, ui, trial):
    pid, ended, status = _numbers(data, "test", 3)
    owner, submitted, completed = _numbers(data, "probe", 3)
    server, frames = _numbers(data, "ws", 2)
    total, done = _numbers(data, "jobs", 2)
    opens, closes = _numbers(data, "open", 2)
    if opens < 2 or closes > opens or (trial["gpu_mode"] == 4 and ui.get("render") != "0"):
        raise ValueError("Metal 客户端或渲染服务与运行模式不一致")
    # The original probe ran blit and MPS. New native trials also compile,
    # dispatch and read back one compute pipeline and one render pipeline.
    minimum = 4 if trial.get("metal_shader_test") else 2
    if pid <= 1 or pid != owner or ended != 1 or status:
        raise ValueError(f"Metal 默认设备自测进程或回读失败 pid={pid} owner={owner} exit={ended}/{status}")
    apps = 0
    if "apps" in data or trial.get("gpu_drain_report"):
        apps, = _numbers(data, "apps", 1)
    if submitted < minimum or submitted != completed or completed + frames + apps > done or done > total:
        raise ValueError(f"Metal 实机提交与完成次数不符 probe={submitted}/{completed} jobs={total}/{done}")
    if server <= 1 or server == pid or str(server) != ui.get("ws") or not frames:
        raise ValueError(f"WindowServer 缺少同一进程的 GPU 完成记录 {server}/{frames}")
    if trial.get("metal_device_check"):
        print("[Adreno Metal] 默认设备 Adreno 690，设备列表及命令队列的 registryID 一致")
    app_count = f"系统应用完成={apps}，" if "apps" in data else ""
    print(f"[Adreno Metal] 自测 pid={pid} 完成={completed}，WindowServer pid={server} 完成={frames}，"
          f"{app_count}总提交={total} 总完成={done}")
    return total


def capture_gpu_stop(trial, log: Path, directory: Path):
    """Keep only the terminal hardware report. The full UART stream stays local to the trial."""
    if not trial.get("gpu_drain_report") or not log.is_file():
        return
    prefix = f"Q8B {trial['tag']} [q8b-gpu] ".encode()
    with log.open("rb") as stream:
        reports = {line.strip() for line in stream if line.startswith(prefix) and b" stop=" in line}
    (directory / "gpu-stop.log").write_bytes(b"\n".join(sorted(reports)) + b"\n")


def check_gpu_stop(trial, directory: Path, last_total, slot_reports=()):
    if "gpu_drain_report" not in trial:
        return
    path = directory / "gpu-stop.log"
    if (trial["gpu_drain_report"] is not True or trial.get("gpu_mode") not in (3, 4)
            or (path.exists() and path.stat().st_size > 512)):
        raise ValueError("缺少唯一的 A690 关机回执")
    # The last UART frame may be preempted by PSCI. A committed BootLog
    # slot carries the same report. Require agreement whenever both exist.
    prefix = f"Q8B {trial['tag']} "
    lines = path.read_text(encoding="ascii").splitlines() if path.is_file() else []
    reports = list(slot_reports)
    for line in lines:
        if line:
            if not line.startswith(prefix):
                raise ValueError("A690 关机回执与当前试验不符")
            reports.append(_row(line[len(prefix):]))
    if not reports or any(row != reports[0] for row in reports):
        raise ValueError("A690 关机回执与当前试验不符")
    data = reports[0]
    total, done = _numbers(data, "drained", 2)
    if (data.get("mode") != str(trial["gpu_mode"]) or data.get("stage") != "55"
            or data.get("stop") != "0/0/0/0" or data.get("errors") != "0"
            or total != done or total < last_total):
        raise ValueError(f"A690 作业排空或关机失败 {data}")
    request, busy, status = _numbers(data, "rsc", 3, 16)
    gx, = _numbers(data, "gxstop", 1, 16)
    if (data.get("ack") != "1" or data.get("reset") != "1" or data.get("retain") != "0"
            or request or busy == 0xffffffff or status == 0xffffffff or not status & (1 << 16) or gx & (1 << 31)):
        raise ValueError(f"A690 GMU 休眠、复位或 GX 下电未确认 {data}")
    print(f"[Adreno 关机] 排空={done}/{total}，GMU 已休眠，RSCC={status:#x}，GX={gx:#x}")


def check_gpu(trial, slots, end, *, directory=None):
    mode = trial.get("gpu_mode")
    words = trial.get("boot_args", "").split()
    if "metal_shader_test" in trial and (trial["metal_shader_test"] is not True or mode != 4):
        raise ValueError("原生 Metal 着色器测试与试验模式不符")
    if "metal_device_check" in trial and (trial["metal_device_check"] is not True or not trial.get("metal_shader_test")):
        raise ValueError("原生 Metal 设备枚举与自测版本不符")
    selectors = [w for w in words if w.partition("=")[0] == "q8b-gpu"]
    if not selectors and "gpu_mode" not in trial:
        return
    plugin = [w for w in words if w.partition("=")[0] == "q8b-metal"]
    if (type(mode) is not int or mode not in READY or selectors != [f"q8b-gpu={mode}"] or
            plugin != [f"q8b-metal={2 if mode == 4 else 1}"] or trial.get("ram_trial") != "setup" or
            trial.get("snapshot") or not {"data-persist=0", "q8b-ram=1", "q8b-uart=1"} <= set(words)):
        raise ValueError("A690 试验清单与启动模式不一致")
    ready = 0
    last = -1
    previous = (0, 0)
    final, session = {}, {}
    stop_reports = []
    for seconds, ui, _, slot in slots:
        if seconds > end:
            if trial.get("gpu_drain_report"):
                data = _row(slot)
                if "stop" in data:
                    stop_reports.append(data)
            continue
        data = _row(slot)
        if data and data.get("mode") != str(mode):
            raise ValueError("A690 实机模式与清单不符")
        if data.get("rc", "0") != "0":
            raise ValueError(f"A690 启动失败 t={seconds}s {data}")
        if data.get("rc") != "0" or data.get("stage") != str(READY[mode]):
            if ready:
                raise ValueError(f"A690 就绪记录中断 t={seconds}s")
            continue
        _hardware(mode, data)
        if mode >= 3:
            if data.get("err") != "0/0/0":
                raise ValueError(f"A690 客户端调用失败 t={seconds}s {data.get('err')}")
            jobs = _numbers(data, "jobs", 2)
            if any(n < before for n, before in zip(jobs, previous)) or jobs[1] > jobs[0]:
                raise ValueError(f"A690 完成计数异常 t={seconds}s")
            previous = jobs
        if seconds > last:
            ready += 1
        final, session, last = data, ui, seconds
    if ready < 2 or last != end:
        raise ValueError(f"A690 缺少连续就绪证据，终点 t={end}s")
    print(f"[Adreno {NAMES[mode]}] t={end}s，SMMU={final['id']}，GMU/GPU 路由={final['routes']}，"
          f"GMU 应答={final.get('ack')}，fence={final.get('fence')}，回读={final.get('scratch')}")
    if mode >= 3:
        total = _metal(final, session, trial)
        if directory is not None:
            check_gpu_stop(trial, directory, total, stop_reports)
        return total
