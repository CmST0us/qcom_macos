"""Measure the signed RAM-only Aqua animation against physical video frames."""
from dataclasses import dataclass
from itertools import pairwise
import re
from statistics import median


_REPORT = re.compile(
    rb"\[Q8B\] motion pid=([1-9]\d{0,4}) begin=(\d{1,12}) end=(\d{1,12}) cpu=(\d{1,12}) "
    rb"samples=(\d{1,4})/(\d{1,4})/(\d{1,4}) at=(\d{1,12})/(\d{1,12})/(\d{1,12})(?: span=(26))?\n")
_PIXEL = re.compile(
    r"\[q8b-px\] (\d{1,10}) (\d{1,12}) ([0-9a-f]{8}) (\d{1,10}) (\d{1,10}) (\d{1,10})"
    r"(?: (\d{1,12}(?:/\d{1,12}){5}))?")


@dataclass(frozen=True)
class Pixel:
    frame: int
    us: int
    signature: str
    generation: int
    fence: int
    shown: int
    times: tuple = ()


def read_motion(messages, seconds=24):
    starts = list(re.finditer(rb"exec: pid ([1-9]\d{0,4}) QcomMacosMotion\n", messages))
    exits = list(re.finditer(rb"exit: pid ([1-9]\d{0,4}) QcomMacosMotion status ([^\n]+)\n", messages))
    reports = _REPORT.findall(messages)
    if (len(starts) != 1 or len(exits) != 1 or len(reports) != 1
            or starts[0].end() > exits[0].start() or exits[0].groups() != (starts[0][1], b"0")
            or messages.count(b"[Q8B] motion pid=") != 1 or reports[0][0] != starts[0][1]):
        raise ValueError("缺少同一 PID 的全屏动画起止记录或进程未正常完成")
    if type(seconds) is not int or seconds != int(reports[0][-1] or 24):
        raise ValueError("动画时长与本轮试验清单不符")
    pid, begin, end, cpu, *data = map(int, reports[0][:-1])
    elapsed = end - begin
    pixels, times = data[:3], data[3:]
    if (pid <= 1 or not begin or not (seconds - 1) * 1_000_000 <= elapsed < (seconds + 4) * 1_000_000
            or not 0 < cpu <= 8 * elapsed or not 0 < pixels[0] < pixels[1] < pixels[2] <= seconds * 240
            or not begin < times[0] < times[1] < times[2] < end
            or any(t < begin + i * seconds * 250_000 for i, t in enumerate(times, 1))):
        raise ValueError("动画时长、采样时间或位移无效")
    print(f"[Aqua 动画] pid={pid} 时段={begin/1e6:.6f}–{end/1e6:.6f} 秒，"
          f"测试程序 CPU={cpu/1000:.3f} ms，位移={pixels} px")
    return begin, end


def read_pixels(slot):
    for line in slot.splitlines():
        if "[q8b-px]" not in line:
            continue
        match = _PIXEL.fullmatch(line)
        if not match:
            raise ValueError("INTF6 像素记录损坏")
        frame, us, signature, generation, fence, shown, stamps = match.groups()
        times = tuple(map(int, stamps.split("/"))) if stamps else ()
        yield Pixel(int(frame), int(us), signature, int(generation), int(fence), int(shown), times)


def check_stream(messages, pixels, observations, vblanks):
    opened = re.findall(rb"\[Q8B\] stream begin hw=(\d+) ctl=81000101 idle=(0|1000000)\n", messages)
    closed = re.findall(rb"\[Q8B\] stream end hw=(\d+) samples=(\d+) missing=0 restore=(0|1000000)/\3\n", messages)
    if (len(opened) != 1 or len(closed) != 1 or messages.count(b"[Q8B] stream ") != 2
            or messages.find(b"[Q8B] stream begin ") > messages.find(b"[Q8B] stream end ")
            or opened[0][1] != closed[0][2] or not pixels or int(closed[0][1]) != len(pixels)):
        raise ValueError("缺少完整的 INTF6 连续采样或采样器未归还")
    if pixels[0].frame != int(opened[0][0]) + 3 or pixels[-1].frame != int(closed[0][0]):
        raise ValueError("INTF6 连续采样范围不完整")
    irq = {event.hw: event for event in vblanks}
    matched = 0
    for point in pixels:
        if not 0 < point.shown < point.frame or not point.generation or point.fence <= 2:
            raise ValueError("INTF6 缺少已确认的上一帧")
        if point.generation in observations and point.fence != observations[point.generation][1]:
            raise ValueError("INTF6 采样与同代 GPU 写入不匹配")
        event = irq.get(point.frame)
        if event:
            # The scan can precede the work-loop receipt by one generation.
            pending = (event.pending and point.times and not point.times[-1]
                       and point.generation in observations and event.done + 1 == point.generation)
            if event.us != point.us or (event.done - point.generation not in (0, 1) and not pending):
                raise ValueError("INTF6 采样与 VBlank 锁存记录不一致")
            matched += 1
    if len(pixels) > 600 and matched < 2:
        raise ValueError("INTF6 采样缺少交叉验证的 VBlank")
    for a, b in pairwise(pixels):
        if (b.frame != a.frame + 1 or b.us <= a.us or b.generation - a.generation not in (0, 1)
                or abs((b.us - a.us) * 60 - 1_000_000) > 500_000):
            raise ValueError("INTF6 采样跨帧或时钟回退")
        if b.generation == a.generation:
            if b.fence != a.fence or b.shown != a.shown or b.signature != a.signature:
                raise ValueError("INTF6 同代重复帧重用了其他写入")
        elif b.fence <= a.fence or b.shown != a.frame:
            raise ValueError("INTF6 新帧缺少新 fence 或对应锁存边沿")


def report_pixels(pixels, begin, end, *, label="像素", prior=()):
    # Use every complete IRQ-to-IRQ interval in the application window.
    # The test pattern traverses a non-looping strip with absolute column IDs.
    if not pixels or pixels[0].us > begin or pixels[-1].us < end:
        raise ValueError("INTF6 采样缺少动画起止边沿")
    selected = [p for p in pixels if begin <= p.us <= end]
    if len(selected) < 2:
        raise ValueError("INTF6 动画区间缺少采样")
    first, last = selected[0], selected[-1]
    elapsed = last.us - first.us
    periods = last.frame - first.frame
    if (periods != len(selected) - 1 or end - begin - elapsed > 50_000
            or abs(periods * 1_000_000 - 60 * elapsed) > elapsed // 10):
        raise ValueError("动画物理帧计数与硬件中断时钟不符")
    seen = set(prior)
    seen.add(first.signature)
    changes = run = longest = best_end = 0
    for index, (old, point) in enumerate(pairwise(selected), 1):
        if point.generation == old.generation or point.signature in seen:
            run = 0
            continue
        seen.add(point.signature)
        changes += 1
        run += 1
        if run > longest:
            longest = run
            best_end = index
    # Even a small cycling palette changes every interrupt. The absolute
    # column chart must produce at least one distinct output per second.
    if changes < max(2, elapsed // 1_000_000):
        raise ValueError("动画缺少独立的新输出画面")
    print(f"[Scanout {label}] INTF6={first.frame}→{last.frame}，时长={elapsed/1e6:.6f} 秒，"
          f"锁存={last.generation-first.generation}，新签名={changes}/{periods}，"
          f"重复={periods-changes}，实际新画面={changes*1e6/elapsed:.3f} FPS，最长连续={longest} 帧")
    if longest >= 600 and longest < periods:
        start, stop = selected[best_end-longest], selected[best_end]
        span = stop.us - start.us
        print(f"[Scanout {label}] 最长连续段 INTF6={start.frame}→{stop.frame}，"
              f"{span/1e6:.6f} 秒，{longest*1e6/span:.3f} FPS")
    return changes, periods, longest


def report_timings(pixels):
    # The worker can retire an image while it is scanned a second time.
    # Charge that delay to its first visible edge, exactly once.
    stages = []
    offered_count = 0
    edge = None
    missed = []
    delays = []
    if not pixels[0].times:
        raise ValueError("缺少初始帧提交时间")
    for previous, current in pairwise(pixels):
        if not current.times:
            raise ValueError("缺少逐帧提交时间")
        write, completed, offered, acquired, armed, returned = current.times
        if previous.generation == current.generation:
            missed.append(previous.us)
            if (previous.times[:5] != current.times[:5]
                    or previous.times[-1] and previous.times[-1] != returned):
                raise ValueError("同代画面提交时间不一致")
            if previous.times[-1] or not returned:
                continue
            if not previous.us <= returned <= current.us:
                raise ValueError("迟到归还时间与前后边沿不符")
            if edge is None:
                continue
        else:
            offered_count += 1
            delays.extend(write - stamp for stamp in missed)
            missed.clear()
            edge = previous.us
            if not (0 < write <= completed <= acquired <= armed <= edge
                    and 0 < offered <= acquired and (not returned or edge <= returned <= current.us)):
                raise ValueError("逐帧 GPU、DPU 和归还时间顺序错误")
        if returned:
            stages.append((completed - write, acquired - offered, armed - acquired,
                           edge - armed, returned - edge))
    if not stages:
        raise ValueError("动画没有完整的提交和归还时间")
    names = ("GPU 写入至完成", "呈现至取得租约", "映射至提交", "提交至锁存", "锁存至归还")
    summary = "，".join(f"{name}={median(values):g}/{max(values)}" for name, values in zip(names, zip(*stages)))
    print(f"[Scanout 时序] 同代完整记录={len(stages)}，窗内未观测到归还={offered_count-len(stages)}，"
          f"中位/最大值 µs，{summary}")
    if delays:
        print(f"[Scanout 时序] 重复扫描后可配对的刷新点={len(delays)}，下一笔 GPU 写入晚于刷新点="
              f"{sum(delta > 0 for delta in delays)}，写入减刷新时间={min(delays)}…{max(delays)} µs")


def check_motion(trial, messages, pixels, observations, vblanks, sync_samples):
    if not trial.get("motion_report"):
        # The first RAM trials predate both the boot-bound report and the
        # pixel stream. Never silently downgrade a capture with new evidence.
        if pixels or messages and (b"[Q8B] motion pid=" in messages or b"[Q8B] stream " in messages):
            raise ValueError("动画试验清单未声明本次采样")
        print("[Aqua 动画] 早期试验缺少动画时间窗，仅核验桌面及硬件锁存")
        return
    seconds = trial.get("motion_seconds", 24)
    begin, end = read_motion(messages or b"", seconds)
    if trial["dpu_mode"] == 3:
        check_stream(messages, pixels, observations, vblanks)
        result = report_pixels(pixels, begin, end)
        if seconds == 24:
            if any(p.times for p in pixels):
                report_timings([p for p in pixels if begin <= p.us <= end])
            return result
        # Fix the window before inspecting pixel contents. Allow the CA
        # start callback to propagate, then take exactly 1440 scan periods.
        steady = [p for p in pixels if begin + 1_000_000 <= p.us <= end][:1441]
        if len(steady) != 1441:
            raise ValueError("缺少预热后完整的 1440 个刷新间隔")
        report_timings(steady)
        prior = (p.signature for p in pixels if begin <= p.us < steady[0].us)
        result = report_pixels(steady, steady[0].us, steady[-1].us, label="稳态像素", prior=prior)
        elapsed = steady[-1].us - steady[0].us
        full = result[0] == 1440 and abs(1440 * 1_000_000 / elapsed - 60) < 0.01
        print("[Scanout 1080p60] 固定 24 秒窗口逐刷新新画面" + ("达标" if full else "未达标"))
        return result

    # Synchronous trials lack per-frame IRQ data. Use only the DPU readings
    # inside the same process window, spanning both halves of the animation.
    if seconds == 26:
        begin += 1_000_000
        end = begin + 24_000_000
    samples = [row for row in sync_samples if begin <= row[0] <= end]
    if len(samples) < 2 or samples[-1][0] - samples[0][0] < (end - begin) // 2:
        raise ValueError("同步直扫缺少足够的动画区间快照")
    (start, first, old), (stop, last, new) = samples[0], samples[-1]
    if not 0 < new - old <= last - first:
        raise ValueError("同步直扫动画区间锁存计数异常")
    print(f"[VBlank 同步] INTF6={first}→{last}，时长={(stop-start)/1e6:.6f} 秒，"
          f"锁存={new-old}/{last-first}，快照估计={(new-old)*1e6/(stop-start):.3f} FPS")
