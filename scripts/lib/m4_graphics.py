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


def samples(window, h, tag):
    for seconds, ui, gop, _ in _slots(window, h, tag):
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


# BootUiTraceProbe emits three rows of eight return addresses for the main
# thread. Keep them together so a missing row cannot pull in another stack.
_FRAME_ROW = r"((?: [0-9a-fA-F]{1,16}){8})"
_SETUP_STACK = re.compile(
    r"^STKB p([1-9][0-9]*) cache\+([0-9a-fA-F]{1,16}) image=([0-9a-fA-F]{1,16}) "
    r"(?:[^\n]* )?fperr=0(?: [^\n]*)?\n(?:STKB trap=[^\n]*\n)?"
    rf"STKB 01{_FRAME_ROW}\nSTKB 09{_FRAME_ROW}\nSTKB 17{_FRAME_ROW}$", re.M)


def _waiting_for_registration(slot, match, frames, slide, image):
    # A background cloud-configuration request can precede this page by minutes.
    # Require synchronous XPC on the main thread, the page's call chain, and the
    # same peer identified by name in this sample's thread groups.
    peer = re.search(r" peer=(\d+)/e[05]\b", match[0].split("\n", 1)[0])
    if not peer or slide + 0x184BBD594 not in frames:
        return False
    if not re.search(rf"^STKB#\d+ x\d+ p{peer[1]}\(mdmclient\) ", slot, re.M):
        return False
    # CloudConfigurationManager, NetworkingManager, HowDoYouConnectController.
    chain = tuple(image + offset for offset in (0x8518C, 0x85240, 0x69BB0, 0x607FC))
    return any(frames[i:i + len(chain)] == chain for i in range(len(frames) - len(chain) + 1))


def diagnose_setup_trace(window, h, tag):
    """Identify the observed 26C5035r Setup waits in valid main-thread samples."""
    trace = SetupTrace()
    # The trial manifest has no OS build. Use only this boot's live message
    # bytes, including the case where the SystemCryptex name crosses the ring end.
    start = h.get("msg_first", 0) * BLOCK
    messages = window[start:start + h.get("msg_bytes", 0)]
    if messages and h.get("msg_mode") == 1 and h["msg_head"] > len(messages):
        head = h["msg_head"] % len(messages)
        messages = messages[head:] + messages[:head]
    builds = re.findall(rb"mount-complete volume FizzSeedUpdate(\w+)\.arm64eSystemCryptex,", messages)
    if set(builds) != {b"26C5035r"}:
        return trace

    for seconds, ui, _, slot in _slots(window, h, tag):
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
        elif _waiting_for_registration(slot, match, frames, slide, image):
            trace.network_samples += 1
            if trace.network_first_s is None:
                trace.network_first_s = seconds
            trace.network_last_s = seconds
    return trace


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
    readings = list(samples(window, h, tag))
    if not readings:
        raise ValueError("缺少图形观测")
    now, ui, gop = readings[-1]
    print(f"[M4] t={now}s", ui, gop)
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
    if trace.network_samples:
        print(f"[M4 Setup] 网络设置等待 mdmclient 回复设备注册查询，命中={trace.network_samples} "
              f"首次={trace.network_first_s}s 末次={trace.network_last_s}s")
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
