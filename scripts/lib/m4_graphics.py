"""Decode Q8B graphics evidence from one BootLog window and its matching GOP export."""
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
            rows[row[1]] = dict(item.split("=", 1) for item in row[2].split())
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


def _check_shutdown(window, h, before, after):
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
        if (not pid or pid == "0" or after.get(key) != "0" or prefix in running
                or not re.search(re.escape(prefix) + rb"(?:0|0x9|0xf)\b", stopping)):
            raise ValueError(f"无法确认 {name} 在有序关机时退出")


def samples(window, h, tag, *, autoreset=None):
    """Keep the sample that triggers the timer, then exclude only confirmed teardown."""
    previous, shot, session = -1, None, {}
    shutdown = False
    for seconds, ui, gop, slot in _slots(window, h, tag):
        if autoreset and _ORDERLY_REBOOT.search(slot):
            # BootLog records the restart only after committing the timer round.
            if previous < autoreset or seconds <= previous or gop.get("shot") != shot or gop.get("fail") != "0":
                raise ValueError("定时关机记录与最后一次图形观测不符")
            _check_shutdown(window, h, session, ui)
            shutdown = True
            previous = seconds
            continue
        if shutdown:
            raise ValueError("有序关机后的图形快照缺少关机标记")
        previous, shot, session = seconds, gop.get("shot"), ui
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
_CHOOSER_STACK = _main_stack("U")
# A worker row holds PC, LR and seven frame addresses. Its continuation
# belongs to the same worker only if both the role and the index match.
_SERVICE_WORKER = re.compile(
    r"^STKT#([1-9]\d*) x[1-9]\d* p-?\d+\([^\n)]*\)((?: [0-9a-fA-F]{1,16}){9})\n"
    r"STKT#\1\+((?: [0-9a-fA-F]{1,16}){1,11})$", re.M)


def _activation_query(slot, service):
    # 26C5035r: getUCRTDEPEnrollmentState:, getUCRTDEPEnrollmentStateMacOS
    # and mdmclient's return from MAEGetUCRTDEPEnrollmentStateMacOSWithError.
    slide, image = int(service[2], 16), int(service[3], 16)
    chain = (slide + 0x207E8F8D4, slide + 0x207E9207C, image + 0x105170)
    for worker in _SERVICE_WORKER.finditer(slot, service.end()):
        frames = tuple(int(addr, 16) for addr in (worker[2] + worker[3]).split())
        for i in range(len(frames) - 2):
            if frames[i:i + 3] == chain and slide + 0x184BBD594 in frames[:i]:
                return True
    return False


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
    main = _CHOOSER_STACK.search(slot)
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
    """Identify the observed 26C5035r Setup waits in valid main-thread samples."""
    trace = SetupTrace()
    # The trial manifest has no OS build. Use the mounted SystemCryptex.
    messages = _messages(window, h)
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages)
    if set(builds) != {b"26C5035r"}:
        return trace

    for seconds, ui, _, slot in _slots(window, h, tag):
        _chooser_registration(slot, ui, trace)
        if _setup_worker_query(slot, ui):
            trace.setup_worker_queries += 1
        match = _SETUP_STACK.search(slot)
        if not match or match[1] != ui.get("setup"):
            continue
        slide, image = int(match[2], 16), int(match[3], 16)
        if not image:
            continue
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
    report = f"[M4 mobileactivationd] 启动={runs} 退出={exits}"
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


def graphics(directory: Path, window, h, trial, desktop):
    tag = trial["tag"]
    if not trial.get("display") or trial.get("profile") != "m3b-resume":
        raise ValueError("需要 M4 续启试验记录")
    timers = re.findall(r"(?:^| )autoreset=(\d+)(?= |$)", trial.get("boot_args", ""))
    autoreset = int(timers[0]) if len(timers) == 1 else None
    readings = list(samples(window, h, tag, autoreset=autoreset))
    if not readings:
        raise ValueError("缺少图形观测")
    now, ui, gop = readings[-1]
    teardown = min(h["slots_written"], h["slot_count"]) - len(readings)
    if teardown:
        print(f"[M4] 有序关机前最后一次采样 t={now}s，关机阶段快照={teardown}")
    print(f"[M4] t={now}s", ui, gop)
    if report := activation_status(ui):
        print(report)
    if not gop or gop["stage"] != "10" or int(gop["reg"]) < 1:
        raise ValueError("GOP 显示服务尚未完成注册")
    status, frame, checksum = gop["shot"].split("/")
    if status != "1" or int(frame) != h.get("export_generation") or not 0 < int(frame) <= int(gop["copy"]):
        raise ValueError("缺少本次已完成的 GOP 帧导出")
    check_export(h, 31246080)
    pixels = read_frame((directory / "display.bin").read_bytes(), tag, int(checksum, 16))
    png = directory / "display.png"
    write_png(png, pixels)
    print(f"[GOP] {WIDTH}x{HEIGHT} frame={frame} adler32={checksum} {png}")
    trace = diagnose_setup_trace(window, h, tag)
    alert = ""
    if trace.valid_samples:
        if trace.hits:
            alert = f" NO_OWNERS_ALERT 首次={trace.first_s}s 末次={trace.last_s}s"
        print(f"[M4 Setup 26C5035r]{alert} 完整命中={trace.hits} 疑似截断={trace.truncated} "
              f"有效样本={trace.valid_samples}")
    if trace.chooser_peers:
        print(f"[M4 Chooser] 语言选择器工作线程指向 mdmclient 的快照={trace.chooser_peers} "
              f"同槽对端等待 getUCRTDEPEnrollmentState={trace.chooser_queries} "
              f"其中主线程 RenderBox 同步排队={trace.chooser_render_queue_waits}")
        print(f"[M4 Chooser] 同槽主线程绘制等待 MPSImage={trace.chooser_image_waits} "
              f"RenderBox={trace.chooser_render_waits}")
    if trace.setup_worker_queries:
        print(f"[M4 Setup] 工作线程与同槽注册查询配对={trace.setup_worker_queries} "
              f"主线程等待网络页查询={trace.network_samples}")
    if trace.network_samples:
        print(f"[M4 Setup] 网络设置等待 mdmclient 回复设备注册查询，命中={trace.network_samples} "
              f"首次={trace.network_first_s}s 末次={trace.network_last_s}s "
              f"同一快照对端 PID 匹配的服务栈={trace.network_service_samples} "
              f"其中工作线程同步等待 getUCRTDEPEnrollmentState={trace.activation_query_samples}")
    if not has_visible_content(pixels, desktop):
        raise ValueError("GOP 画面接近纯色，缺少可见界面内容" + alert)
    if not ui or int(ui["ws"]) < 2 or ui["ws"] != gop["ws"] or int(gop["open"].split("/")[0]) < 1:
        raise ValueError("缺少当前 WindowServer 打开显示服务的证据")
    if (int(gop["surface"]) < 1 or not sum(map(int, gop["cpu"].split("/")))
            or int(gop["retire"]) < 1 or int(gop["fail"])):
        raise ValueError("缺少有效 IOSurface CPU 复制与完成回调，或存在传输错误")
    if desktop:
        keys = ("ws", "login", "finder", "dock")
        if any(int(ui[key]) < 2 for key in keys) or ui["setup"] != "0" or ui.get("chooser") != "0":
            raise ValueError("桌面进程未全部运行或仍在初始设置" + alert)
        # BootLog samples the UI just before the export and publishes the
        # completed frame number in the following sample. Check both sides.
        published = next(i for i, (_, _, state) in enumerate(readings) if state.get("shot") == gop["shot"])
        if published == 0 or len(readings) - published < 6 or now - readings[published][0] < 10:
            raise ValueError("缺少抓帧前的观测或抓帧后十秒的稳定桌面会话")
        previous_time = -1
        for timestamp, item, state in readings[published - 1:]:
            if (any(item.get(key) != ui[key] for key in keys) or item.get("setup") != "0" or item.get("chooser") != "0"
                    or state.get("ws") != ui["ws"] or timestamp <= previous_time):
                raise ValueError("抓帧前后桌面会话发生切换或观测时间异常")
            previous_time = timestamp
        print("[M4] 桌面进程持续运行，需查看同轮 GOP 画面确认桌面内容")
