"""Replay Q8B DPU observations from the same committed BootLog slots as check_gpu."""
from dataclasses import dataclass
from pathlib import Path
import re
from typing import Optional

import display_log_decoder
from resident_package_policy import hardware_selectors
from login_diagnostics import _STAMP
from adreno_gpu_log import READY, _hardware, _row as gpu_row
from aqua_motion_check import check_motion, read_pixels
from dpu_vblank_trace import VBlank, report_vblank


_GOP = 0xc6200000  # RadxaQ8BDisplay.cpp supportedVideo()
_IOVAS = (0x10000000, 0x10800000)  # Each 8 MiB slot starts with 2025 4 KiB display pages.
_BOOT_FENCE = 2  # RadxaQ8BAdrenoClient.cpp kBootFence precedes all client jobs.
_PROBE = set("mode ver start hw pitch offer formats".split())
_DIRECT = set("mode rc pipe base frame us wr err ws surf addr fmt ref fence flip copy pin".split())
_STOP = set("mode rc stop base flip copy err pin".split())
_VB_COUNTERS = ("irq", "hw", "us", "work", "done", "repeat", "gaps", "dup", "last")
_MISR_GENERATIONS = (1, 4, 16, 64)  # RadxaQ8BDpu.cpp sampleOutput()
_MISR = re.compile(
    r"generation=(?P<generation>[1-9][0-9]{0,9}) addr=(?P<addr>[0-9a-f]{8}) fp=(?P<fp>[0-9a-f]{8}) "
    r"fence=(?P<fence>[1-9][0-9]{0,9}) ok=(?P<ok>[01]) hw=(?P<hw>[0-9]{1,10}/[0-9]{1,10}) "
    r"ctl=(?P<ctl>[1-9a-f][0-9a-f]{2,7}) crc=(?P<crc>[0-9a-f]{8}) restore=(?P<idle>0|1000000)/(?P=idle)"
    r"(?: shot=(?P<shot>[01]))?\n")


def capture_dpu_stop(trial, log: Path, directory: Path):
    """Retain only same-trial terminal UART reports, including conflicting ones."""
    if type(trial.get("dpu_mode")) is not int or trial["dpu_mode"] not in (2, 3) or not log.is_file():
        return
    prefix = f"Q8B {trial['tag']} [q8b-dpu] ".encode("ascii")
    with log.open("rb") as stream:
        reports = {line.rstrip(b"\r\n") for line in stream if line.startswith(prefix) and b" stop=" in line}
    (directory / "dpu-stop.log").write_bytes(b"\n".join(sorted(reports)) + b"\n")


def _mode(trial):
    if "dpu_export_misr" in trial and (trial["dpu_export_misr"] is not True or trial.get("dpu_mode") not in (2, 3)):
        raise ValueError("DPU 截图采样模式无效")
    args = trial.get("boot_args", "")
    if not isinstance(args, str):
        raise ValueError("DPU 启动参数无效")
    words = args.split()
    keys = [word.partition("=")[0] for word in words]
    if "dpu_mode" not in trial and "q8b-dpu" not in keys:
        return None
    mode, tag = trial.get("dpu_mode"), trial.get("tag")
    if (type(mode) is not int or mode not in (1, 2, 3) or type(trial.get("gpu_mode")) is not int
            or trial["gpu_mode"] != 4 or not isinstance(tag, str) or not re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", tag)):
        raise ValueError("DPU 需要同轮 GPU_MODE=4 试验清单及模式 1、2 或 3")
    physical = trial.get("radio_test") is True and trial.get("radio_hardware") is True
    required = {*hardware_selectors(mode, physical), "q8b-gpu=4", "q8b-metal=2", f"build-tag={tag}",
                "dpu-scanout=0", f"gop-hw-vblank={int(mode == 3)}"}
    if mode == 3 and ("vsync=60" not in words or "offline-legacy-transfer" in keys):
        raise ValueError("DPU 硬件 VBlank 需要 60 Hz 直扫启动参数")
    if len(keys) != len(set(keys)) or not required.issubset(words) or ("fb-gpu" in keys and "fb-gpu=0" not in words):
        raise ValueError("DPU 启动参数重复或与本次显示试验不符")
    return mode


def _fields(match):
    if not match or len(match[0]) > 400 or not match[0].isascii():
        raise ValueError("DPU 快照重复、拼接或过长")
    fields = {}
    for word in match[1].split(" "):
        key, _, value = word.partition("=")
        if not value or key in fields:
            raise ValueError("DPU 字段缺失或重复")
        fields[key] = value
    return fields


def _row(slot, mode):
    rows = slot.count("[q8b-dpu]")
    vblanks = slot.count("[q8b-vb]")
    if not rows and not vblanks:
        return None
    if rows != 1:
        raise ValueError("DPU 快照缺失或重复")
    match = re.search(r"^\[q8b-dpu\] (.+)$", slot, re.M)
    fields = _fields(match)
    expected = _PROBE if mode == 1 else _DIRECT
    if mode in (2, 3) and "stop" in fields:
        expected = _STOP
    if mode == 3:
        expected = expected | ({"vb"} if "stop" in fields else {"pending"})
    needs_vblank = mode == 3 and "stop" not in fields
    if vblanks != int(needs_vblank) or (needs_vblank and not slot.startswith("\n[q8b-vb] ", match.end())):
        raise ValueError("DPU 与硬件 VBlank 快照未在同槽成对记录")
    if fields.keys() != expected or fields["mode"] != str(mode):
        raise ValueError("DPU 实机模式或字段与试验不符")
    if mode in (2, 3) and (fields["rc"], fields["err"], fields["copy"]) != ("0", "0/0/0", "0/0/0"):
        raise ValueError(f"DPU 硬件故障或复制回退 {match[0]}")
    return fields


def _numbers(row, key, count=1, base=10):
    parts = row.get(key, "").split("/")
    pattern = r"[0-9a-f]{1,8}" if base == 16 else r"0|[1-9][0-9]{0,19}"
    limit = 0xffffffffffffffff if key in ("us", "physical") else 0xffffffff
    if len(parts) != count or any(not re.fullmatch(pattern, n) or int(n, base) > limit for n in parts):
        raise ValueError(f"DPU 证据字段 {key} 无效")
    return tuple(int(n, base) for n in parts)


def _vblank(slot, sample, flip):
    row = _fields(re.search(r"^\[q8b-vb\] (.+)$", slot, re.M))
    if row.keys() != {*_VB_COUNTERS, "run", "err"} or row["err"] != "0/0/0/0":
        raise ValueError("DPU 硬件 VBlank 字段缺失或存在中断、超时、取消错误")
    counters = {key: _numbers(row, key)[0] for key in _VB_COUNTERS}
    run, longest = _numbers(row, "run", 2)
    event = VBlank(sample.ticks, bool(flip and flip.pending), run, longest, **counters)
    event.check(sample.frame, flip.count if flip else 0)
    return event


def _misr_samples(messages):
    for line in messages.splitlines(keepends=True):
        if b"DPU MISR" not in line:
            continue
        # Round 107 has an unrelated kernel message immediately before the
        # second sample. Only the complete, newline-terminated suffix is data.
        prefix, _, payload = line.partition(b"[Q8B] DPU MISR ")
        stamp = _STAMP.match(prefix)
        if stamp:
            prefix = prefix[stamp.end():]
        match = _MISR.fullmatch(payload.decode("ascii", errors="replace"))
        if (not match or b"\0" in prefix or b"DPU MISR" in prefix
                or re.search(rb"\[ *[+-]?[0-9]+\.", prefix)):
            raise ValueError("DPU MISR 记录损坏、截断或有歧义")
        row = match.groupdict()
        armed, frame = _numbers(row, "hw", 2)
        if row.pop("ok") == "0":
            kind = "截图" if row["shot"] == "1" else "锁存"
            raise ValueError(f"DPU MISR 第 {row['generation']} 代{kind}采样失败，"
                             f"INTF6={armed}→{frame}，ctl={row['ctl']}")
        del row["hw"]
        # RadxaQ8BDpuMisr::collect discards the partial frame and allows counter wrap.
        elapsed = (frame - armed) & 0xffffffff
        if 0xffffffff in (armed, frame) or not 2 <= elapsed < 0x80000000:
            raise ValueError("DPU MISR 未跨越两个有效硬件帧")
        yield row, armed, frame


def check_misr(messages: bytes, last_generation: Optional[int] = None, *,
               shot_generation: Optional[int] = None, observations=None) -> dict[int, int]:
    """Return stable INTF6 signatures from one decoded direct-scanout RAM trial.

    Supply the final latch count to detect a missing tail of whole pairs.
    Without it, check the uninterrupted sampling schedule through the last pair.
    """
    if not isinstance(messages, bytes):
        raise ValueError("DPU MISR 需要本轮内核消息字节流")
    samples = list(_misr_samples(messages))
    generations = _MISR_GENERATIONS[:len(samples) // 2]
    if last_generation is not None:
        if type(last_generation) is not int or not 0 <= last_generation <= 0xffffffff:
            raise ValueError("DPU MISR 末代计数无效")
        generations = tuple(g for g in _MISR_GENERATIONS if g <= last_generation)
    schedule = [(generation, False) for generation in generations]
    if shot_generation is not None:
        if type(shot_generation) is not int or last_generation is None or not 0 < shot_generation <= last_generation:
            raise ValueError("DPU MISR 截图帧超出锁存范围")
        schedule.append((shot_generation, True))
        schedule.sort()
    if len(schedule) < 2 or len(samples) != 2 * len(schedule):
        raise ValueError("DPU MISR 双采样缺失或重复")

    # RadxaQ8BDpuMisr requires ENABLE and READY. Only programmed bits may echo.
    initial = samples[0][0]
    control = int(initial["ctl"], 16)
    if control & 0x300 != 0x300 or control & ~0x81000301:
        raise ValueError("DPU MISR 控制位异常")
    signatures = {}
    previous_frame = None
    previous_fence = _BOOT_FENCE
    for index, (generation, capture) in enumerate(schedule):
        first, start, finish = samples[2 * index]
        second, restart, end = samples[2 * index + 1]
        marker = str(int(capture)) if shot_generation is not None else None
        if (int(first["generation"]) != generation or first != second or finish != restart
                or first["shot"] != marker):
            raise ValueError(f"DPU MISR 第 {generation} 代双采样中断或不一致")
        # An export may land on a generation already sampled at latch time.
        if generation in signatures:
            prior = samples[2 * index - 1][0]
            if (not capture or {**prior, "shot": "1"} != first
                    or ((start - previous_frame) & 0xffffffff) >= 0x80000000):
                raise ValueError("DPU MISR 同代截图与锁存采样不符")
            previous_frame = end
            continue
        fence, = _numbers(first, "fence")
        fingerprint = int(first["fp"], 16)
        if (int(first["addr"], 16) != _IOVAS[(generation - 1) % 2] or not fingerprint
                or fence <= previous_fence):
            raise ValueError(f"DPU MISR 第 {generation} 代地址、页指纹或生产者 fence 无效")
        # BootLog samples more slowly than the display. Corroborate every
        # generation appearing in both streams, including a static desktop.
        if observations and generation in observations and observations[generation] != (fingerprint, fence):
            raise ValueError(f"DPU MISR 第 {generation} 代与锁存快照不符")
        if previous_frame is not None and not 0 < ((start - previous_frame) & 0xffffffff) < 0x80000000:
            raise ValueError("DPU MISR 跨代硬件帧未前进")
        if first["ctl"] != initial["ctl"] or first["idle"] != initial["idle"]:
            raise ValueError("DPU MISR 控制位或恢复值跨代变化")
        signatures[generation] = int(first["crc"], 16)
        previous_frame, previous_fence = end, fence

    # A zero signature is valid data. Two different values imply at least one nonzero.
    if len(set(signatures.values())) < 2:
        raise ValueError("DPU MISR 缺少两代稳定且不同的像素签名")
    return signatures


@dataclass(frozen=True)
class _Sample:
    seconds: int
    frame: int
    ticks: int
    frequency: int
    path: tuple
    counters: tuple
    pitch: int = 0

    def check_next(self, other):
        elapsed = other.ticks - self.ticks
        frames = other.frame - self.frame
        if (other.path != self.path or other.frequency != self.frequency
                or elapsed <= 0 or frames <= 0
                or abs(elapsed - (other.seconds - self.seconds) * self.frequency) >= self.frequency
                or any(new < old for old, new in zip(self.counters, other.counters))):
            raise ValueError(f"DPU 硬件计帧、时钟或累计计数异常 t={other.seconds}s")
        # The live Q8B HDMI path is 60 Hz. Allow for a frame at each
        # endpoint and fractional 59.94 Hz timing over longer intervals.
        if abs(frames * self.frequency - 60 * elapsed) > 2 * self.frequency + elapsed // 10:
            raise ValueError(f"DPU 硬件刷新率异常 t={other.seconds}s，{frames * self.frequency / elapsed:.3f} Hz")


def _probe(seconds, row, slot):
    # BootLog samples CNTPCT a few rows after radxa_q8b_dpu_status. Slot uptime
    # alone is rounded to seconds and the GOP vsync callback is synthetic.
    times = re.findall(r"^\[timebase\] (.*)$", slot, re.M)
    if len(times) != 1:
        raise ValueError("DPU 缺少唯一的物理计时样本")
    words = times[0].split()
    clock = dict(word.split("=", 1) for word in words)
    frequency, = _numbers(clock, "frequency")
    ticks, = _numbers(clock, "physical")
    version, = _numbers(row, "ver", base=16)
    start, = _numbers(row, "start")
    frame, = _numbers(row, "hw")
    pitch, = _numbers(row, "pitch")
    offers, = _numbers(row, "offer")
    formats = _numbers(row, "formats", 3)
    if (len(words) != len(clock) or not frequency or not ticks or version != 0x80000000
            or not start <= frame < 0xffffffff or (offers and (pitch < display_log_decoder.STRIDE or pitch % 4))
            or (not offers and pitch)):
        raise ValueError("DPU 只读探测的版本、硬件计数、行跨度或时钟无效")
    return _Sample(seconds, frame, ticks, frequency, (version, start), (offers, *formats), pitch)


@dataclass(frozen=True)
class _Ticket:
    surface: int
    fence: int
    done: int


@dataclass(frozen=True)
class _Flip:
    count: int
    ws: int
    jobs: int
    direct: int
    current: _Ticket
    pending: Optional[_Ticket]


def _pending_ticket(row, latched, current):
    if "pending" not in row:
        return None
    address, fingerprint, target, done = _numbers(row, "pending", 4)
    if not any((address, fingerprint, target, done)):
        return None
    if (address != _IOVAS[latched % 2] or not fingerprint
            or not max(_BOOT_FENCE, current.fence) < target <= done or done < current.done):
        raise ValueError("DPU 在途面地址、页指纹或 GPU 完成记录无效")
    return _Ticket(fingerprint, target, done)


def _scanout(seconds, row, ui, gop, slot, *, live=True):
    frame, = _numbers(row, "frame")
    us, = _numbers(row, "us")
    writes, = _numbers(row, "wr")
    if not us or row["pipe"] != "2/6" or frame == 0xffffffff:
        raise ValueError("DPU VIG2/INTF6、帧计数或采样时钟无效")
    sample = _Sample(seconds, frame, us, 1000000, (2, 6), (writes,))

    # Compare the three ordered-page fingerprints (selected IOSurface, SMMU
    # readback, GPU import). The producer compares actual pages under its lock.
    issued, latched = _numbers(row, "flip", 2)
    pins, releases = _numbers(row, "pin", 2)
    base, = _numbers(row, "base", base=16)
    direct = _numbers(gop, "direct")[0] if live or "direct" in gop else 0
    selected, mapped = _numbers(row, "surf", 2)
    reference, = _numbers(row, "ref")
    address, = _numbers(row, "addr", base=16)
    fmt, = _numbers(row, "fmt", base=16)
    target, done = _numbers(row, "fence", 2)
    ws, = _numbers(row, "ws")
    current = _Ticket(selected, target, done)
    pending = _pending_ticket(row, latched, current)
    # Older synchronous trials included MISR writes. The VBlank counter
    # covers only the VIG2 address and CTL2 flush for each submission.
    vblank = "pending" in row
    if vblank and writes != 2 * issued:
        raise ValueError("DPU VIG2/CTL2 写入与提交计数不符")
    if (issued != latched + int(pending is not None) or writes < 2 * issued
            or pins != issued or releases != max(0, latched - 1) or direct > latched):
        raise ValueError("DPU 提交、锁存、引用回收或复制计数异常")
    # A shadow read can show the new VIG2 address before the IRQ confirms it.
    if base != (address if latched else _GOP) and (not pending or base != _IOVAS[latched % 2]):
        raise ValueError("DPU 硬件取数地址与当前面或在途面不符")
    if not latched:
        if any((selected, mapped, reference, address, fmt, target, done, ws)) or (not issued and writes):
            raise ValueError("DPU 首次锁存前已有扫描记录")
        if not pending:
            return sample, None
    elif not selected or selected != mapped or selected != reference or fmt != 0x42475241:
        raise ValueError("DPU 选中面、GPU 引用、BGRA 格式与硬件取数地址不符")
    elif address != _IOVAS[(latched - 1) % 2]:
        raise ValueError("DPU 锁存计数与双缓冲地址交替不符")
    elif ws <= 1 or not _BOOT_FENCE < target <= done:
        raise ValueError("DPU 缺少当前面的生产者或 GPU 完成记录")
    elif vblank and target < _BOOT_FENCE + latched:
        raise ValueError("DPU 锁存计数超过可用的 GPU 写入记录")
    if not live:
        # WindowServer and the GPU can already have exited during teardown.
        return sample, _Flip(latched, ws, 0, direct, current, pending)
    gpu = gpu_row(slot)
    if (gpu.get("mode") != "4" or gpu.get("stage") != str(READY[4]) or gpu.get("rc") != "0"
            or gpu.get("err") != "0/0/0"):
        raise ValueError("DPU 缺少同槽原生 GPU 就绪证据")
    _hardware(4, gpu)
    owner, jobs = _numbers(gpu, "ws", 2)
    submitted, completed = _numbers(gpu, "jobs", 2)
    surfaces, = _numbers(gop, "surface")
    retired, = _numbers(gop, "retire")
    if (owner <= 1 or (latched and ws != owner) or str(owner) != ui.get("ws") or str(owner) != gop.get("ws")
            or ui.get("render") != "0" or gop.get("stage") != "10" or surfaces < direct
            or (direct > 1 and not retired)):
        raise ValueError("DPU 缺少同一 WindowServer 的 IOSurface 和完成回调")
    if (not 0 < jobs <= completed <= submitted or (pending or current).done > completed + _BOOT_FENCE
            or (vblank and jobs < issued)):
        raise ValueError("DPU 所选 IOSurface 缺少匹配的 GPU 硬件完成记录")
    return sample, _Flip(latched, owner, jobs, direct, current, pending)


def _check_progress(before, after, frames, *, live, vblank):
    # BootLog samples GOP before DPU. A flip may latch between these reads.
    flips = after.count - before.count
    if ((live and (after.ws != before.ws or after.direct < before.count or after.jobs < before.jobs))
            or not 0 <= flips <= frames + int(before.pending is not None)
            or after.current.fence < before.current.fence or after.current.done < before.current.done):
        raise ValueError("DPU 会话、锁存或 GPU 计数不连续")
    # Every accepted surface consumes a distinct, increasing producer fence,
    # even when several generations fit between two BootLog samples.
    required = flips if vblank else min(flips, 1)
    if after.current.fence - before.current.fence < required:
        raise ValueError("DPU 新提交复用了旧的 GPU 写入记录")
    if not flips and (after.current.surface != before.current.surface or after.current.fence != before.current.fence
                      or (vblank and after.current.done != before.current.done)):
        raise ValueError("DPU 未锁存新帧却变更了扫描面")
    if not before.pending:
        return
    if flips <= 1:
        observed = after.current if flips else after.pending
        if observed != before.pending:
            raise ValueError("DPU 在途面与后续锁存的页指纹或 GPU 完成记录不符")
    elif after.current.fence - before.pending.fence < flips - 1 or after.current.done < before.pending.done:
        raise ValueError("DPU 经过在途面后复用了旧的 GPU 写入记录")


def _uart_stop(tag, path, mode):
    if not path.exists():
        return None
    if not path.is_file() or path.stat().st_size > 512:
        raise ValueError("DPU 串口关机回执无效")
    lines = [line for line in path.read_text(encoding="ascii").splitlines() if line]
    if not lines:
        return None
    prefix = f"Q8B {tag} "
    if len(lines) != 1 or not lines[0].startswith(prefix + "[q8b-dpu] "):
        raise ValueError("DPU 串口关机回执重复或与试验标签不符")
    return _row(lines[0][len(prefix):], mode)


def _check_stop(tag, directory, reports, last_count, *, mode, vblank):
    # PSCI may preempt either writer. Repeated terminal snapshots must
    # describe one immutable state, even when both transports succeeded.
    if directory is not None:
        report = _uart_stop(tag, directory / "dpu-stop.log", mode)
        if report:
            reports.append(report)
    if not reports or any(row != reports[0] for row in reports):
        raise ValueError("DPU 缺少关机回执或串口与 BootLog 记录不一致")
    row = reports[0]
    base, = _numbers(row, "base", base=16)
    issued, latched = _numbers(row, "flip", 2)
    if (row.get("stop") != "1" or base != _GOP or issued != latched
            or issued < last_count or _numbers(row, "pin", 2) != (issued, issued)):
        raise ValueError("DPU 未恢复原扫描地址、排空提交并回收全部引用")
    if mode == 3:
        vblank.check_stop(_numbers(row, "vb", 5), latched)
    return latched


def check_dpu(trial, slots, end, *, directory=None, messages=None, export_generation=None):
    """Call after check_gpu with a fresh display_log_decoder._slots iterator and the same cutoff.

    Return None for a historical CPU trial, 1 for read-only observation, 2 for
    synchronous direct scanout or 3 for INTF6 VBlank-driven direct scanout.
    _slots has checked each committed slot header and tag. samples() sets
    end at the last live observation before the orderly shutdown.
    """
    mode = _mode(trial)
    if ("motion_test" in trial and (trial["motion_test"] is not True or mode not in (2, 3))
            or "motion_report" in trial and (trial["motion_report"] is not True or not trial.get("motion_test"))
            or "motion_seconds" in trial and (trial["motion_seconds"] != 26 or not trial.get("motion_report"))):
        raise ValueError("动画试验清单与 DPU 模式不符")
    if mode is None:
        if any("[q8b-dpu]" in slot or "[q8b-vb]" in slot for _, _, _, slot in slots):
            raise ValueError("试验清单缺少 DPU 模式")
        return None

    previous_time = -1
    first = last = first_flip = last_flip = None
    previous_flip = previous_sample = latest_vblank = None
    vblanks = []
    pixels = []
    sync_samples = []
    stop_reports = []
    observations = {}
    last_count = 0
    for seconds, ui, gop, slot in slots:
        if seconds <= previous_time or "\n#slot " in slot or slot.partition("\n")[0].count(" tag=") > 1:
            raise ValueError("DPU 快照重复或时间回退")
        previous_time = seconds
        if "[q8b-px]" in slot:
            if mode != 3 or not trial.get("motion_report"):
                raise ValueError("试验清单缺少 INTF6 动画采样声明")
            pixels.extend(read_pixels(slot))
        row = _row(slot, mode)
        live = seconds <= end
        if mode in (2, 3) and gop:
            if (gop.get("cpu") != "0/0" or gop.get("copy") != "0"
                    or gop.get("fail") != "0" or gop.get("status") != "0"):
                raise ValueError(f"DPU 出现 GOP 复制或传输错误 t={seconds}s")
            if not live and "direct" in gop:
                last_count = max(last_count, _numbers(gop, "direct")[0])
        if not row:
            if first and live:
                raise ValueError(f"DPU 就绪记录中断 t={seconds}s")
            continue
        if "stop" in row:
            if live:
                raise ValueError("DPU 关机回执早于图形观测结束")
            stop_reports.append(row)
            continue
        if not live:
            if stop_reports:
                raise ValueError("DPU 关机回执后仍有运行快照")
            if mode == 2:
                issued, latched = _numbers(row, "flip", 2)
                if issued != latched or latched < last_count:
                    raise ValueError("DPU 关机阶段提交或锁存计数异常")
                last_count = latched
            if mode != 3:
                continue
        if mode == 1:
            sample = _probe(seconds, row, slot)
        else:
            sample, flip = _scanout(seconds, row, ui, gop, slot, live=live)
            if previous_flip:
                if not flip:
                    raise ValueError("DPU 已锁存的扫描面丢失")
                _check_progress(previous_flip, flip, sample.frame - previous_sample.frame,
                                live=live, vblank=mode == 3)
            previous_flip, previous_sample = flip, sample
            if mode == 3:
                event = _vblank(slot, sample, flip)
                if latest_vblank and (live or event != latest_vblank):
                    latest_vblank.check_next(event)
                latest_vblank = event
                if live:
                    vblanks.append(event)
            if flip:
                if live and mode == 2 and trial.get("motion_report"):
                    sync_samples.append((sample.ticks, sample.frame, flip.count))
                if flip.count:
                    observations[flip.count] = (flip.current.surface, flip.current.fence)
                    if live:
                        first_flip = first_flip or flip
                        last_flip = flip
                if flip.pending:
                    observations[flip.count + 1] = (flip.pending.surface, flip.pending.fence)
                last_count = max(last_count, flip.count + int(flip.pending is not None))
            if not live:
                continue
        if last:
            last.check_next(sample)
        last = sample
        first = first or sample

    if not last or last.seconds != end or first == last:
        raise ValueError("DPU 缺少连续的同轮硬件计帧证据")
    first.check_next(last)
    hz = (last.frame - first.frame) * last.frequency / (last.ticks - first.ticks)
    if mode == 1:
        offers, bgra, compressed, half = last.counters
        if not offers or not (bgra + compressed + half):
            raise ValueError("DPU 探测缺少实际 IOSurface 观测")
        result = f"只读探测，行跨度={last.pitch}，提交={offers}，BGRA/&BGA/RGhA={bgra}/{compressed}/{half}"
    else:
        if (not last_flip or last_flip.count <= first_flip.count
                or last_flip.current.fence <= first_flip.current.fence or last_flip.jobs <= first_flip.jobs):
            raise ValueError("DPU 缺少新的 WindowServer 硬件完成或锁存证据")
        count = _check_stop(trial["tag"], directory, stop_reports, last_count, mode=mode, vblank=latest_vblank)
        if messages is not None or trial.get("dpu_export_misr"):
            shot = export_generation if trial.get("dpu_export_misr") else None
            if trial.get("dpu_export_misr") and shot is None:
                raise ValueError("DPU MISR 缺少截图帧号")
            signatures = check_misr(messages, count, shot_generation=shot, observations=observations)
            pairs = " ".join(f"{n}={crc:08x}" for n, crc in signatures.items())
            print(f"[DPU MISR] INTF6 双采样 {pairs}" + (f"，截图帧={shot}" if shot else ""))
        if mode == 3:
            report_vblank(vblanks)
        if trial.get("motion_test"):
            check_motion(trial, messages, pixels, observations, vblanks, sync_samples)
        result = f"BGRA 直扫，运行末槽={last_flip.count}，终态锁存={count}，引用已回收"
    print(f"[DPU Scanout] {result}，硬件帧={first.frame}→{last.frame}，实测刷新率={hz:.3f} Hz")
    return mode
