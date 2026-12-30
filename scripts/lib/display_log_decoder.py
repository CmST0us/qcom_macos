"""Decode Q8B graphics evidence from one BootLog window and its matching display export."""
from collections import Counter
from dataclasses import dataclass
from pathlib import Path
import re
import struct
from typing import Optional
import zlib

BLOCK = 4096
LOG_BLOCKS = 8192
EXPORT_BLOCKS = 65536
WIDTH, HEIGHT = 1920, 1080
STRIDE = WIDTH * 4
FRAME_HEADER = struct.Struct("<8sII8sIcIIIIIQ17s4sIII")
FRAME_BYTES = STRIDE * HEIGHT + FRAME_HEADER.size
FRAME_BLOCKS = (FRAME_BYTES + BLOCK - 1) // BLOCK

# 16 KiB pages. Budget 4.5 GiB for compressed bytes, one extra GiB of
# virtual space for the freezer, and a separate limit on input pages.
LARGE_TRIAL_ARGS = ("vm_compression_limit=294912", "vm_max_num_swap_files=1",
                    "kern.compressor_pool_multiplier=3")
# XNU's default compression reservation exhausts kernel VA at 12,256 MiB.
# The resident M5 window needs the same budget as the handoff trials.
FIXED_WINDOW_ARGS = ("vm_compressor=2", *LARGE_TRIAL_ARGS)


def large_trial_args_match(words):
    for expected in ("window-auto=0", *LARGE_TRIAL_ARGS):
        prefix = expected.partition("=")[0] + "="
        if [arg for arg in words if arg.startswith(prefix)] != [expected]:
            return False
    return True


def check_export(header, user_limit):
    """Only accept the two known, bounded export buffers below the log window."""
    if not (header["first_lba"] == user_limit - LOG_BLOCKS and header["window_blocks"] == LOG_BLOCKS
            and header["export_below"] == header["export_blocks"] == EXPORT_BLOCKS
            and header["export_first"] in (0, EXPORT_BLOCKS // 2) and header["export_bytes"] == FRAME_BYTES
            and 0 < header["export_generation"] < 0x80000000):
        raise ValueError("Invalid display export bounds")


def read_frame(blob, tag, checksum):
    if len(blob) != FRAME_BYTES or FRAME_HEADER.unpack_from(blob) != (
            b"SHEXR001", FRAME_BYTES - 16, 0, b"M2VCACH1", 1, b"/", 1, 17, 0o600, 0, 0,
            STRIDE * HEIGHT + 16, (tag + ".bgrx").encode("ascii"), b"SHOT", WIDTH, HEIGHT, STRIDE):
        raise ValueError("GOP 导出格式、长度、标签或几何参数不符")
    pixels = blob[FRAME_HEADER.size:]
    if zlib.adler32(pixels) != checksum:
        raise ValueError("GOP 像素校验失败")
    return pixels


def write_png(path, pixels, width=WIDTH, height=HEIGHT):
    """Lossless BGRX to opaque RGB. The firmware's fourth byte is reserved."""
    def chunk(name, data):
        return struct.pack(">I", len(data)) + name + data + struct.pack(">I", zlib.crc32(name + data))

    stride = width * 4
    if len(pixels) != stride * height:
        raise ValueError("GOP 像素长度与尺寸不符")
    rows = bytearray()
    for row in range(height):
        source = pixels[row * stride:(row + 1) * stride]
        rgb = bytearray(width * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = source[2::4], source[1::4], source[0::4]
        rows.append(0)
        rows.extend(rgb)
    header = struct.pack(">2I5B", width, height, 8, 2, 0, 0, 0)
    path.write_bytes(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) +
                     chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def _slots(window, h, tag):
    for n in range(max(0, h["slots_written"] - h["slot_count"]), h["slots_written"]):
        start = (h["slot_first"] + n % h["slot_count"] * h["slot_blocks"]) * BLOCK
        slot = window[start:start + BLOCK * h["slot_blocks"]].split(b"\0", 1)[0].decode(errors="replace")
        top = re.match(rf"^#slot {n} t=(\d+)s tag={re.escape(tag)}(?:\s|$)", slot)
        if not top:
            raise ValueError(f"GOP 快照 {n} 序号或启动标签错误")
        rows = {}
        for row in re.finditer(r"^\[q8b-(ui|gop)\] (.*)$", slot, re.M):
            fields = row[2].split()
            values = dict(item.split("=", 1) for item in fields)
            if row[1] in rows or len(values) != len(fields):
                raise ValueError(f"快照 {n} 的 q8b-{row[1]} 存在重复记录或字段")
            rows[row[1]] = values
        yield int(top[1]), rows.get("ui", {}), rows.get("gop", {}), slot


_ORDERLY_REBOOT = re.compile(
    r"^\[reset\]\nq8b-psci off=1 reset=1\nautoreset: orderly reboot started$", re.M)
_SHUTDOWN_EVENT = b"[Subsystem: launchd] [Event: shutdown] shutdown UNINITIALIZED -> COMMITTED"
_SESSION_PROCESSES = {"ws": "WindowServer", "login": "loginwindow", "setup": "Setup Assistant",
                      "chooser": "Language Chooser", "finder": "Finder", "dock": "Dock"}


def _messages(window, h):
    """Reassemble just this boot's live bytes, including a wrapped message ring."""
    start = h.get("msg_first", 0) * BLOCK
    messages = window[start:start + h.get("msg_bytes", 0)]
    if messages and h.get("msg_mode") == 1 and h["msg_head"] > len(messages):
        head = h["msg_head"] % len(messages)
        messages = messages[head:] + messages[:head]
    return messages


def _dock_quit_26c5035r(header, running, stopping, before, after, last_slot):
    """Identify the Dock main-loop exit seen on kernel-initiated reboot."""
    if (not last_slot or header.get("state") != 2 or header.get("write_errors") != 0
            or header["slots_written"] > header["slot_count"]
            or header.get("msg_head") != header["msg_bytes"]
            or after.get("ws") != "0" or after.get("dock") != "0"
            or after.get("wsstatus") != "0" or _SHUTDOWN_EVENT in stopping):
        return False
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", running)
    if set(builds) != {b"26C5035r"}:
        return False
    ws, dock = before.get("ws", ""), before.get("dock", "")
    if ws == dock or any(not pid.isdecimal() or int(pid) <= 1 for pid in (ws, dock)):
        return False
    for name, pid in (("WindowServer", ws), ("Dock", dock)):
        starts = rb"exec: pid (\d+) " + name.encode() + rb"\n"
        if re.findall(starts, running + stopping) != [pid.encode()] or not re.search(starts, running):
            return False
        if (f"exit: pid {pid} {name} ".encode() in running
                or stopping.count(f"exit: pid {pid} {name} ".encode()) != 1):
            return False

    # Both exit() calls must follow the deadline and launchd's COMMITTED
    # transition. The shared-cache slide and the Dock image slide differ.
    from login_diagnostics import _CLOCK
    clocks = _CLOCK.findall(last_slot)
    shutdown = re.findall(rb"\[ *(\d+)\.(\d{6})\]: [^\n]*System shutdown initiated by kernel"
                          rb" - launchd got a SIGTERM\n", running)
    if len(clocks) != 1 or len(shutdown) != 1:
        return False
    absolute, second = map(int, clocks[0])
    reboot_us = int(shutdown[0][0]) * 1_000_000 + int(shutdown[0][1])
    if absolute <= 0 or absolute * 1_000_000 > reboot_us * second:
        return False
    disabled = b"[Subsystem: launchd] [Event: shutdown] shutdown DOMAIN_DEACTIVATE -> WRITE_DISABLED\n"
    shutdown_body, complete, _ = stopping.partition(disabled)
    if not complete:
        return False

    def exit_trace(pid, name, status):
        prefix = f"exit-trace: pid {pid} {name} ".encode()
        suffix = f"status {status} ".encode() + rb"cache\+([0-9a-f]+) frames ((?:[0-9a-f]+ ){8}[0-9a-f]+)\n"
        if prefix in running or stopping.count(prefix) != 1:
            return None
        return re.search(re.escape(prefix) + suffix, shutdown_body)

    server = exit_trace(ws, "WindowServer", 0)
    client = exit_trace(dock, "Dock", 1)
    if not server or not client or server[1] != client[1]:
        return False
    server_exit = shutdown_body.find(f"exit: pid {ws} WindowServer status 0\n".encode())
    dock_exit = shutdown_body.find(f"exit: pid {dock} Dock status 0x100\n".encode())
    if not server.end() <= server_exit < client.start() < client.end() <= dock_exit:
        return False
    slide = int(server[1], 16)
    frames = [int(value, 16) - slide for value in server[2].split()]
    # libc exit -> SkyLight perform_server_shutdown / CGXPerformServerShutdown.
    if frames[:5] != [0x1805505DC, 0x1805CE9C4, 0x1827761D8, 0x182776104, 0x1828D8428]:
        return False
    frames = [int(value, 16) for value in client[2].split()]
    # Dock 2571.2.4 arm64e returns !logoutNoReturn from its main loop.
    # Check the call sites in the same aligned image, followed by dyld start.
    base = frames[2] - 0x2CEF8
    return (0x100000000 <= base < 0x180000000 and base % 16384 == 0
            and frames == [slide + 0x1805505DC, slide + 0x1805CE9C4, base + 0x2CEF8,
                           base + 0x2B6F8, base + 0x6230, slide + 0x1804B8F90, 0, 0, 0])


def _check_shutdown(window, h, before, after, *, native_slot=None):
    # Starting the restart thread can fail. Require launchd's independent
    # confirmation and account for every session process that disappeared.
    running, event, stopping = _messages(window, h).partition(_SHUTDOWN_EVENT)
    if not event:
        raise ValueError("缺少 launchd 确认关机的记录")
    for key, name in _SESSION_PROCESSES.items():
        pid = before.get(key)
        if after.get(key) == pid:
            continue
        prefix = f"exit: pid {pid} {name} status ".encode()
        # A lone trailing "0" may be the beginning of a truncated 0x100.
        status = rb"(?:0|0x9|0xf)(?: reason \d+:\d+ flags (?:0x[0-9a-f]+|0)[^\n]*)?\n"
        if (not pid or pid == "0" or after.get(key) != "0" or prefix in running
                or stopping.count(prefix) != 1 or not re.search(re.escape(prefix) + status, stopping)):
            if key == "dock" and _dock_quit_26c5035r(h, running, stopping, before, after, native_slot):
                print("[Shutdown 告警] Dock 退出码 1，已核实系统关机、WindowServer 正常退出与 Dock 主循环退出栈")
                continue
            raise ValueError(f"无法确认 {name} 在有序关机时退出")


def samples(window, h, tag, *, autoreset=None, native_desktop=False):
    """Keep the sample that triggers the timer, then exclude only confirmed teardown."""
    previous, shot, session = -1, None, {}
    shutdown = False
    last_slot = None
    for seconds, ui, gop, slot in _slots(window, h, tag):
        if autoreset and _ORDERLY_REBOOT.search(slot):
            # BootLog records the restart only after committing the timer round.
            if previous < autoreset or seconds <= previous or gop.get("shot") != shot or gop.get("fail") != "0":
                raise ValueError("定时关机记录与最后一次图形观测不符")
            _check_shutdown(window, h, session, ui, native_slot=last_slot)
            shutdown = True
            previous, session = seconds, ui
            continue
        if shutdown:
            raise ValueError("有序关机后的图形快照缺少关机标记")
        previous, shot, session = seconds, gop.get("shot"), ui
        if native_desktop:
            last_slot = slot
        yield seconds, ui, gop


@dataclass
class SetupTrace:
    valid_samples: int = 0
    hits: int = 0
    truncated: int = 0
    first_s: Optional[int] = None
    last_s: Optional[int] = None
    network_samples: int = 0
    network_first_s: Optional[int] = None
    network_last_s: Optional[int] = None
    network_service_samples: int = 0
    activation_query_samples: int = 0
    setup_worker_queries: int = 0
    chooser_peers: int = 0
    chooser_queries: int = 0
    chooser_image_waits: int = 0
    chooser_render_waits: int = 0
    chooser_render_queue_waits: int = 0
    account_samples: int = 0
    account_first_s: Optional[int] = None
    account_last_s: Optional[int] = None
    switch_samples: int = 0
    switch_first_s: Optional[int] = None
    switch_last_s: Optional[int] = None
    login_service_samples: int = 0
    switch_chain_samples: int = 0
    switch_chain_first_s: Optional[int] = None
    switch_chain_last_s: Optional[int] = None
    authorization_tail_samples: int = 0
    authorization_tail_last_s: Optional[int] = None

    @property
    def login_samples(self):
        return self.account_samples + self.switch_samples

    @property
    def login_first_s(self):
        return min((s for s in (self.account_first_s, self.switch_first_s) if s is not None), default=None)

    @property
    def login_last_s(self):
        return max((s for s in (self.account_last_s, self.switch_last_s) if s is not None), default=None)


# BootUiTraceProbe emits three rows of eight return addresses for the main
# thread. Keep them together so a missing row cannot pull in another stack.
_FRAME_ROW = r"((?: [0-9a-fA-F]{1,16}){8})"


def _main_stack(role):
    return re.compile(
        rf"^STK{role} p([1-9][0-9]*) cache\+([0-9a-fA-F]{{1,16}}) image=([0-9a-fA-F]{{1,16}}) "
        rf"(?:[^\n]* )?fperr=0(?: [^\n]*)?\n(?:STK{role} trap=[^\n]*\n)?"
        rf"STK{role} 01{_FRAME_ROW}\nSTK{role} 09{_FRAME_ROW}\nSTK{role} 17{_FRAME_ROW}$", re.M)


_SETUP_STACK = _main_stack("B")
_SERVICE_STACK = _main_stack("T")
_U_STACK = _main_stack("U")  # Language Chooser, or mbsystemadministration in login traces.


def _worker_stack(role, peer):
    # PC, LR and seven addresses, then a continuation for this role and index.
    return re.compile(
        rf"^STK{role}#(?P<index>[1-9]\d*) x(?P<count>[1-9]\d*) p{peer}"
        r"(?P<head>(?: [0-9a-fA-F]{1,16}){9})\n"
        rf"STK{role}#(?P=index)\+" r"(?P<tail>(?: [0-9a-fA-F]{1,16}){1,11})$", re.M)


_SERVICE_WORKER = _worker_stack("T", r"-?\d+\([^\n)]*\)")
_LOGIN_WORKER = _worker_stack("B", r"(?P<pid>[1-9]\d*)\(mbsystemadmi\)")
_ADMIN_SLEEP_WORKER = _worker_stack("U", r"-1\(\)")
_LOGINWINDOW_WORKER = _worker_stack("T", r"(?P<pid>[1-9]\d*)\(authd\)")


def _worker_groups(slot, main, pattern):
    for worker in pattern.finditer(slot, main.end()):
        # A group starting at thread 1 includes a worker only if it has peers.
        if worker["index"] != "1" or worker["count"] != "1":
            yield worker


def _worker_frames(worker):
    return tuple(int(addr, 16) for addr in (worker["head"] + worker["tail"]).split())


def _sync_xpc_chain(frames, slide, chain):
    return any(frames[i:i + len(chain)] == chain and slide + 0x184BBD594 in frames[:i]
               for i in range(1, len(frames) - len(chain) + 1))


def _activation_query(slot, service):
    # 26C5035r: getUCRTDEPEnrollmentState:, getUCRTDEPEnrollmentStateMacOS
    # and mdmclient's return from MAEGetUCRTDEPEnrollmentStateMacOSWithError.
    slide, image = int(service[2], 16), int(service[3], 16)
    chain = (slide + 0x207E8F8D4, slide + 0x207E9207C, image + 0x105170)
    return any(_sync_xpc_chain(_worker_frames(worker), slide, chain)
               for worker in _SERVICE_WORKER.finditer(slot, service.end()))


def _login_wait(slot, main, slide, image):
    # 26C5035r Setup Assistant return sites. A snapshot can contain several
    # matching groups, but cannot establish two different phases or peers.
    if "(mbsystemadmi) " not in slot or main[1] == "1":
        return None
    if re.findall(r"^STKB p(\d+) cache\+", slot, re.M) != [main[1]]:
        return None
    account = tuple(image + offset for offset in (0x58560, 0x7BD1C, 0x7CFBC, 0x117350))
    switch = tuple(image + offset for offset in (0x58B94, 0x7BEEC, 0x7CFBC, 0x117350))
    matches = set()
    for worker in _worker_groups(slot, main, _LOGIN_WORKER):
        pid = worker["pid"]
        if pid in ("1", main[1]):
            continue
        frames = _worker_frames(worker)
        if _sync_xpc_chain(frames, slide, account):
            matches.add(("account", pid))
        if _sync_xpc_chain(frames, slide, switch):
            matches.add(("switch", pid))
    return matches.pop() if len(matches) == 1 else None


def _worker_has_chain(worker, chain):
    frames = _worker_frames(worker)
    return any(frames[i:i + len(chain)] == chain for i in range(len(frames) - len(chain) + 1))


def _authorization_wait(slot, ui):
    # T must still be the loginwindow reported by this UI sample. During
    # handoff the last published stack can belong to a previous session.
    if "(authd) " not in slot:
        return None
    login = _SERVICE_STACK.search(slot)
    if (not login or login[1] != ui.get("login") or login[1] in ("1", ui.get("setup"), ui.get("ws"))
            or not int(login[3], 16) or re.findall(r"^STKT p(\d+) cache\+", slot, re.M) != [login[1]]):
        return None

    # Synchronous XPC through AuthorizationCopyRights and both loginwindow
    # return sites must be consecutive in the same caller's worker stack.
    slide, image = int(login[2], 16), int(login[3], 16)
    rights = (slide + 0x184BBD594, slide + 0x185173C84, slide + 0x1851738D4, image + 0xBB28, image + 0xB1C0)
    peers = {worker["pid"] for worker in _worker_groups(slot, login, _LOGINWINDOW_WORKER)
             if _worker_has_chain(worker, rights)}
    if len(peers) != 1 or not peers.isdisjoint(("1", ui.get("setup"), ui.get("ws"), login[1])):
        return None
    return ui.get("ws"), login[1], peers.pop()


def _admin_sleep(slot, service):
    # 26C5035r: sleep and its two immediate mbsystemadministration callers.
    slide, image = int(service[2], 16), int(service[3], 16)
    sleep = (slide + 0x1805BDE88, image + 0x138B0, image + 0xBBAC)
    return any(_worker_has_chain(worker, sleep) for worker in _worker_groups(slot, service, _ADMIN_SLEEP_WORKER))


def _render_queue_wait(slot, main):
    # 26C5035r: TH_WAIT, kThreadWaitWorkloopSyncWait and kevent_id.
    # Bind the registers, trap and kernel state to this complete STKU stack.
    if not slot.startswith("\nSTKU kern st=1 hint=16 ", main.end()):
        return False
    registers = re.search(
        r" pc=([0-9a-fA-F]{1,16}) lr=([0-9a-fA-F]{1,16}) fperr=0(?: [^\n]*)?\n"
        r"STKU trap=375(?: [^\n]*)?\n", main[0])
    if not registers:
        return False
    # PC, LR and six return addresses through dispatch_sync_f from
    # RB::SharedSurfaceGroup::render_updates and the enclosing barrier.
    slide = int(main[2], 16)
    addresses = (*registers.groups(), *main[4].split()[:6])
    return tuple(int(address, 16) - slide for address in addresses) == (
        0x18054AA70, 0x1855B8B84, 0x1855B9560, 0x1855A57DC,
        0x1855A5328, 0x196D78B84, 0x1855AF5A0, 0x1855A5490)


def _setup_worker_query(slot, ui):
    # A setup worker may still be querying enrollment after the main thread
    # has advanced to another page. A group for thread 1 alone is the main thread.
    setup = ui.get("setup", "0")
    if setup == "0" or re.findall(r"^STKB p([1-9]\d*) cache\+", slot, re.M) != [setup]:
        return False
    rows = re.findall(r"^STKB#([1-9]\d*) x([1-9]\d*) p([1-9]\d*)\(mdmclient\) ", slot, re.M)
    peers = {pid for index, count, pid in rows if index != "1" or count != "1"}
    if len(peers) != 1:
        return False
    service = _SERVICE_STACK.search(slot)
    if not service or service[1] not in peers or not int(service[3], 16):
        return False
    return (re.findall(r"^STKT p([1-9]\d*) cache\+", slot, re.M) == [service[1]]
            and _activation_query(slot, service))


def _chooser_registration(slot, ui, trace):
    # The chooser can start a background registration request long before
    # Setup Assistant. A worker row does not require a valid main-thread FP.
    chooser = ui.get("chooser", "0")
    if chooser == "0" or re.findall(r"^STKU p([1-9]\d*) cache\+", slot, re.M) != [chooser]:
        return
    peers = set(re.findall(r"^STKU#\d+ x[1-9]\d* p([1-9]\d*)\(mdmclient\) ", slot, re.M))
    if len(peers) != 1:
        return
    trace.chooser_peers += 1
    # A registration query on a worker can overlap a slow draw on the main
    # thread. Require the same chooser, TH_WAIT, and a pthread condition wait.
    main = _U_STACK.search(slot)
    if main and main[1] == chooser and slot.startswith("\nSTKU kern st=1 hint=14 ", main.end()):
        slide = int(main[2], 16)
        frames = tuple(int(address, 16) - slide for address in main[4].split())
        # 26C5035r: MPSImage encode -> SetupAssistantSupportUI metalDisplayLink,
        # or RenderBox RenderFrame destruction -> SharedSurfaceGroup update.
        if (frames[2] in (0x1C3E90EB4, 0x1C3E90EC0, 0x1C3E91178) and
                frames[3:8] == (0x1C3EA26D0, 0x1C3E75F64, 0x2A8C70EB0, 0x2A8C769E8, 0x2A8C76B28)):
            trace.chooser_image_waits += 1
        elif frames[3:6] == (0x196D2DF3C, 0x196D79A5C, 0x196D7DBDC):
            trace.chooser_render_waits += 1
    service = _SERVICE_STACK.search(slot)
    if service and service[1] in peers and int(service[3], 16) and _activation_query(slot, service):
        trace.chooser_queries += 1
        if (main and _render_queue_wait(slot, main)
                and re.findall(r"^STKT p([1-9]\d*) cache\+", slot, re.M) == [service[1]]):
            trace.chooser_render_queue_waits += 1


def _registration_peer(slot, match, frames, slide, image):
    # A background cloud-configuration request can precede this page by minutes.
    # Require synchronous XPC on the main thread, the page's call chain, and the
    # same peer identified by name in this sample's thread groups.
    peer = re.search(r" peer=(\d+)/e[05]\b", match[0].split("\n", 1)[0])
    if not peer or slide + 0x184BBD594 not in frames:
        return None
    if not re.search(rf"^STKB#\d+ x\d+ p{peer[1]}\(mdmclient\) ", slot, re.M):
        return None
    # CloudConfigurationManager, NetworkingManager, HowDoYouConnectController.
    chain = tuple(image + offset for offset in (0x8518C, 0x85240, 0x69BB0, 0x607FC))
    if any(frames[i:i + len(chain)] == chain for i in range(len(frames) - len(chain) + 1)):
        return peer[1]
    return None


def diagnose_setup_trace(window, h, tag):
    """Count observed 26C5035r Setup waits once per slot and signature."""
    trace = SetupTrace()
    # The trial manifest has no OS build. Use the mounted SystemCryptex.
    messages = _messages(window, h)
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages)
    if set(builds) != {b"26C5035r"}:
        return trace

    switch_peers = None
    for seconds, ui, _, slot in _slots(window, h, tag):
        # The caller can return while the same loginwindow is still waiting.
        # Follow only consecutive samples after the last full switch chain,
        # including slots where Setup Assistant has already exited.
        authorization = _authorization_wait(slot, ui)
        if switch_peers:
            previous = trace.authorization_tail_last_s or trace.switch_chain_last_s
            if authorization == switch_peers and 0 < seconds - previous <= 5:
                trace.authorization_tail_samples += 1
                trace.authorization_tail_last_s = seconds
            else:
                switch_peers = None
        _chooser_registration(slot, ui, trace)
        if _setup_worker_query(slot, ui):
            trace.setup_worker_queries += 1
        match = _SETUP_STACK.search(slot)
        if not match or match[1] != ui.get("setup"):
            continue
        slide, image = int(match[2], 16), int(match[3], 16)
        if not image:
            continue
        if wait := _login_wait(slot, match, slide, image):
            phase, pid = wait
            if phase == "account":
                trace.account_samples += 1
                if trace.account_first_s is None:
                    trace.account_first_s = seconds
                trace.account_last_s = seconds
            else:
                trace.switch_samples += 1
                if trace.switch_first_s is None:
                    trace.switch_first_s = seconds
                trace.switch_last_s = seconds
                switch_peers = None
                trace.authorization_tail_samples = 0
                trace.authorization_tail_last_s = None
            service = _U_STACK.search(slot)
            if (service and service[1] == pid and int(service[3], 16) and pid != ui.get("chooser")
                    and re.findall(r"^STKU p(\d+) cache\+", slot, re.M) == [pid]):
                trace.login_service_samples += 1
                if phase == "switch" and authorization and pid not in authorization and _admin_sleep(slot, service):
                    switch_peers = authorization
                    trace.switch_chain_samples += 1
                    if trace.switch_chain_first_s is None:
                        trace.switch_chain_first_s = seconds
                    trace.switch_chain_last_s = seconds
        frames = tuple(int(address, 16) for row in match.groups()[3:] for address in row.split())
        expected = (slide + 0x18A69BA0C, image + 0xC484, image + 0xB6E0)
        trace.valid_samples += 1
        if any(frames[i:i + 3] == expected for i in range(len(frames) - 2)):
            trace.hits += 1
            if trace.first_s is None:
                trace.first_s = seconds
            trace.last_s = seconds
        elif frames[-2:] == expected[:2]:
            trace.truncated += 1
        elif peer := _registration_peer(slot, match, frames, slide, image):
            trace.network_samples += 1
            service = _SERVICE_STACK.search(slot)
            if service and service[1] == peer and int(service[3], 16):
                trace.network_service_samples += 1
                if _activation_query(slot, service):
                    trace.activation_query_samples += 1
            if trace.network_first_s is None:
                trace.network_first_s = seconds
            trace.network_last_s = seconds
    return trace


def activation_status(ui):
    """Summarize the exec/exit counters even when a service exited between snapshots."""
    keys = ("actruns", "actexits", "actstatus")
    if not all(ui.get(key, "").isdecimal() for key in keys):
        return None
    runs, exits, status = (int(ui[key]) for key in keys)
    report = f"[mobileactivationd] 启动={runs} 退出={exits}"
    if exits:
        signal = status & 0x7f
        report += f" 最近状态={status:#x}"
        if signal == 0:
            report += f" 退出码={(status >> 8) & 0xff}"
        elif signal != 0x7f:
            report += f" 信号={signal}"
    return report


def has_visible_content(pixels, desktop=False):
    # Skip the top sensor cutout and ignore the reserved GOP byte. A tiny
    # spinner or cursor alone must not pass even the initial display check.
    samples = (pixel for y in range(45, HEIGHT, 3)
               for pixel in struct.iter_unpack("<I", pixels[y * STRIDE:(y + 1) * STRIDE]))
    colors = Counter(pixel[0] & 0xffffff for pixel in samples)
    count = sum(colors.values())
    different = count - colors.most_common(1)[0][1]
    return different * (100 if desktop else 1000) >= count


def _session_pids(ui):
    # BootLog emits zero for an absent process and only tracks PIDs above 1.
    pids = tuple(ui.get(key, "") for key in _SESSION_PROCESSES)
    if any(pid == "1" or not re.fullmatch(r"0|[1-9][0-9]{0,4}", pid) for pid in pids):
        raise ValueError("桌面会话 PID 记录缺失或无效")
    live = [pid for pid in pids if pid != "0"]
    if len(set(live)) != len(live):
        raise ValueError("桌面会话的不同进程 PID 重复")
    return pids


def display_generation(state, *, direct=False):
    """Count completed transfers or confirmed physical flips, never software vsyncs."""
    key = "direct" if direct else "copy"
    count = state.get(key, "")
    if not re.fullmatch(r"[0-9]{1,10}", count) or int(count) > 0xffffffff:
        raise ValueError(f"缺少有效的 GOP {key} 计数")
    return int(count)


def _check_desktop(readings, frame, alert, *, direct=False):
    now, ui, gop = readings[-1]
    if (any(int(ui.get(key, "0")) < 2 for key in ("ws", "login", "finder", "dock"))
            or ui.get("setup") != "0" or ui.get("chooser") != "0"):
        raise ValueError("桌面进程未全部运行或仍在初始设置" + alert)

    shot = gop["shot"]
    published = next(i for i, (_, _, state) in enumerate(readings) if state.get("shot") == shot)
    if published == 0 or len(readings) - published < 6 or now - readings[published][0] < 10:
        raise ValueError("缺少抓帧前的观测或抓帧后十秒的稳定桌面会话")

    # Walk back through the entire current session. A missing PID cannot
    # establish a transition, nor can the start of a truncated ring.
    session = _session_pids(ui)
    for boundary in range(len(readings) - 2, -1, -1):
        if _session_pids(readings[boundary][1]) != session:
            break
    else:
        raise ValueError("缺少可确认的桌面会话切换前观测")
    if boundary >= published - 1:
        raise ValueError("抓帧前后桌面会话发生切换或观测时间异常")

    # BootLog samples the frame count before exporting and publishes the
    # result on the next tick, possibly after more presents.
    previous = 0
    previous_time = -1
    for index, (timestamp, item, state) in enumerate(readings):
        if index < boundary and not state:
            continue  # No GOP row before the driver starts.
        generation = display_generation(state, direct=direct)
        if previous > generation:
            raise ValueError("显示帧计数回退")
        # The process list is sampled just after GOP. A redraw on the login
        # page can still be the newest copy in the first complete desktop slot.
        if index in (boundary, boundary + 1) and frame <= generation:
            raise ValueError("GOP 导出仍是桌面会话确认前的旧帧")
        if index == published and not previous <= frame <= generation:
            raise ValueError("抓帧号超出导出前后两次显示帧计数范围")
        previous = generation
        if index < boundary:
            continue
        # At the boundary the GOP can still name the last client after it exited.
        if timestamp <= previous_time or (index > boundary and state.get("ws") != item["ws"]):
            raise ValueError("抓帧前后桌面会话发生切换或观测时间异常")
        # Extended RAM trials use 4s ticks until the final 35s. The export
        # and subsequent ticks use 2s. Allow one second for clock rounding.
        max_gap = 3 if index >= published else 5
        if index > boundary and timestamp - previous_time > max_gap:
            raise ValueError(f"桌面采样中断，前一次为 {previous_time}s，本次为 {timestamp}s")
        previous_time = timestamp
        expected_shot = shot if index >= published else "0/0/00000000"
        if state.get("shot") != expected_shot:
            raise ValueError("桌面抓帧前后 GOP 导出标识缺失或不一致")


def usb_fields(slot):
    records = re.findall(r"^\[q8b-usb\] (.*)$", slot, re.M)
    if not records:
        return {}
    if len(records) != 1:
        raise ValueError("同一时刻出现多份 USB 主控快照")
    words = records[0].split()
    fields = dict(word.split("=", 1) for word in words)
    if not fields or len(fields) != len(words):
        raise ValueError("USB 记录为空或字段重复")
    return fields


def check_usb_input(slots):
    """Require native USB activity during login, with no virtual HID input."""
    previous = None
    keyboard = pointer = False
    for seconds, ui, _, slot in slots:
        if _ORDERLY_REBOOT.search(slot):
            break
        virtual = re.findall(r"^\[q8b-hid\] .*? reports=(\d+) errors=(\d+) ", slot, re.M)
        if (ui.get("login", "0") != "0" or "[q8b-hid]" in slot) and virtual != [("0", "0")]:
            raise ValueError(f"串口键鼠报告非零或记录不完整 t={seconds}s")
        usb = usb_fields(slot)
        if not usb:
            previous = None
            continue
        if int(usb["drop"]):
            raise ValueError(f"USB 输入队列有丢弃 t={seconds}s")
        if (usb["stage"] != "10" or int(usb["clients"]) < 2 or not int(usb["open"])
                or not int(usb["kbd"]) or not int(usb["mouse"]) or ui.get("login", "0") == "0"
                or ui.get("ws", "0") == "0" or (int(usb["rx"]) and not int(usb["pair"]))):
            previous = None
            continue
        counts = int(usb["ke"]), int(usb["pe"])
        if min(counts) < 0 or max(counts) > 0xffffffff:
            raise ValueError("USB 事件计数超出范围")
        if previous and 0 < seconds - previous[0] <= 5 and previous[1] == usb["clients"]:
            last_key, last_pointer = previous[2]
            if counts[0] >= last_key and counts[1] >= last_pointer:
                if ui.get("finder") == ui.get("dock") == "0" and counts[0] > last_key:
                    keyboard = True
                if counts[1] > last_pointer:
                    pointer = True
        previous = seconds, usb["clients"], counts
    if not keyboard or not pointer:
        raise ValueError("需要桌面出现前的实体键盘事件和同轮实体指针事件")
    print("[USB HID] 登录阶段的实体键盘和同轮指针事件增量已确认，串口键鼠报告为零")


def check_usb(window, header, tag, end):
    """Check live MP hardware and native USB HID bindings before teardown."""
    recent = []
    required = {"stage", "dma", "pm", "slot", "cb", "id", "hcs", "cmd", "sts", "irq", "ports", "dev",
                "ifs", "hid", "kbd", "mouse", "open", "rx", "pair", "clients", "ke", "pe", "drop",
                "fsr", "hubs", "src", "storms"}
    for seconds, _, _, slot in _slots(window, header, tag):
        if seconds > end:
            break
        fields = usb_fields(slot)
        if not fields:
            recent.clear()
            continue
        if not required <= fields.keys():
            raise ValueError(f"USB 记录缺少字段 t={seconds}s")
        if int(fields["fsr"], 16) or int(fields["storms"]):
            raise ValueError(f"USB DMA 错误或中断风暴 t={seconds}s {fields}")
        recent.append((seconds, fields))
    if len(recent) < 3 or recent[-1][0] != end:
        raise ValueError("缺少连续三次同轮 USB 主控观测")
    for seconds, fields in recent[-3:]:
        if (fields["stage"] != "10" or fields["dma"] != "0" or fields["pm"] != "3"
                or fields["slot"] != "8" or not 1 <= int(fields["cb"]) <= 100 or fields["cb"] == "6"
                or fields["id"] != "33313130" or fields["hcs"] != "6000340"
                or int(fields["cmd"], 16) & 5 != 5 or int(fields["sts"], 16) & 0x1805
                or int(fields["irq"]) <= 0 or int(fields["ports"]) < 6 or fields["src"] != "7"):
            raise ValueError(f"USB MP 主控未稳定运行 t={seconds}s {fields}")
        if (not all(int(fields[key]) > 0 for key in ("dev", "ifs", "hid", "kbd", "mouse", "open"))
                or (int(fields["rx"]) and (int(fields["pair"]) < 1 or int(fields["open"]) < 2))):
            raise ValueError(f"实体 USB 键盘和鼠标尚未同时绑定并打开 t={seconds}s {fields}")
    print(f"[USB HID] t={end}s 主控和键鼠已绑定，设备 {fields['dev']}，Hub {fields['hubs']}，"
          f"接收器 {fields['rx']}，键盘 {fields['kbd']}，鼠标 {fields['mouse']}，"
          f"打开接口 {fields['open']}，事件队列 {fields['clients']}，"
          f"键盘事件 {fields['ke']}，指针事件 {fields['pe']}，丢弃 {fields['drop']}")


def graphics(directory: Path, window, h, trial, desktop):
    tag = trial["tag"]
    if not trial.get("display") or trial.get("profile") not in ("data-resume", "m3b-resume"):
        raise ValueError("需要 M4 续启试验记录")
    timers = re.findall(r"(?:^| )autoreset=(\d+)(?= |$)", trial.get("boot_args", ""))
    autoreset = int(timers[0]) if len(timers) == 1 else None
    native = (desktop and trial.get("gpu_mode") == 4 and trial.get("gpu_drain_report") is True
              and trial.get("metal_shader_test") is True)
    readings = list(samples(window, h, tag, autoreset=autoreset, native_desktop=native))
    if not readings:
        raise ValueError("缺少图形观测")
    now, ui, gop = readings[-1]
    teardown = min(h["slots_written"], h["slot_count"]) - len(readings)
    if teardown:
        print(f"[Trial] 有序关机前最后一次采样 t={now}s，关机阶段快照={teardown}")
    print(f"[Trial] t={now}s", ui, gop)
    if report := activation_status(ui):
        print(report)
    if not gop or gop["stage"] != "10" or int(gop["reg"]) < 1:
        raise ValueError("GOP 显示服务尚未完成注册")
    status, frame, checksum = gop.get("shot", "").split("/")
    from adreno_gpu_log import check_gpu
    from dpu_scanout_log import check_dpu
    direct = trial.get("dpu_mode") in (2, 3)
    if (status != "1" or int(frame) != h.get("export_generation")
            or not 0 < int(frame) <= display_generation(gop, direct=direct)):
        check_gpu(trial, _slots(window, h, tag), now)
        check_dpu(trial, _slots(window, h, tag), now, directory=directory)
        raise ValueError("缺少本次已完成的 GOP 帧导出")
    check_export(h, 31246080)
    pixels = read_frame((directory / "display.bin").read_bytes(), tag, int(checksum, 16))
    png = directory / "display.png"
    write_png(png, pixels)
    output = "DPU" if direct else "GOP"
    print(f"[{output}] {WIDTH}x{HEIGHT} frame={frame} adler32={checksum} {png}")
    check_gpu(trial, _slots(window, h, tag), now, directory=directory)
    check_dpu(trial, _slots(window, h, tag), now, directory=directory,
              messages=_messages(window, h) if direct else None, export_generation=int(frame))
    if "q8b-usb=1" in trial.get("boot_args", "").split():
        check_usb(window, h, tag, now)
    trace = diagnose_setup_trace(window, h, tag)
    if trial.get("login_trace") and trial.get("ram_trial") == "setup":
        from login_diagnostics import report_login_session
        from ram_trial_binding import configured_seed
        report_login_session(window, h, tag, configured=bool(configured_seed(trial)) and not trial.get("ram_first_install"))
    alert = ""
    if trace.valid_samples:
        if trace.hits:
            alert = f" NO_OWNERS_ALERT 首次={trace.first_s}s 末次={trace.last_s}s"
        print(f"[Setup 26C5035r]{alert} 完整命中={trace.hits} 疑似截断={trace.truncated} "
              f"有效样本={trace.valid_samples}")
    if trace.chooser_peers:
        print(f"[Language Chooser] 语言选择器工作线程指向 mdmclient 的快照={trace.chooser_peers} "
              f"同槽对端等待 getUCRTDEPEnrollmentState={trace.chooser_queries} "
              f"其中主线程 RenderBox 同步排队={trace.chooser_render_queue_waits}")
        print(f"[Language Chooser] 同槽主线程绘制等待 MPSImage={trace.chooser_image_waits} "
              f"RenderBox={trace.chooser_render_waits}")
    if trace.setup_worker_queries:
        print(f"[Setup] 工作线程与同槽注册查询配对={trace.setup_worker_queries} "
              f"主线程等待网络页查询={trace.network_samples}")
    if trace.network_samples:
        print(f"[Setup] 网络设置等待 mdmclient 回复设备注册查询，命中={trace.network_samples} "
              f"首次={trace.network_first_s}s 末次={trace.network_last_s}s "
              f"同一快照对端 PID 匹配的服务栈={trace.network_service_samples} "
              f"其中工作线程同步等待 getUCRTDEPEnrollmentState={trace.activation_query_samples}")
    if trace.login_samples:
        print(f"[Setup] 工作线程同步等待 mbsystemadministration 的快照={trace.login_samples} "
              f"首次={trace.login_first_s}s 末次={trace.login_last_s}s "
              f"同槽 STKU 主线程 PID 匹配={trace.login_service_samples}")
        if trace.account_samples:
            print(f"[Setup] 建账等待={trace.account_samples} "
                  f"首次={trace.account_first_s}s 末次={trace.account_last_s}s")
        if trace.switch_samples:
            print(f"[Setup] 会话切换等待={trace.switch_samples} "
                  f"首次={trace.switch_first_s}s 末次={trace.switch_last_s}s")
            interval = ""
            if trace.switch_chain_samples:
                interval = f" 首次={trace.switch_chain_first_s}s 末次={trace.switch_chain_last_s}s"
            print(f"[Setup] 快速用户切换三方同槽等待={trace.switch_chain_samples}{interval} "
                  "（设置助理、mbsystemadministration sleep、loginwindow AuthorizationCopyRights）")
            if trace.authorization_tail_samples:
                extra = trace.authorization_tail_last_s - trace.switch_last_s
                print(f"[Setup] 切换末次命中后 loginwindow 仍等待同一 authd，"
                      f"连续快照={trace.authorization_tail_samples} 末次={trace.authorization_tail_last_s}s "
                      f"延续={extra}s")
    if not has_visible_content(pixels, desktop):
        raise ValueError(f"{output} 画面接近纯色，缺少可见界面内容" + alert)
    if int(ui.get("ws", "0")) < 2 or ui["ws"] != gop.get("ws") or int(gop["open"].split("/")[0]) < 1:
        raise ValueError("缺少当前 WindowServer 打开显示服务的证据")
    if (int(gop["surface"]) < 1 or (not direct and not sum(map(int, gop["cpu"].split("/"))))
            or int(gop["retire"]) < 1 or int(gop["fail"])):
        raise ValueError("缺少有效 IOSurface 显示与完成回调，或存在传输错误")
    if desktop:
        _check_desktop(readings, int(frame), alert, direct=direct)
        print(f"[Trial] 桌面进程持续运行，需查看同轮 {output} 画面确认桌面内容")
