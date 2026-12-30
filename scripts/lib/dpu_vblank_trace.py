"""Relate INTF6 interrupt snapshots to confirmed DPU flips in one RAM trial."""
from dataclasses import dataclass
from itertools import combinations


@dataclass(frozen=True)
class VBlank:
    sample_us: int  # DPU status read, distinct from the last IRQ timestamp.
    pending: bool
    run: int
    longest: int
    irq: int
    hw: int
    us: int
    work: int
    done: int
    repeat: int
    gaps: int
    dup: int
    last: int

    def check(self, frame, latched):
        # An edge can race both the frame counter read and the status clock.
        # Allow endpoint skew, but require the two clocks to describe the same
        # physical frames even when an interrupt was delayed.
        age = self.sample_us - self.us
        lag = frame - self.hw
        if (not self.us or not 0 < self.hw < 0xffffffff or lag < -1 or age < -20_000
                or abs(lag * 1_000_000 - 60 * age) > 2_000_000 + abs(age) // 10):
            raise ValueError("DPU VBlank 中断时间或硬件帧号与同槽采样不符")
        # The ISR counts all VSYNCs, including duplicates. Only distinct
        # physical frames can be used for new latches.
        edges = self.irq - self.dup
        first_hw = self.hw - (edges - 1 + self.gaps)
        if (edges <= 0 or first_hw < 0 or self.done != latched or self.done > edges
                or not self.done <= self.work <= self.irq):
            raise ValueError("DPU VBlank 中断、工作循环与锁存计数不符")
        if not self.done:
            if self.run or self.longest or self.last or self.repeat:
                raise ValueError("DPU VBlank 首次锁存前已有呈现记录")
            return
        # A previous, longer streak cannot share latches with the current one.
        if (not 0 < self.run <= self.longest <= self.done
                or (self.longest > self.run and self.longest + self.run > self.done)
                or not first_hw + self.done - 1 <= self.last <= self.hw):
            raise ValueError("DPU VBlank 连续锁存或末次锁存帧号无效")

    def check_next(self, other):
        interrupts = other.irq - self.irq
        gaps = other.gaps - self.gaps
        duplicates = other.dup - self.dup
        flips = other.done - self.done
        work = other.work - self.work
        # A pending flip can consume the previous sample's IRQ after the
        # snapshot lock is released. Only one such request can be in flight.
        carry = int(self.pending)
        if (interrupts <= 0 or other.us <= self.us or other.hw <= self.hw
                or gaps < 0 or not 0 <= duplicates < interrupts
                or other.hw - self.hw != interrupts - duplicates + gaps
                or not 0 <= flips <= work <= interrupts + carry or other.repeat < self.repeat
                or flips > interrupts - duplicates + carry
                or (flips and other.last < self.hw + flips - carry)):
            raise ValueError("DPU VBlank 中断、硬件帧或累计计数不连续")
        # Re-presenting a pinned surface leaves the last latch and its streak
        # intact. A gap between two latches starts the next run at one.
        span = other.last - self.last
        if not flips:
            if span or (other.run, other.longest) != (self.run, self.longest):
                raise ValueError("DPU VBlank 未锁存新帧却变更了连续锁存记录")
        elif self.done and span == flips:
            if other.run != self.run + flips or other.longest != max(self.longest, other.run):
                raise ValueError("DPU VBlank 连续物理帧锁存记录不符")
        elif (span < flips or other.run > flips or other.longest < self.longest
              or other.longest > max(self.longest, self.run + flips - other.run, other.run)):
            raise ValueError("DPU VBlank 锁存帧间隔或历史最长记录异常")

    def check_stop(self, counters, latched):
        irq, done, repeat, errors, disabled = counters
        if (errors or disabled != 1 or irq < self.irq or repeat < self.repeat
                or done != latched or not self.done <= done <= irq - self.dup
                or done - self.done > irq - self.irq + int(self.pending)):
            raise ValueError("DPU VBlank 关机计数、错误或中断停用状态异常")


def report_vblank(samples):
    """Time confirmed latches on the IRQ clock, independently of status reads."""
    first, last = samples[0], samples[-1]
    hz = (last.irq - first.irq) * 1_000_000 / (last.us - first.us)
    print(f"[DPU VBlank] 实测 IRQ={hz:.3f} Hz，irq={last.irq} work={last.work} done={last.done} "
          f"repeat={last.repeat} gaps={last.gaps} dup={last.dup}，最长连续锁存={last.longest} 帧，"
          "独立画面变化需逐帧像素证据")
    # Only an already completed latch on the recorded edge has a known time.
    # Older captures may have replaced an edge timestamp on duplicate IRQs.
    edges = [s for s in samples if s.done and s.last == s.hw and not s.dup]
    best = None
    for start, end in combinations(edges, 2):
        periods = end.hw - start.hw
        elapsed = end.us - start.us
        # Allow microsecond ISR jitter at 10 s, never a missing refresh period.
        if periods < 600 or elapsed < 10_000_000 - 50:
            continue
        count = end.done - start.done
        # A confirmed start edge is already counted. No pending completion
        # can add another latch on it or compensate for a missed interrupt.
        if not 0 < count <= periods - (end.gaps - start.gaps):
            continue
        # Rank by physical coverage, then duration in frames, not IRQ jitter.
        rank = count / periods, periods
        if best is None or rank > best[0]:
            best = rank, start, end, count, elapsed
    if best:
        (coverage, periods), start, end, count, elapsed = best
        if count == periods:
            category, label = "逐刷新连续锁存", "实测锁存"
        else:
            category, label = f"间断锁存（{periods - count} 次刷新未新增锁存）", "平均锁存"
        print(f"[DPU VBlank] 跨至少 600 个刷新间隔的最佳区间为{category}，IRQ 边沿间隔={elapsed / 1_000_000:.6f} 秒，"
              f"INTF6={start.hw}→{end.hw}，新增锁存/物理帧={count}/{periods}，"
              f"{label}={count * 1_000_000 / elapsed:.3f} FPS，锁存覆盖率={coverage:.3%}")
    elif last.sample_us - first.sample_us < 10_000_000:
        print("[DPU VBlank] 运行采样不足 10 秒，缺少持续锁存速率窗口")
        return
    else:
        print("[DPU VBlank] 未找到两端均确认锁存且跨至少 600 个物理刷新间隔（约 10 秒）的 IRQ 区间")

    # Retain the independently selected status estimate for older replays.
    snapshot = None
    for start, end in combinations(samples, 2):
        elapsed = end.sample_us - start.sample_us
        if elapsed < 10_000_000:
            continue
        count = end.done - start.done
        rate = count * 1_000_000 / elapsed
        if snapshot is None or rate > snapshot[0]:
            snapshot = rate, start, end, count
    if snapshot:
        rate, start, end, count = snapshot
        print(f"[DPU VBlank] 仅供对照，采样偏差可使数值高于刷新率（至少 10 秒，快照估算）={rate:.3f} FPS，"
              f"采样 {start.sample_us / 1_000_000:.6f}–{end.sample_us / 1_000_000:.6f} 秒，新增锁存={count} 帧")
