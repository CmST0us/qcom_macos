#!/usr/bin/env python3
"""Verify one Q8B hardware video round trip against the recovered boot window."""
import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
import m4_timeline as timeline  # noqa: E402
from m6_radio import ram_capture  # noqa: E402


def one(pattern, text, label):
    matches = list(re.finditer(pattern, text, re.M))
    if len(matches) != 1:
        raise ValueError(f"{label} 需要一条有效记录，实际 {len(matches)} 条")
    return matches[0]


def check_probe(messages):
    launch = one(r"exec: pid ([1-9]\d{0,4}) q8b-video$", messages, "q8b-video 启动")
    pid = launch[1]
    exit_event = one(r"exit: pid (\d+) q8b-video status (.*)$", messages, "q8b-video 退出")
    if exit_event[1] != pid:
        raise ValueError("视频自测启动与退出 PID 不一致")
    prefix = rf"^\[ *\d+\.\d+\]: \[q8b-vt\] pid={pid} \[q8b-video\] "
    if messages.count("[q8b-video] ") != 3 or messages.count("[q8b-vt] ") != 3:
        raise ValueError("视频自测报告不完整或混入其他进程")
    rows = []
    previous = launch.end()
    for codec in ("h264", "hevc"):
        result = one(prefix + rf"codec={codec} (.*)$", messages, codec)
        row = re.fullmatch(r"width=(\d+) height=(\d+) frames=12 enc_hw=1 dec_hw=1 "
                           r"encoded=12 decoded=12 verified=12 bytes=([1-9]\d*) stage=done status=0 rc=0", result[1])
        if not row or result.start() <= previous:
            raise ValueError(f"{codec} 未通过硬件编码、解码及逐帧像素核对，{result[1]}")
        previous = result.end()
        rows.append((codec, int(row[1]), int(row[2]), int(row[3])))
    done = one(prefix + r"done=1 passed=2 total=2 rc=0$", messages, "视频自测汇总")
    if not previous < done.start() < exit_event.start():
        raise ValueError("视频报告超出进程生命周期")
    if exit_event[2] != "0":
        raise ValueError(f"q8b-video 进程异常结束，{exit_event[0]}")
    if rows[0][1:3] != rows[1][1:3] or rows[0][1:3] not in ((640, 480), (1920, 1080)):
        raise ValueError("视频测试尺寸不一致")
    return rows


def check_hardware(slot, *, resume=False):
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
    if (stage != 2 or not opens or not calls or rejected or sessions < 4 or submitted < 48 or submitted != returned
            or dropped or errors):
        raise ValueError(f"VideoToolbox 会话异常，{vt[0]}")
    hfi = one(r"^\[video hfi\] enc=(\d+)/(\d+) dec=(\d+)/(\d+)$", slot, "Iris 固件完成事件")
    if min(map(int, hfi.groups())) < 12:
        raise ValueError(f"固件回包不足，{hfi[0]}")
    media = one(r"^\[video media\] (.*)$", slot, "编解码设备")
    counts = media[1].split()
    if (len(counts) != 14 or int(counts[0]) < 4 or counts[0] != counts[1]
            or int(counts[11]) < 48 or counts[12] != "0" or counts[4] != "0"):
        raise ValueError(f"设备回收或帧错误，{media[0]}")
    return fields[17], hfi[0], vt[0], suspended, resumed


def verify(tag):
    timeline._check_tag(tag)
    _, slots, messages, trial = ram_capture(timeline.CAPTURES / tag, tag, video=True)
    text = messages.decode(errors="replace")
    rows = check_probe(text)
    if rows[0][2] != trial.get("video_height", 480):
        raise ValueError("视频回读尺寸与本轮签名自测程序的配置不一致")
    resume = trial.get("video_resume", False)
    if type(resume) is not bool:
        raise ValueError("视频恢复试验标志无效")
    firmware, hfi, vt, suspended, resumed = check_hardware(slots[-1].text, resume=resume)
    if resume:
        print(f"[M7] suspend={suspended} resume={resumed} firmware_errors=0")
    elif "[video fw error]" in slots[-1].text:
        print("[M7] 历史采集含固件错误记录，仅验收编解码回环")
    for codec, width, height, size in rows:
        print(f"[M7] {codec} {width}x{height} {size} bytes, encoded=12 decoded=12 verified=12")
    print(f"[M7] {firmware} {hfi} {vt}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tag", required=True)
    args = parser.parse_args()
    try:
        verify(args.tag)
    except (OSError, ValueError, KeyError, TypeError) as error:
        sys.exit(f"[M7 video] FAIL  {error}")
    print(f"[M7 video] {args.tag} PASS")
