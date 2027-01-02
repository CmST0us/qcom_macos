"""Cross-check native activation crashes without exporting registers or code."""
from collections import defaultdict
from dataclasses import dataclass
import hashlib
import re
import struct
from typing import Optional

from display_log_decoder import _slots
from firmware_clock import clock_argument
from persistent_signin_check import persistent_login


# 26C5035r arm64e. Two calls share _main.cold.8, so the trap alone is ambiguous.
# The older BootLog format captured 32 bytes around PC instead of the image UUID.
# LC_UUID for arm64e, selected by architecture from the universal executable.
IMAGE_UUID = "828906ff-d325-3bc9-9f28-0b3a8fd7af5b"
WINDOW_SHA256 = "afd76b28435f292c23ab70fb2892ba9495e33b152ed96d6c7780d6e889de3992"
TRAP_OFFSET = 0x5A404
CALLER_DELTA = 0x2D1C0
BRK_ESR = 0xF2000001
_NAME = r"mobileactivationd?"
_PID = r"([1-9][0-9]{0,9})"
_HEX = r"([0-9a-f]{1,16})"
# An earlier printk may have omitted its newline. Match the trailing record,
# including XNU's 16-character process name, but never a similar process.
_LIFETIME = re.compile(rf"(exec|exit): pid {_PID} {_NAME}( .*)?$")
_EXCEPTION = re.compile(
    rf"sheng-exc: {_NAME}\[{_PID}\] exception type=0x{_HEX} code=0x{_HEX} subcode=0x{_HEX}$")
_CONTEXT = re.compile(
    rf"sheng-exc: pc=0x{_HEX}(?: lr=0x[0-9a-f]+ sp=0x[0-9a-f]+ far=0x[0-9a-f]+)? "
    rf"esr=0x{_HEX}(?: image-uuid=([0-9a-fA-F-]{{36}}))?$")
_INSTRUCTIONS = re.compile(r"sheng-exc: insn@pc-16((?: [0-9a-f]{8}){4} \|(?: [0-9a-f]{8}){4})$")
_RETURN = re.compile(rf"sheng-ubt sheng-exc: #0 fp=0x[0-9a-f]+ ret=0x{_HEX}$")
_SLOT = re.compile(
    rf"^\[exc ([0-9]{{1,10}})\] {_NAME}\[{_PID}\] t([0-9]{{1,3}}) pc {_HEX} "
    rf"lr [0-9a-f]+ far [0-9a-f]+ esr {_HEX} \|((?: [0-9a-f]{{1,16}}){{0,12}})$", re.M)
_ENABLED = "[Q8B] activation-report enabled"
_REPORT = re.compile(rf"\[Q8B\] activation-report pid={_PID} category=([123])$")
_SCAN = re.compile(r"\[Q8B\] activation-scan files=(\d{1,3}) read=(\d{1,3}) errors=(\d{1,3}) matched=\d{1,3}$", re.M)

# Numeric printk records from board/package/QcomMacosBootLogSummary.h.
_BOOTLOG = "[Q8B] bootlog"
_UINT = r"(0|[1-9][0-9]{0,9})"
_SUMMARY = re.compile(rf" status={_UINT} events={_UINT} count={_UINT} "
                      rf"hardware={_UINT} activation={_UINT} factory={_UINT}")
_OBSERVATION = re.compile(rf" pid={_PID} category=([123])(?: detail={_UINT})?")
_OIC, _OIC_UCRT, _REDACTED, _SEPARATE_SEP = 1, 2, 4, 8
_SEP_BEFORE, _SEP_AFTER = 16, 32
_LOG_STATUS = ("成功", "工具失败", "超限", "数据无效", "超时")
_LOG_CAPACITY = 16
_LOG_MAX_EVENTS = 2048
# Use the target XNU's limits even when replaying on a different host.
_PID_MAX = 99999
_ELAST = 107


def uses_trial_clock(trial):
    return trial.get("activation_reports") or trial.get("login_trace")


def handoff_arguments(trial, lines):
    """Reconstruct the sole dynamic argument from the independent EFI clock reading."""
    arguments = trial["boot_args"]
    words = arguments.split()
    keys = [word.partition("=")[0] for word in words]
    login = trial.get("login_trace")
    signin = persistent_login(trial)
    if login and (trial.get("activation_reports") or "exc-name" in keys or "boot-ui-focus3" in keys):
        raise ValueError("登录试验与其他诊断模式冲突")
    if not login and "q8b-login-trace" in keys:
        raise ValueError("登录采样参数与试验清单不符")

    # Early activation manifests carried exc-name before EFI clock sampling existed.
    clocks = [line for line in lines if line.startswith("Q8B RTC:")]
    if not uses_trial_clock(trial):
        if clocks:
            raise ValueError("历史清单与固件时钟记录不符")
        return arguments
    expected = "q8b-login-trace=1" if login else "exc-name=mobileactivationd"
    if (len(clocks) != 1 or (not signin and (expected not in words or "q8b-ram=1" not in words))
            or "q8b-rtc" in keys or len(keys) != len(set(keys)) or len(arguments) > 990):
        raise ValueError("Q8B RTC 记录与试验配置不符")
    return arguments + clock_argument(clocks[0])


@dataclass(frozen=True)
class ExceptionSite:
    kind: int
    pc: int
    esr: int
    caller: Optional[int]
    known_image: bool = False


@dataclass
class ActivationTrace:
    starts: int = 0
    traps: int = 0
    paired: int = 0
    brk: int = 0
    oic_site: int = 0
    sep_unavailable: bool = False
    reports: int = 0
    oic_messages: int = 0
    sep_messages: int = 0


def _exception(lines, index, header):
    kind, code, pc = (int(value, 16) for value in header.groups()[1:])
    if (kind, code) not in ((6, 1), (10, 0x5600001)) or not pc:
        return None

    # Printks from other CPUs can interrupt the block. Stop at the next
    # exception, a process transition, or the end of this backtrace.
    esr = None
    known_image = False
    for pos in range(index + 1, min(index + 65, len(lines))):
        line = lines[pos]
        if " exception type=" in line or _LIFETIME.search(line):
            break
        if context := _CONTEXT.search(line):
            if esr is not None or int(context[1], 16) != pc:
                break
            esr = int(context[2], 16)
            if context[3]:
                return ExceptionSite(kind, pc, esr, None, context[3].lower() == IMAGE_UUID)
        elif words := _INSTRUCTIONS.search(line):
            if esr is None:
                break
            values = [int(word, 16) for word in words[1].replace("|", "").split()]
            known_image = hashlib.sha256(struct.pack("<8I", *values)).hexdigest() == WINDOW_SHA256
        elif frame := _RETURN.search(line):
            if esr is not None:
                return ExceptionSite(kind, pc, esr, int(frame[1], 16), known_image)
            break
    return None


def _ring(slots):
    # One exception stays in the four-entry ring across many snapshots.
    records = {}
    for _, _, _, text in slots:
        for match in _SLOT.finditer(text):
            seq, pid, kind, pc, esr, frames = match.groups()
            caller = int(frames.split()[0], 16) if frames else 0
            entry = (pid, ExceptionSite(int(kind), int(pc, 16), int(esr, 16), caller))
            if records.setdefault(int(seq), entry) != entry:
                records[int(seq)] = None
    by_pid = defaultdict(list)
    for seq, record in sorted(records.items()):
        if record:
            pid, site = record
            by_pid[pid].append((seq, site))
    return by_pid


def _paired(events, records):
    if len(records) != 2 or len(events) != 4 or events[0] != "exec" or events[-1] != "SIGTRAP":
        return False
    (first, trap), (last, crash) = records
    if (last != first + 1 or (trap.kind, crash.kind) != (6, 10)
            or (trap.pc, trap.esr, trap.caller) != (crash.pc, crash.esr, crash.caller)):
        return False
    for event, site in zip(events[1:3], (trap, crash)):
        if not isinstance(event, ExceptionSite):
            return False
        if (event.kind, event.pc, event.esr) != (site.kind, site.pc, site.esr):
            return False
        if event.caller is not None and event.caller != site.caller:
            return False
    return True


def diagnose_activation(messages, slots):
    """Report only corroborated observations within one validated BootLog window."""
    trace, _ = _activation_evidence(messages, slots)
    return trace


def _activation_evidence(messages, slots):
    trace = ActivationTrace()
    builds = set(re.findall(r"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages))
    trace.sep_unavailable = ("USESEP=NO)" in messages and "ACMTRM: isSEPAvailable: isSEPAvailable = NO." in messages
                             and "USESEP=YES" not in messages and "isSEPAvailable = YES" not in messages)
    events = defaultdict(list)
    reports = defaultdict(set)
    exits = {}
    enabled = False
    lines = messages.splitlines()
    for index, line in enumerate(lines):
        if match := _LIFETIME.search(line):
            action, pid, suffix = match.groups()
            if action == "exec" and not suffix:
                trace.starts += 1
                events[pid].append("exec")
            elif action == "exit" and suffix == " status 0x5 reason 2:5 flags 0":
                trace.traps += 1
                events[pid].append("SIGTRAP")
                exits[pid] = index
            else:
                events[pid].append(None)
        elif header := _EXCEPTION.search(line):
            events[header[1]].append(_exception(lines, index, header))
        elif line.endswith(_ENABLED):
            enabled = True
        elif enabled and (report := _REPORT.search(line)):
            history = events.get(report[1])
            # ReportCrash can finish between the crash notification and the
            # exit printk. The full ordered lifetime is checked below.
            if history and (history[-1] == "SIGTRAP" or
                            isinstance(history[-1], ExceptionSite) and history[-1].kind == 10):
                reports[report[1]].add(int(report[2]))

    oic_exits = {}
    for pid, records in _ring(slots).items():
        history = events[pid]
        if not _paired(history, records):
            continue
        trace.paired += 1
        if len(reports[pid]) == 1:
            category = next(iter(reports[pid]))
            trace.reports += 1
            trace.oic_messages += category >= 2
            trace.sep_messages += category == 3
        site = records[0][1]
        if site.esr != BRK_ESR:
            continue
        trace.brk += 1
        base = site.pc - TRAP_OFFSET
        if (builds == {"26C5035r"} and all(event.known_image for event in history[1:3])
                and 0x100000000 <= base < 0x180000000 and base % 16384 == 0
                and site.pc - site.caller == CALLER_DELTA):
            oic_exits[pid] = exits[pid]
    trace.oic_site = len(oic_exits)
    return trace, oic_exits


@dataclass(frozen=True)
class _BootLogSummary:
    line: int
    status: int
    events: int
    count: int
    hardware: int
    activation: int
    factory: int

    def __post_init__(self):
        if self.status >= len(_LOG_STATUS):
            raise ValueError("摘要 status 越界")
        if (self.count > 0) != (self.events > 0):
            raise ValueError("摘要 events 与 count 的零值不一致")
        if self.count > _LOG_CAPACITY or not self.count <= self.events <= _LOG_MAX_EVENTS:
            raise ValueError("摘要事件数或 PID 数越界")
        if max(self.hardware, self.activation, self.factory) > _ELAST:
            raise ValueError("目录 errno 越界")


def _bootlog_summary(messages):
    """Validate the entire printk sequence before using any observation."""
    enabled = False
    summary = None
    observations = {}
    for index, line in enumerate(messages.splitlines()):
        if line.endswith(_ENABLED):
            if enabled:
                raise ValueError("重复的 activation-report 启用记录")
            enabled = True
        if _BOOTLOG not in line:
            continue
        if not enabled:
            raise ValueError("摘要前缺少 activation-report 启用记录")
        # Other CPUs may omit a newline before the marker. Keep the whole
        # suffix so trailing garbage or a second marker cannot pass validation.
        record = line.partition(_BOOTLOG)[2]
        if match := _SUMMARY.fullmatch(record):
            if summary is not None:
                raise ValueError("重复的摘要")
            summary = _BootLogSummary(index, *map(int, match.groups()))
            continue
        match = _OBSERVATION.fullmatch(record)
        if not match:
            raise ValueError("PID 记录格式错误" if record.startswith(" pid=") else "摘要格式错误")
        if summary is None:
            raise ValueError("PID 记录早于摘要")
        pid, category, detail = match.groups()
        if not 2 <= int(pid) <= _PID_MAX:
            raise ValueError("PID 越界")
        if pid in observations:
            raise ValueError("PID 重复")
        if len(observations) >= summary.count:
            raise ValueError("PID 记录超过摘要声明数量")
        category = int(category)
        if detail is not None:
            detail = int(detail)
            if detail & ~(_OIC | _OIC_UCRT | _REDACTED | _SEPARATE_SEP | _SEP_BEFORE | _SEP_AFTER):
                raise ValueError("日志标志越界")
            if bool(detail & (_OIC | _OIC_UCRT)) != (category >= 2) or (category == 1 and detail & _REDACTED):
                raise ValueError("日志标志与类别不符")
            if detail & (_SEP_BEFORE | _SEP_AFTER) and (category == 1 or not detail & _SEPARATE_SEP):
                raise ValueError("时间标志缺少独立 SEP 事件或校验失败")
        observations[pid] = (category, detail)
    if summary is None:
        raise ValueError("缺少本轮摘要")
    if len(observations) < summary.count:
        raise ValueError(f"摘要截断，PID 记录={len(observations)}/{summary.count}")
    if len({detail is None for _, detail in observations.values()}) > 1:
        raise ValueError("同一摘要混用两个版本")
    return summary, observations


def _report_bootlog(messages, oic_exits, timing=False):
    try:
        summary, observations = _bootlog_summary(messages)
    except ValueError as exc:
        print(f"[Activation OSLog] {exc}")
        return
    counts = "" if summary.status else f" events={summary.events} count={summary.count}"
    print(f"[Activation OSLog] status={summary.status}（{_LOG_STATUS[summary.status]}）{counts}")
    print(f"[Activation OSLog] 目录 errno（0 表示存在） Hardware={summary.hardware} "
          f"MobileActivation={summary.activation} FactoryData={summary.factory}")
    if summary.status:
        print("[Activation OSLog] 采集失败，忽略全部事件")
        return
    if not summary.events:
        print("[Activation OSLog] 本次查询未返回匹配事件")
        return
    # All observations were collected before the summary, even if a later
    # crash interrupts the printk sequence between the header and PID rows.
    matched = [record for pid, record in observations.items()
               if pid in oic_exits and oic_exits[pid] < summary.line]
    categories = [category for category, _ in matched]
    details = [detail for _, detail in matched if detail is not None]
    failure = "OIC 或 OIC/UCRT 校验失败" if details else "明示 OIC 失败"
    print(f"[Activation OSLog] 同 PID 有日志={len(matched)} {failure}={sum(category >= 2 for category in categories)} "
          f"同条消息含 SEP communication={categories.count(3)} "
          f"摘要前缺少同 PID 交叉证据={len(observations) - len(matched)}")
    if details:
        def count(flag):
            return sum(bool(value & flag) for value in details)
        print(f"[Activation OSLog] 按 PID 统计 OIC={count(_OIC)} OIC/UCRT={count(_OIC_UCRT)} "
              f"校验消息含隐私占位符={count(_REDACTED)} 其他消息含 SEP communication={count(_SEPARATE_SEP)}")
        if timing or count(_SEP_BEFORE | _SEP_AFTER):
            print(f"[Activation OSLog] 同 PID 独立 SEP 通信事件与校验失败相距 250 ms 以内 "
                  f"前置={count(_SEP_BEFORE)} 后置={count(_SEP_AFTER)}")


def _clock_stamp(arguments):
    # Q8BStart appends either the trial RTC alone or RTC, namespace and boot attempt in that order.
    if len(arguments) >= 1024 or not arguments.isascii() or not arguments.isprintable():
        return None
    match = re.search(r"(?:^| )q8b-rtc=0x([0-9a-f]{8})([0-9a-f]{8})"
                      r"(?: q8b-nsid=0x([0-9a-f]{8}) q8b-boot=0x([0-9a-f]{16}))?\Z", arguments)
    if not match:
        return None
    utc, counter, nsid, attempt = match.groups()
    # A second dynamic key anywhere in the static arguments makes the handoff ambiguous.
    prefix = arguments[:match.start()].split()
    if any(word.partition("=")[0] in {"q8b-rtc", "q8b-nsid", "q8b-boot"} for word in prefix):
        return None
    # Truncation just after the RTC would otherwise look like a complete trial.
    selectors = [word for word in prefix if word.partition("=")[0] == "q8b-nvme"]
    expected = "q8b-nvme=1" if nsid else "q8b-nvme=0"
    if selectors and selectors != [expected]:
        return None
    if nsid and (not 0 < int(nsid, 16) < 0xffffffff or not int(attempt, 16)):
        return None
    seconds = int(utc, 16)
    if not 1735689600 <= seconds < 4102444800:  # Same 2025–2099 UTC range as firmware_clock.clock_argument.
        return None
    return seconds, int(counter, 16)


def report_clock(slots, arguments, trial):
    samples = []
    for _, _, _, text in slots:
        utc = re.search(r"^\[q8b-clock\] utc=(\d{1,12}) read=(\d{1,12}) floor=(\d{1,12})$", text, re.M)
        timebase = re.search(r"^\[timebase\] frequency=([1-9]\d{0,9}) physical=(\d{1,20}) ", text, re.M)
        if utc and timebase:
            if not samples:
                reading, floor = int(utc[2]), int(utc[3])
            samples.append((int(utc[1]), int(timebase[2]) // int(timebase[1])))
    if not samples:
        if uses_trial_clock(trial):
            print("[Activation UTC] 缺少有效的 XNU 日历与物理计数器配对样本")
        return
    print(f"[Activation UTC] 板钟回调读数={reading} 平台下限={floor} "
          f"初始来源={'板钟' if reading and reading >= floor else '平台下限'}")
    print(f"[Activation UTC] XNU 首次={samples[0][0]} 末次={samples[-1][0]} 样本={len(samples)}")
    stamp = _clock_stamp(arguments)
    if not stamp:
        return
    utc, counter = stamp
    if any(now < counter for _, now in samples):
        print("[Activation UTC] 物理计数器早于固件采样，无法比较时间")
        return
    before, after = trial.get("host_utc_before"), trial.get("host_utc_after")
    if isinstance(before, int) and isinstance(after, int) and before <= after:
        print(f"[Activation UTC] 固件时间位于主机试验窗口内={before <= utc <= after}")
    drift = max(abs(actual - (utc + now - counter)) for actual, now in samples)
    print(f"[Activation UTC] XNU 与固件时间按物理计数器对齐后最大偏差={drift}s")


def report_activation(window, header, tag, messages, *, bootlog=False, timing=False):
    """Use only committed, tagged slots. Diagnostic evidence is independent of desktop readiness."""
    trace, oic_exits = _activation_evidence(messages, _slots(window, header, tag))
    print(f"[mobileactivationd] 日志启动={trace.starts} SIGTRAP={trace.traps} "
          f"双源配对={trace.paired} BRK={trace.brk} OIC 校验失败调用点={trace.oic_site}")
    if trace.sep_unavailable:
        print("[Activation ACM] USESEP=NO isSEPAvailable=NO")
    if _ENABLED in messages:
        scans = _SCAN.findall(messages)
        files, reads, errors = (sum(int(row[i]) for row in scans) for i in range(3))
        print(f"[DiagnosticReports] 扫描={len(scans)} 候选次数={files} 读取次数={reads} 错误={errors}")
        print(f"[DiagnosticReports] 本轮匹配={trace.reports} 明示 OIC 失败={trace.oic_messages} "
              f"同条消息含 SEP communication={trace.sep_messages}")
    if bootlog:
        _report_bootlog(messages, oic_exits, timing)
