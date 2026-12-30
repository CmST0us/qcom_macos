"""Read-only, optional 26C5035r login diagnostics from the current RAM trial."""
import re
from typing import NamedTuple, Optional

import display_log_decoder as graphics


_CLOCK = re.compile(
    r"^\[timebase\] (?:[a-z]+=[0-9]+ )*absolute=([0-9]{1,20}) second=([1-9][0-9]{0,9})(?: |$)", re.M)
_RAM = re.compile(r"^\[q8b-ram\] bytes=[1-9][0-9]* wr=[1-9][0-9]* fail=0$", re.M)
_STAMP = re.compile(rb"\[ *([0-9]{1,10})\.([0-9]{1,6})\]: ")
_EVENT = re.compile(
    rb"(exec|exit): pid ([1-9][0-9]{0,4}) "
    rb"(Setup Assistant|WindowServer|loginwindow|SecurityAgent|authorizationhos|UserSelector|authd)\b")
_EVENT_END = re.compile(
    rb"(?: status (0x[0-9a-f]{1,8}|0)(?: reason [0-9]+:[0-9]+ flags (?:0x[0-9a-f]+|0))?)?\n")
_HELPERS = ("SecurityAgent", "authorizationhos", "UserSelector")
_SETUP_TRACE = re.compile(r"^STKB[ #]|^\[q8b-footprint\]\n[^\n]*\bsetupmb=[1-9]", re.M)


def _events(messages, *, strict=False):
    # Some printk records run straight into exec. Use only the timestamp
    # from that physical line and the complete, allowlisted event suffix.
    running_helpers = set()
    for event in _EVENT.finditer(messages):
        start = messages.rfind(b"\n", 0, event.start()) + 1
        stamp = _STAMP.match(messages, start, event.start())
        end = _EVENT_END.match(messages, event.end())
        name, pid = event[3].decode(), event[2].decode()
        exiting = event[1] == b"exit"
        # Round 35 has an unstamped authorizationhos exit on a continuation
        # line. It can close a known helper, but supplies no clock evidence.
        if (not stamp and exiting and end and end[1] and (name, pid) in running_helpers
                and not _STAMP.search(messages, start, event.start())):
            running_helpers.remove((name, pid))
            continue
        if (not stamp or _STAMP.search(messages, stamp.end(), event.start())
                or not end or exiting != bool(end[1])):
            if strict:
                raise ValueError("登录进程记录缺少唯一时间戳或完整事件")
            continue
        if strict and name in _HELPERS:
            if exiting:
                running_helpers.discard((name, pid))
            else:
                running_helpers.add((name, pid))
        micros = int(stamp[1]) * 1_000_000 + int(stamp[2].ljust(6, b"0"))
        status = int(end[1], 0) if end[1] else None
        yield micros, name, pid, status


class _Sample(NamedTuple):
    seconds: int
    micros: int
    ticks_per_second: int
    pair: tuple[str, str]
    setup: str
    setup_status: Optional[str]
    login_status: Optional[str]
    ws_status: Optional[str]
    authd: Optional[str]


def _sample(seconds, ui, slot, previous):
    clocks = _CLOCK.findall(slot)
    if len(clocks) != 1:
        return
    absolute, second = map(int, clocks[0])
    micros = absolute * 1_000_000 // second
    ws, login, setup, *_ = graphics._session_pids(ui)
    if previous:
        elapsed = seconds - previous.seconds
        delta = micros - previous.micros
        if (second != previous.ticks_per_second or not 0 < elapsed <= 5
                or abs(delta - elapsed * 1_000_000) >= 1_000_000):
            return
    wait = graphics._authorization_wait(slot, ui) if setup == "0" else None
    return _Sample(seconds, micros, second, (ws, login), setup, ui.get("setupstatus"),
                   ui.get("loginstatus"), ui.get("wsstatus"), wait and wait[2])


def _session(window, h, tag):
    # Start over whenever Setup Assistant returns. Its first exit can leave
    # the fast-switch loginwindow waiting, even across several more slots.
    samples = []
    for seconds, ui, _, slot in graphics._slots(window, h, tag):
        if ui.get("setup", "0") != "0":
            samples.clear()
        elif not samples:
            continue
        if not _RAM.search(slot) or not ui:
            samples.clear()
            continue
        sample = _sample(seconds, ui, slot, samples[-1] if samples else None)
        if not sample:
            samples.clear()
            continue
        if samples and any(ui[key] != "0" for key in ("chooser", "finder", "dock")):
            break
        samples.append(sample)
    return samples


def _direct_session(window, h, tag, messages):
    # A retained tail could start after Setup Assistant has already exited.
    # A short-lived setup process may also fit entirely between two slots.
    if (h["slots_written"] > h["slot_count"] or h.get("write_errors")
            or not 0 < h["msg_first"] < h["slot_first"]
            or h.get("msg_mode", 0) not in (0, 1)
            or (h.get("msg_mode") == 1 and h["msg_head"] < h["msg_bytes"])
            or len(messages) != h["msg_bytes"]
            or len(messages) > (h["slot_first"] - h["msg_first"]) * graphics.BLOCK):
        return
    starts = {}
    waits = []
    first = previous = None
    ended = False
    for seconds, ui, _, slot in graphics._slots(window, h, tag):
        if ui.get("setup") != "0" or ui.get("setupstatus", "0") != "0" or _SETUP_TRACE.search(slot):
            return
        if ended:
            continue
        sample = _sample(seconds, ui, slot, previous)
        if not sample or slot.count("[timebase]") != 1 or ui["chooser"] != "0":
            return
        if ui["finder"] != "0" or ui["dock"] != "0" or graphics._ORDERLY_REBOOT.search(slot):
            ended = True
            continue
        if sample.ws_status not in (None, "0") or sample.login_status not in (None, "0"):
            return
        # Bound each exec by its own last absence and first observation.
        # WindowServer and loginwindow need not start in the same slot.
        lower = previous.micros if previous else 0
        for name, pid in zip(("WindowServer", "loginwindow"), sample.pair):
            if name in starts and starts[name][0] != pid:
                return
            if pid != "0":
                starts.setdefault(name, (pid, lower, sample.micros))
        previous = sample
        if "0" in sample.pair:
            continue
        if not _RAM.search(slot) or slot.count("[q8b-ram]") != 1:
            return
        first = first or sample
        if sample.authd:
            waits.append(sample)
    # The first pair alone cannot establish that both clocks advance together.
    if not waits or waits[-1].seconds == first.seconds or len({sample.authd for sample in waits}) != 1:
        return
    launches = _direct_launches(messages, starts, waits)
    if launches:
        return first, waits, launches


def _direct_launches(messages, starts, waits):
    peer = waits[0].authd
    if not re.fullmatch(r"[1-9][0-9]{0,4}", peer):
        return
    pids = {*waits[0].pair, peer}
    launches = {name: [] for name in _HELPERS}
    previous = 0
    authd_started = False
    for micros, name, pid, status in _events(messages, strict=True):
        if name == "Setup Assistant" or micros < previous:
            return
        previous = micros
        if micros > waits[-1].micros:
            continue
        if name in _HELPERS:
            if status is not None:
                continue
            if pid == "1" or pid in pids:
                return
            pids.add(pid)
            if not starts:
                launches[name].append(micros)
        elif name == "authd":
            if authd_started or status is not None or pid != peer or micros > waits[0].micros:
                return
            authd_started = True
        else:
            if status is not None or name not in starts:
                return
            expected, lower, upper = starts.pop(name)
            if pid != expected or not lower < micros <= upper:
                return
    if not starts and all(launches.values()):
        return launches


def _diagnose(window, h, tag, configured):
    if "tag" in h and h["tag"].split(b"\0", 1)[0] != tag.encode():
        return
    messages = graphics._messages(window, h)
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages)
    if set(builds) != {b"26C5035r"}:
        return
    if configured:
        return _direct_session(window, h, tag, messages)
    samples = _session(window, h, tag)
    if len(samples) < 2:
        return
    # Setup Assistant exits in the slot that replaces loginwindow. The old
    # WindowServer may survive until the very next slot (round 33).
    before, exited = samples[:2]
    pair_index = 2 if exited.pair[0] == before.pair[0] else 1
    if len(samples) <= pair_index or samples[pair_index].pair[1] != exited.pair[1]:
        return
    first = samples[pair_index]
    pids = {*before.pair, before.setup, *first.pair}
    if "0" in pids or len(pids) != 5:
        return
    waits = []
    for sample in samples[pair_index:]:
        if sample.pair != first.pair:
            break
        if sample.authd:
            waits.append(sample)
    if not waits or len({sample.authd for sample in waits}) != 1:
        return
    peer = waits[0].authd
    if peer in pids or not re.fullmatch(r"[1-9][0-9]{0,4}", peer):
        return
    pids.add(peer)

    # Require one exit per original PID before its replacement can start.
    # loginwindow can exec before Setup Assistant exits.
    exits = {"Setup Assistant": (before.setup, exited.setup_status),
             "loginwindow": (before.pair[1], exited.login_status),
             "WindowServer": (before.pair[0], first.ws_status)}
    starts = {"loginwindow": first.pair[1], "WindowServer": first.pair[0]}
    launches = {name: [] for name in _HELPERS}
    previous = before.micros
    for micros, name, pid, status in _events(messages):
        if not before.micros < micros <= waits[-1].micros:
            continue
        if micros < previous:
            return
        previous = micros
        if name in _HELPERS:
            if exits or starts or status is not None:
                continue
            if pid == "1" or pid in pids:
                return
            pids.add(pid)
            launches[name].append(micros)
            continue
        lower, upper = (samples[pair_index - 1], first) if name == "WindowServer" else (before, exited)
        if not lower.micros < micros <= upper.micros:
            return
        if status is None:
            if name in exits or starts.pop(name, None) != pid:
                return
        else:
            old = exits.pop(name, None)
            if not old or old[0] != pid or old[1] not in (None, str(status)):
                return
    if not exits and not starts and all(launches.values()):
        return first, waits, launches


def report_login_session(window, h, tag, *, configured=False):
    """Report observed waits and launches. Only configured RAM trials can start at loginwindow."""
    if not isinstance(configured, bool):
        return
    try:
        result = _diagnose(window, h, tag, configured)
    except (KeyError, ValueError):
        return
    if not result:
        return
    first, waits, launches = result
    phase = "预置卷直接进入登录窗口" if configured else "设置助理已退出"
    print(f"[Login 26C5035r] BootLog t={first.seconds}s {phase} "
          f"WindowServer={first.pair[0]} loginwindow={first.pair[1]} "
          f"授权页等待 authd={waits[0].authd} 快照={len(waits)} "
          f"首次={waits[0].seconds}s 末次={waits[-1].seconds}s")
    for name, times in launches.items():
        stamps = ",".join(f"{t // 1_000_000}.{t % 1_000_000:06d}s" for t in times)
        print(f"[Login] {name} 启动={len(times)} msgbuf t={stamps}")
