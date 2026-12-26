"""Cross-check native activation crashes without exporting registers or code."""
from collections import defaultdict
from dataclasses import dataclass
import hashlib
import re
import struct
from typing import Optional

from m4_graphics import _slots


# 26C5035r arm64e. Two calls share _main.cold.8, so the trap alone is ambiguous.
# The older BootLog format captured 32 bytes around PC instead of the image UUID.
IMAGE_UUID = "9d5dffa2-6446-39b8-bf6a-532f032816a2"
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
_REPORT = re.compile(rf"\[Q8B\] activation-report pid={_PID} category=([123])$")
_SCAN = re.compile(r"\[Q8B\] activation-scan files=(\d{1,3}) read=(\d{1,3}) errors=(\d{1,3}) matched=\d{1,3}$", re.M)
_CLOCK = re.compile(r"Q8B RTC: utc=([0-9]{10}) counter=([0-9]{1,10}) zone=(0|2047)")


def handoff_arguments(trial, lines):
    """Reconstruct the sole dynamic argument from the independent EFI clock reading."""
    arguments = trial["boot_args"]
    clocks = [line for line in lines if line.startswith("Q8B RTC:")]
    if not trial.get("activation_reports"):
        if clocks:
            raise ValueError("历史清单与固件时钟记录不符")
        return arguments
    words = arguments.split()
    keys = [word.partition("=")[0] for word in words]
    if (len(clocks) != 1 or "exc-name=mobileactivationd" not in words or "q8b-ram=1" not in words
            or "q8b-rtc" in keys or len(keys) != len(set(keys)) or len(arguments) > 990):
        raise ValueError("Q8B RTC 记录与试验配置不符")
    if clocks[0] == "Q8B RTC: unavailable":
        return arguments
    match = _CLOCK.fullmatch(clocks[0])
    if not match:
        raise ValueError("Q8B RTC 记录格式不符")
    utc, counter = int(match[1]), int(match[2])
    if not 1735689600 <= utc < 4102444800 or counter >= 2**32:
        raise ValueError("Q8B RTC 时间或计数器越界")
    return f"{arguments} q8b-rtc=0x{utc:08x}{counter:08x}"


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
    trace = ActivationTrace()
    builds = set(re.findall(r"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages))
    trace.sep_unavailable = ("USESEP=NO)" in messages and "ACMTRM: isSEPAvailable: isSEPAvailable = NO." in messages
                             and "USESEP=YES" not in messages and "isSEPAvailable = YES" not in messages)
    events = defaultdict(list)
    reports = defaultdict(set)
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
            else:
                events[pid].append(None)
        elif header := _EXCEPTION.search(line):
            events[header[1]].append(_exception(lines, index, header))
        elif line.endswith("[Q8B] activation-report enabled"):
            enabled = True
        elif enabled and (report := _REPORT.search(line)):
            history = events.get(report[1])
            # ReportCrash can finish between the crash notification and the
            # exit printk. The full ordered lifetime is checked below.
            if history and (history[-1] == "SIGTRAP" or
                            isinstance(history[-1], ExceptionSite) and history[-1].kind == 10):
                reports[report[1]].add(int(report[2]))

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
            trace.oic_site += 1
    return trace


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
        if trial.get("activation_reports"):
            print("[M4 UTC] 缺少有效的 XNU 日历与物理计数器配对样本")
        return
    print(f"[M4 UTC] 板钟回调读数={reading} 平台下限={floor} "
          f"初始来源={'板钟' if reading and reading >= floor else '平台下限'}")
    print(f"[M4 UTC] XNU 首次={samples[0][0]} 末次={samples[-1][0]} 样本={len(samples)}")
    stamp = re.search(r" q8b-rtc=0x([0-9a-f]{8})([0-9a-f]{8})$", arguments)
    if not stamp:
        return
    utc, counter = (int(value, 16) for value in stamp.groups())
    if any(now < counter for _, now in samples):
        print("[M4 UTC] 物理计数器早于固件采样，无法比较时间")
        return
    before, after = trial.get("host_utc_before"), trial.get("host_utc_after")
    if isinstance(before, int) and isinstance(after, int) and before <= after:
        print(f"[M4 UTC] 固件时间位于主机试验窗口内={before <= utc <= after}")
    drift = max(abs(actual - (utc + now - counter)) for actual, now in samples)
    print(f"[M4 UTC] XNU 与固件时间按物理计数器对齐后最大偏差={drift}s")


def report_activation(window, header, tag, messages):
    """Use only committed, tagged slots. Diagnostic evidence is independent of desktop readiness."""
    trace = diagnose_activation(messages, _slots(window, header, tag))
    print(f"[M4 mobileactivationd] 日志启动={trace.starts} SIGTRAP={trace.traps} "
          f"双源配对={trace.paired} BRK={trace.brk} OIC 校验失败调用点={trace.oic_site}")
    if trace.sep_unavailable:
        print("[M4 ACM] USESEP=NO isSEPAvailable=NO")
    if "[Q8B] activation-report enabled" in messages:
        scans = _SCAN.findall(messages)
        files, reads, errors = (sum(int(row[i]) for row in scans) for i in range(3))
        print(f"[M4 DiagnosticReports] 扫描={len(scans)} 候选次数={files} 读取次数={reads} 错误={errors}")
        print(f"[M4 DiagnosticReports] 本轮匹配={trace.reports} 明示 OIC 失败={trace.oic_messages} "
              f"同条消息含 SEP communication={trace.sep_messages}")
