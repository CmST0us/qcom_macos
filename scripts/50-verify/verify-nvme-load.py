#!/usr/bin/env python3
"""离线核验一次 Q8B 装机串口 boot.log 中的 NVMe 桌面负载。"""
import argparse
import json
from pathlib import Path
import runpy
import sys


SCRIPTS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(SCRIPTS / "lib"))
from display_log_decoder import _session_pids  # noqa: E402

UART = runpy.run_path(str(SCRIPTS / "40-deploy/resident-uart-console.py"))
MAX32 = UART["MAX_SEQ"]
MAX64 = (1 << 64) - 1
TOTAL_MIB = 8192
WINDOW_S = 180
WINDOW_MIB = 3072
PAGES_PER_MIB = 256  # Data 每页 4096 字节。
WRITE_KEYS = {"wbegin", "wend", "wpages"}
DESKTOP_KEYS = ("ws", "login", "finder", "dock")
LIVE_KEYS = set("ws login setup chooser finder dock frame logstate rounds logerr rooterr dataerr wrmib".split())
SCOPE = "串口仅核验桌面负载。文件完成须另验 QcomMacosIO run 的结果，check 复核完成标记和末轮样本。"


def receipt(row):
    match = UART["RECEIPT"].fullmatch(row)
    if not match or not match[1]:
        raise ValueError("QBH1 格式或健康掩码无效")
    tag, attempt = match[1], match[2]
    ready, rounds, data, header, uptime = map(int, match.groups()[2:])
    if (not int(attempt, 16) or tag[4:] != attempt[-8:] or not 3 <= ready <= rounds <= MAX32
            or data != header + 2 or not 0 < uptime <= MAX32):
        raise ValueError("QBH1 启动标签、轮次、Data 或时间无效")
    return dict(attempt="0x" + attempt.decode(), rounds=rounds, ready=ready, uptime=uptime)


def live(body, previous):
    match = UART["LIVE"].fullmatch(body)
    if not match or int(match[1]) > MAX32:
        raise ValueError("LIVE 格式无效")
    fields = UART["telemetry"](match[2], UART["UI_KEYS"], rb"\d{1,20}")
    if UART["counters"](fields) != match[2]:
        raise ValueError("LIVE 存在重复或无效字段")
    ui = {key.decode(): value.decode() for key, value in fields.items()}
    missing = LIVE_KEYS - ui.keys()
    if WRITE_KEYS & ui.keys():
        missing |= WRITE_KEYS - ui.keys()
    if missing:
        raise ValueError("LIVE 缺少 " + ", ".join(sorted(missing)))
    _session_pids(ui)
    values = {key: int(value) for key, value in ui.items()}
    for key, value in values.items():
        if value > (MAX64 if key in WRITE_KEYS else MAX32):
            raise ValueError(f"LIVE {key} 越界")
    if "wpages" in values:
        if values["wbegin"] > values["wend"]:
            raise ValueError("LIVE wbegin 晚于 wend")
        if values["wpages"] // PAGES_PER_MIB != values["wrmib"]:
            raise ValueError("LIVE wpages 与 wrmib 不符")
    values["request"] = int(match[1])  # 最后处理的请求号，空闲时可以重复。
    if previous:
        if ("wpages" in values) != ("wpages" in previous):
            raise ValueError("LIVE 混用新旧格式，缺少同源 wbegin/wend/wpages")
        for key in ("request", "wrmib", "rounds", "wpages"):
            if key in values and values[key] < previous[key]:
                raise ValueError(f"LIVE {key} 回退")
        if "wbegin" in values and (values["wbegin"] < previous["wend"] or values["wbegin"] <= previous["wbegin"]):
            raise ValueError("LIVE wbegin/wend 回退、重叠或停滞")
    return values


def desktop_pids(ui):
    pids = tuple(ui[key] for key in DESKTOP_KEYS)
    if all(pids) and ui["frame"] and not (ui["setup"] or ui["chooser"] or ui.get("restart")):
        return pids


def health(body, previous):
    if not UART["NVME_HEALTH"].fullmatch(body):
        raise ValueError("NVMe SMART 字段缺失或格式无效")
    sample = {}
    for item in body.decode().split()[1:]:
        key, raw = item.split("=")
        values = tuple(int(n, 16 if key == "warning" else 10) for n in raw.split("/"))
        limit = MAX32
        if key in ("k", "peak", "sensor", "limits", "range", "hctm"):
            limit = 0xffff
        elif key in ("media", "unsafe", "errors"):
            limit = MAX64
        elif key in ("read", "written"):
            limit = (1 << 44) - 1  # uint64_t 字节数右移 20 位
        if max(values) > limit:
            raise ValueError(f"SMART {key} 越界")
        sample[key] = values[0] if len(values) == 1 else values
    if not sample["seq"] or not 0 < sample["k"] <= sample["peak"] < 0xffff:
        raise ValueError("SMART seq 或温度样本无效")
    if sample.get("idle") and (sample["apst"] != 1 or not all(sample["ps3"])):
        raise ValueError("空闲表缺少 APST 或 PS3 能力回读")
    if previous is None or sample == previous:
        return sample
    if sample["seq"] <= previous["seq"] or sample["up"] <= previous["up"]:
        raise ValueError("SMART seq 冲突、回退或 up 未递增")
    for key in ("peak", "read", "written", "unsafe", "media", "errors"):
        if sample[key] < previous[key]:
            raise ValueError(f"SMART {key} 回退")
    if sample.get("pauses", 0) < previous.get("pauses", 0):
        raise ValueError("SMART pauses 回退")
    for key in ("events", "secs", "mins", "maxus"):
        if any(new < old for old, new in zip(previous[key], sample[key])):
            raise ValueError(f"SMART {key} 回退")
    return sample


def link(body):
    if not UART["NVME_LINK"].fullmatch(body):
        raise ValueError("NVMe 链路字段缺失或格式无效")
    fields = dict(item.split("=") for item in body.decode().split()[1:4])
    # RadxaQ8BNvmePcie.h 的 FAULT / REPLAY 锁存首错。BLOCKED 仅表示探测提前结束。
    failed = fields["fault"] == "1" or bool(int(fields["checks"], 16) & 0x18000)
    ready = int(fields["csts"], 16) & 3 == 1  # RDY 且无 CFS
    return fields, failed or not ready


def write_window(writes):
    # 首次读取前向下取整，末次读取后向上取整。页数单调，保留最早可用起点。
    left = 0
    best = None
    for right, end in enumerate(writes):
        while left < right and end["wend"] - writes[left]["wbegin"] > WINDOW_S * 1000:
            left += 1
        if left == right:
            continue
        start = writes[left]
        pages = end["wpages"] - start["wpages"]
        if best is None or pages > best["pages"]:
            best = dict(pages=pages, data_mib=pages / PAGES_PER_MIB,
                        start_ms=start["wbegin"], end_ms=end["wend"])
    return best


def measurements(samples, writes):
    # 只用首尾新 SMART 覆盖的 LIVE。其间所有 LIVE 均可作为窗口端点。
    (start, first), (end, last) = samples[0], samples[-1]
    writes = writes[start:end + 1]
    warning = 0
    for _, sample in samples:
        warning |= sample["warning"]
    result = dict(first=first | writes[0], last=last | writes[-1], window=None, warning_or=warning,
                  read_mib=last["read"] - first["read"], written_mib=last["written"] - first["written"])
    if "wpages" in writes[0]:
        pages = writes[-1]["wpages"] - writes[0]["wpages"]
        result.update(data_pages=pages, data_mib=pages / PAGES_PER_MIB, window=write_window(writes))
    else:
        result["data_mib"] = writes[-1]["wrmib"] - writes[0]["wrmib"]
    for key in ("mins", "events", "secs"):
        result[key] = [b - a for a, b in zip(first[key], last[key])]
    if "pauses" in first and "pauses" in last:
        result["pauses"] = last["pauses"] - first["pauses"]
    return result


def replay(rows, mib=TOTAL_MIB):
    tag = boot = ui = previous = snapshot = session = None
    live_count = last_seen = last_fresh = last_progress = 0
    samples = []
    writes = []
    faults = {}
    for number, row in enumerate(rows, 1):
        row = row.rstrip(b"\r\n")
        tagged = UART["TAGGED"].fullmatch(row)
        if not tagged or b"Q8B " in tagged[2]:
            raise ValueError(f"第 {number} 行缺少单一 Q8B 启动标签")
        if tag and tagged[1] != tag:
            raise ValueError(f"第 {number} 行混入其他启动标签")
        tag, body = tagged.groups()
        try:
            if body.startswith(b"QBH1"):
                if boot:
                    raise ValueError("重复 QBH1，要求单次启动")
                boot = receipt(row)
                # 晚接入时，已同步的 QBH1 可以晚于更新的 LIVE 到达。
                last_seen = live_count
            elif body.startswith(b"LIVE"):
                current = live(body, ui)
                live_count += 1
                if boot and current["rounds"] < boot["rounds"]:
                    raise ValueError("LIVE rounds 早于 QBH1")
                if not ui or current["rounds"] != ui["rounds"]:
                    last_progress = live_count
                ui = current
                if boot and "desktop" not in faults:
                    pids = desktop_pids(ui)
                    if session and pids != session:
                        faults.setdefault("desktop", f"第 {number} 行桌面 PID 更换或会话中断")
                    elif pids:
                        session = pids
                        writes.append({key: ui[key] for key in ("rounds", "wrmib", "wbegin", "wend", "wpages")
                                       if key in ui})
                if any(ui[key] for key in ("logerr", "rooterr", "dataerr")) or ui["logstate"] != 2:
                    detail = " ".join(f"{key}={ui[key]}" for key in ("logstate", "logerr", "rooterr", "dataerr"))
                    faults.setdefault("storage", f"第 {number} 行 {detail}")
                # 心跳周期 3 s，日志轮次允许跨过一个心跳。
                if boot and live_count - last_progress >= 2:
                    faults.setdefault("rounds", f"第 {number} 行 rounds 停滞")
            elif body == b"[q8b-nvme-invalid]":
                faults.setdefault("invalid", f"第 {number} 行串口检测到畸形 NVMe 记录")
            elif UART["NVME_FAILURE"].fullmatch(body):
                faults.setdefault("failure", f"第 {number} 行 NVMe 首错 {body.decode()}")
            elif body.startswith(b"[q8b-nvme-link"):
                snapshot, failed = link(body)
                if failed:
                    detail = " ".join(f"{key}={value}" for key, value in snapshot.items())
                    faults.setdefault("link", f"第 {number} 行 NVMe 链路异常 {detail}")
            elif body.startswith(b"[q8b-nvme-health"):
                sample = health(body, previous)
                # QcomMacosConsole 先发 LIVE，随后广播缓存。重复样本不能换绑更新的 wrmib。
                if sample != previous and live_count == last_seen:
                    raise ValueError("SMART 新样本缺少独立 LIVE")
                last_seen = live_count
                if sample == previous:
                    continue
                if previous and sample["media"] != previous["media"]:
                    faults.setdefault("media", f"第 {number} 行 SMART media 增长")
                previous = sample
                last_fresh = live_count
                if session and "desktop" not in faults:
                    samples.append((len(writes) - 1, sample))
            elif b"[q8b-nvme" in body or b"[q8b-ui]" in body or b"QBH1" in body:
                raise ValueError("NVMe 或启动证据格式无效")
        except ValueError as error:
            raise ValueError(f"第 {number} 行 {error}") from None

    errors = list(faults.values())
    report = dict(tag=tag.decode() if tag else None, qbh1=boot, live_count=live_count, link=snapshot,
                  final_live={key: ui[key] for key in sorted(LIVE_KEYS | WRITE_KEYS) if key in ui} if ui else None,
                  samples=len(samples), errors=errors)
    if not boot:
        errors.append("缺少 QBH1")
    if not ui or not desktop_pids(ui):
        errors.append("末次 LIVE 缺少运行中的桌面 Finder/Dock")
    if not snapshot:
        errors.append("缺少 [q8b-nvme-link]")
    if ui and "wpages" not in ui:
        errors.append(f"旧版 LIVE 缺少同源 wbegin/wend/wpages，无法核验 {WINDOW_S} 秒写入窗口")
    if not previous:
        errors.append("缺少 [q8b-nvme-health] SMART 新字段")
    elif len(samples) < 2:
        errors.append("QBH1 后的同一桌面缺少首尾 SMART 新样本")
        report["last"] = previous
    else:
        report.update(measurements(samples, writes))
        if live_count - last_fresh >= 2:
            errors.append("末尾 SMART 停滞或缺失")
        if report["last"]["rounds"] == report["first"]["rounds"]:
            errors.append("首尾 rounds 未前进")
        for key in ("data_mib", "written_mib", "read_mib"):
            if report[key] < mib:
                errors.append(f"{key} 增量 {report[key]} MiB，未达到 {mib} MiB")
        window = report["window"]
        if "data_pages" in report and (not window or window["pages"] < WINDOW_MIB * PAGES_PER_MIB):
            errors.append(f"缺少 {WINDOW_S} 秒内 Data 增量至少 {WINDOW_MIB} MiB 的窗口")
    return report


def summary(report):
    print(f"[NVMe] {report['status']} {report.get('tag') or '-'} 目标={report['target_mib']} MiB "
          f"SMART={report.get('samples', 0)}")
    print(report["scope"])
    if report.get("qbh1") and report.get("final_live"):
        ui = report["final_live"]
        print(f"QBH1={report['qbh1']['attempt']} Finder={ui['finder']} Dock={ui['dock']} "
              f"logerr={ui['logerr']} rooterr={ui['rooterr']} dataerr={ui['dataerr']}")
    if report.get("link"):
        print("NVMe link", " ".join(f"{key}={value}" for key, value in report["link"].items()))
    if "first" in report:
        first, last, window = report["first"], report["last"], report["window"]
        print(f"up={first['up']}..{last['up']}s rounds={first['rounds']}..{last['rounds']} "
              f"Data={report['data_mib']:.18g} MiB read={report['read_mib']} MiB written={report['written_mib']} MiB")
        if window:
            print(f"LIVE 窗口={window['data_mib']:.18g} MiB ({window['pages']} 页) "
                  f"{window['start_ms']}..{window['end_ms']} ms，跨度上限={window['end_ms'] - window['start_ms']} ms")
        print(f"k={first['k']}..{last['k']} peak={last['peak']} K warning={report['warning_or']:#x} "
              f"ps={last['ps']} apst={last['apst']} hctm={last['hctm']} media={first['media']}..{last['media']} "
              f"Δmins={report['mins']} Δevents={report['events']} Δsecs={report['secs']}")
        if "pauses" in report:
            print(f"PS3={last['ps3']} us idle={last['idle']} ms Δpauses={report['pauses']}")
    elif "last" in report:
        last = report["last"]
        print(f"末次 SMART seq={last['seq']} up={last['up']}s k={last['k']} peak={last['peak']} K "
              f"warning={last['warning']:#x} media={last['media']}")
    for error in report["errors"]:
        print(error, file=sys.stderr)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, epilog=SCOPE, allow_abbrev=False)
    parser.add_argument("log", type=Path, metavar="boot.log")
    parser.add_argument("--mib", type=int, default=TOTAL_MIB, help=f"文件目标 MiB，默认及最低 {TOTAL_MIB}")
    parser.add_argument("--json", action="store_true", help="向标准输出写入 JSON")
    args = parser.parse_args(argv)
    if args.mib < TOTAL_MIB:
        parser.error(f"--mib 最低为 {TOTAL_MIB}")
    try:
        with args.log.open("rb") as rows:
            report = replay(rows, args.mib)
    except (ValueError, OSError) as error:
        report = {"errors": [str(error)]}
    report.update(target_mib=args.mib, scope=SCOPE, status="FAIL" if report["errors"] else "PASS")
    if args.json:
        print(json.dumps(report, ensure_ascii=False))
    else:
        summary(report)
    return int(bool(report["errors"]))


if __name__ == "__main__":
    raise SystemExit(main())
