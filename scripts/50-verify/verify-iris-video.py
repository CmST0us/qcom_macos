#!/usr/bin/env python3
"""Verify one Q8B hardware video round trip against the recovered boot window."""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import boot_observation_timeline as timeline  # noqa: E402
from resident_package_policy import video_4k60_profile, video_hdr10_profile  # noqa: E402
from mt7925_radio_verify import ram_capture  # noqa: E402


def one(pattern, text, label):
    matches = list(re.finditer(pattern, text, re.M))
    if len(matches) != 1:
        raise ValueError(f"{label} 需要一条有效记录，实际 {len(matches)} 条")
    return matches[0]


def check_probe(messages, *, uhd=False, hdr10=False):
    launch = one(r"exec: pid ([1-9]\d{0,4}) QcomMacosVideo$", messages, "QcomMacosVideo 启动")
    pid = launch[1]
    exit_event = one(r"exit: pid (\d+) QcomMacosVideo status (.*)$", messages, "QcomMacosVideo 退出")
    if exit_event[1] != pid:
        raise ValueError("视频自测启动与退出 PID 不一致")
    prefix = rf"^\[ *\d+\.\d+\]: \[q8b-vt\] pid={pid} \[q8b-video\] "
    codecs = ("hevc",) if hdr10 else ("h264", "hevc")
    total = len(codecs)
    if messages.count("[q8b-video] ") != total + 1 or messages.count("[q8b-vt] ") != total + 1:
        raise ValueError("视频自测报告不完整或混入其他进程")
    rows = []
    count = 600 if uhd else 12
    times = r" fps=60 enc_ns=([1-9]\d*) dec_ns=([1-9]\d*)" if uhd else ""
    if hdr10:
        times += r" depth=10 sps=1 sei=3 pixels10=600"
    previous = launch.end()
    for codec in codecs:
        result = one(prefix + rf"codec={codec} (.*)$", messages, codec)
        row = re.fullmatch(rf"width=(\d+) height=(\d+) frames={count} enc_hw=1 dec_hw=1 "
                           rf"encoded={count} decoded={count} verified={count} bytes=([1-9]\d*) stage=done status=0 rc=0"
                           + times, result[1])
        if not row or result.start() <= previous:
            raise ValueError(f"{codec} 未通过硬件编码、解码及逐帧像素核对，{result[1]}")
        previous = result.end()
        rows.append((codec, *map(int, row.groups())))
    done = one(prefix + rf"done=1 passed={total} total={total} rc=0$", messages, "视频自测汇总")
    if not previous < done.start() < exit_event.start():
        raise ValueError("视频报告超出进程生命周期")
    if exit_event[2] != "0":
        raise ValueError(f"QcomMacosVideo 进程异常结束，{exit_event[0]}")
    sizes = ((3840, 2160),) if uhd else ((640, 480), (1920, 1080))
    if rows[0][1:3] != rows[-1][1:3] or rows[0][1:3] not in sizes:
        raise ValueError("视频测试尺寸不一致")
    return rows


def check_hardware(slot, *, resume=False, uhd=False, hdr10=False):
    platform = one(r"^\[video\] (.*)$", slot, "VPU 平台")
    fields = platform[1].split(maxsplit=17)
    if (len(fields) != 18 or fields[:2] != ["6", "0"] or not int(fields[2], 16)
            or min(int(fields[3]), int(fields[4])) <= 0 or fields[6:8] != ["0", "0"]
            or fields[10:15] != ["0", "0", "0/0", "7", "0"]
            or fields[16] != "0" or not fields[17].startswith("video-firmware.2.4.2")):
        raise ValueError(f"VPU 固件、时钟、中断或 SMMU 异常，{platform[1]}")
    suspended, resumed = map(int, fields[8:10])
    if resume and (resumed < 1 or suspended <= resumed or "[video fw error]" in slot):
        raise ValueError(f"VPU 跨会话恢复或固件检查失败，suspend={suspended} resume={resumed}")
    vt = one(r"^\[video vt\] (\d+) (\d+) (\d+) (\d+) \| (\d+) (\d+) (\d+) (\d+) (\d+) (\d+)/(-?\d+)$",
             slot, "VideoToolbox 服务")
    stage, opens, calls, rejected, sessions, submitted, returned, dropped, errors, _, _ = map(int, vt.groups())
    minimum_sessions = 2 if hdr10 else 4
    if (stage != 2 or not opens or not calls or rejected or sessions < minimum_sessions or submitted < 48 or submitted != returned
            or dropped or errors):
        raise ValueError(f"VideoToolbox 会话异常，{vt[0]}")
    hfi = one(r"^\[video hfi\] enc=(\d+)/(\d+) dec=(\d+)/(\d+)$", slot, "Iris 固件完成事件")
    completed = list(map(int, hfi.groups()))
    if not uhd and min(completed) < 12:
        raise ValueError(f"固件回包不足，{hfi[0]}")
    media = one(r"^\[video media\] (.*)$", slot, "编解码设备")
    counts = media[1].split()
    if (len(counts) != 14 or int(counts[0]) < minimum_sessions or counts[0] != counts[1]
            or int(counts[11]) < 48 or counts[12] != "0" or counts[4] != "0"):
        raise ValueError(f"设备回收或帧错误，{media[0]}")
    expected = [0, 600, 0, 600] if hdr10 else [600] * 4
    if uhd and (submitted != sum(expected) or completed != expected
                or counts[9] != str(submitted) or counts[11] != str(submitted) or counts[6] != "0"):
        raise ValueError(f"4K60 的 VT、HFI、IrisMedia 帧数或队列异常，{vt[0]} {hfi[0]} {media[0]}")
    if hdr10:
        if int(counts[7], 16) != 0x000A000A or int(counts[8], 16) not in (0x0F000870, 0x0F000880):
            raise ValueError(f"固件回报的亮度、色度位深或分辨率不符，{media[0]}")
        layout = one(r"^\[video vt log\] \d+ enc p010 (\d+) stride=7680 rows=2176 hdr=1f$",
                     slot, "Main10 输入及 HDR10 属性")
        start = one(r"^\[video vt log\] \d+ enc start (\d+) fps=60 bps=20000000 gop=60$",
                    slot, "Main10 编码启动参数")
        capture = one(r"^\[video vt log\] \d+ vt: capture 3840x2176 stride 7680, [1-9]\d* buffers, P010$",
                      slot, "P010 解码输出")
        if layout[1] != start[1] or not layout.start() < start.start() < capture.start():
            raise ValueError("Main10 布局、会话启动和解码输出顺序不一致")
    return fields[17], hfi[0], vt[0], suspended, resumed


def check_rates(rows, slot):
    timing = one(r"^\[video timing\] khz=(\d+)/(\d+)/(\d+) idle_error=0 "
                 r"enc_ns=(\d+)/(\d+) dec_ns=(\d+)/(\d+)$", slot, "Iris 完成计时")
    codec_khz, controller_khz, pll_khz, *spans = map(int, timing.groups())
    if (codec_khz, controller_khz, pll_khz) != (560000, 840000, 1680000):
        raise ValueError(f"VPU 时钟读回异常，{timing[0]}")
    failures = []
    for codec, width, height, size, enc_ns, dec_ns in rows:
        index = 1 if codec == "hevc" else 0
        for direction, duration, span in (("encode", enc_ns, spans[index]), ("decode", dec_ns, spans[index + 2])):
            if not span:
                raise ValueError(f"{codec} {direction} 缺少硬件完成计时")
            # VT covers first submission through drain. HFI records the 599
            # intervals between 600 pictures, independently of guest PTS.
            print(f"[Iris] {codec} {width}x{height} {direction} VT={600e9 / duration:.3f} FPS "
                  f"HFI={599e9 / span:.3f} FPS elapsed_ns={duration} core_khz={codec_khz}")
            if span > duration or duration * 60 > 600_000_000_000 or span * 60 > 599_000_000_000:
                failures.append(f"{codec} {direction}")
    if failures:
        raise ValueError(f"实测吞吐未达到 60 FPS 或计时矛盾，{', '.join(failures)}")


def verify(tag):
    timeline._check_tag(tag)
    _, slots, messages, trial = ram_capture(timeline.CAPTURES / tag, tag, video=True)
    text = messages.decode(errors="replace")
    uhd = video_4k60_profile(trial)
    hdr10 = video_hdr10_profile(trial)
    rows = check_probe(text, uhd=uhd, hdr10=hdr10)
    if rows[0][2] != trial.get("video_height", 480):
        raise ValueError("视频回读尺寸与本轮签名自测程序的配置不一致")
    resume = trial.get("video_resume", False)
    if type(resume) is not bool:
        raise ValueError("视频恢复试验标志无效")
    firmware, hfi, vt, suspended, resumed = check_hardware(slots[-1].text, resume=resume, uhd=uhd, hdr10=hdr10)
    if hdr10:
        print("[Iris] HEVC Main10 P010 BT.2020/PQ HDR10 MDCV+CLLI, verified 600 10-bit pictures")
    if resume:
        print(f"[Iris] suspend={suspended} resume={resumed} firmware_errors=0")
    elif "[video fw error]" in slots[-1].text:
        print("[Iris] 历史采集含固件错误记录，仅验收编解码回环")
    count = 600 if uhd else 12
    for codec, width, height, size, *_ in rows:
        print(f"[Iris] {codec} {width}x{height} {size} bytes, encoded={count} decoded={count} verified={count}")
    print(f"[Iris] {firmware} {hfi} {vt}")
    if uhd:
        check_rates(rows, slots[-1].text)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True)
    args = parser.parse_args()
    try:
        verify(args.tag)
    except (OSError, ValueError, KeyError, TypeError) as error:
        sys.exit(f"[Iris video] FAIL  {error}")
    print(f"[Iris video] {args.tag} PASS")
