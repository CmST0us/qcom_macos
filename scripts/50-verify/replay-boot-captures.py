#!/usr/bin/env python3
"""Compare M4 observations from local SHLOG001 windows, without a board."""
import argparse
import json
import os
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from trial_lock import TRIAL  # noqa: E402
from boot_observation_timeline import CAPTURES, read_manifest, summarize  # noqa: E402


def select_tags(tags):
    if not tags:
        tags = os.getenv("REPLAY_TAGS", "").replace(",", " ").split()
    if not tags and os.getenv("CAPTURE_TAG"):
        tags = [os.environ["CAPTURE_TAG"]]
    if not tags:
        manifest = TRIAL / "armed.json"
        if not manifest.is_file():
            raise ValueError("请指定 CAPTURE_TAG 或 REPLAY_TAGS")
        tags = [read_manifest(manifest)["tag"]]
    if any(not isinstance(tag, str) or not re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", tag) for tag in tags):
        raise ValueError("每个标签都应为 q8b- 加 8 位小写十六进制数")
    return list(dict.fromkeys(tags))


def host_timing(tag):
    """These are host elapsed seconds, separate from the guest's uptime."""
    path = CAPTURES / tag / "timing.json"
    if path.is_symlink():
        raise ValueError("计时记录含软链接")
    if not path.is_file():
        return None
    report = read_manifest(path)
    times = report.get("elapsed_s")
    if (report["tag"] != tag or type(report.get("passed")) is not bool
            or report.get("goal") not in ("display", "setup", "account", "desktop", "signin", "full")
            or not isinstance(times, dict) or "finished" not in times
            or any(type(t) not in (float, int) or not 0 <= t < float("inf")
                   for t in times.values())):
        raise ValueError("本轮计时记录格式或标签无效")
    order = ("packed", "preflight", "published", "poweroff", "usb_gone", "uart", "adb", "log", "saved", "finished")
    observed = [times[key] for key in order if key in times]
    if (observed != sorted(observed) or max(times.values()) > times["finished"]
            or (report["passed"] and len(observed) != len(order))):
        raise ValueError("本轮计时记录缺失或顺序异常")
    result = dict(goal=report["goal"], passed=report["passed"], total_s=times["finished"])
    for key in ("published", "uart", "page_account", "createerr", "geterr", "acctdone"):
        if key in times:
            result[key + "_s"] = times[key]
    for key, start, end in (("shutdown_s", "poweroff", "usb_gone"), ("capture_s", "adb", "saved")):
        if start in times and end in times:
            result[key] = round(times[end] - times[start], 3)
    return result


def print_row(item):
    def value(key):
        number = item[key]
        if number is None:
            return "—"
        if isinstance(number, float):
            return f"{number:.3f}"
        return str(number)

    creation = value("apfs_create_err6_s")
    if item["apfs_create_err6_count"] and item["apfs_create_err6_s"] is None:
        creation = "有记录，时间缺失"
    reading = value("apfs_get_err6_s")
    if item["apfs_get_err6_count"] and item["apfs_get_err6_s"] is None:
        reading = "有记录，时间缺失"
    print(f"{item['tag']}  {item['duration_s']}s  "
          f"语言={value('chooser_s')}  设置={value('setup_stable_s')}  "
          f"账户退出码={value('account_exit_code')}  APFS创建6={creation}  APFS读取6={reading}  "
          f"OD5103={value('od5103_s')}  PAM9={value('pam9_s')}  "
          f"桌面四进程={value('four_processes_s')}  截图帧={value('gop_frame')}")
    stages = (("od_unlock_write_error_s", "OD 写卷记录失败"), ("od_unlock_read_error_s", "OD 读卷记录失败"),
              ("od_change_success_s", "OD 改密成功"), ("pam_account_s", "PAM 开始账户检查"),
              ("session_authenticated_s", "会话认证标志设置成功"))
    observed = [f"{label}={value(key)}s" for key, label in stages if item.get(key) is not None]
    if observed:
        print("  " + "  ".join(observed))
    for event in item.get("apfs_events", ()):
        parent = f"  容器={event.get('container') or '未知'}" if event["scope"] == "container" else ""
        result = ""
        if "call_succeeded" in event:
            status = "成功" if event["call_succeeded"] else "失败"
            result = f"  调用返回={status} {event['returned_s']:.6f}s"
        if event.get("nearby_sample") is False:
            result += "  缺少邻近服务采样"
        print(f"  APFS {event['at_s']:.6f}s  {event['stage']} errno={event['errno']} "
              f"PID={event['pid']}  调用={event['scope'] or '未知'}  设备={event['bsd'] or '未知'}{parent}{result}")
    if item.get("apfs_dropped"):
        print(f"  APFS 来源记录已丢弃 {item['apfs_dropped']} 条")
    previous = None
    for sample in item.get("storage_services", ()):
        states = " ".join(f"{key}={sample[key]}" for key in ("container", "volume", "bsd", "acm", "aks", "fde", "sep"))
        current = sample["events"], states
        if current != previous:
            print(f"  服务匹配 {sample['at_s']:.6f}s  事件数={sample['events']}  {states}")
        previous = current
    if item.get("other_apfs_create_errno") or item.get("other_apfs_get_errno") or item.get("other_login_failure_kind"):
        print(f"  其他错误  APFS 创建 errno={value('other_apfs_create_errno')}  "
              f"APFS 读取 errno={value('other_apfs_get_errno')}  "
              f"登录事件类别={value('other_login_failure_kind')}")
    if timing := item.get("host"):
        stages = (("published_s", "发布"), ("shutdown_s", "关机至USB断开"), ("capture_s", "回收"),
                  ("total_s", "总耗时"))
        details = "  ".join(f"{label}={timing[key]:.3f}s" for key, label in stages if key in timing)
        status = "通过" if timing["passed"] else "失败"
        print(f"  宿主 {timing['goal']} {status}  {details}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("tags", nargs="*")
    parser.add_argument("--json", action="store_true", help="输出完整字段和微秒精度时间")
    args = parser.parse_args()
    try:
        tags = select_tags(args.tags)
    except (KeyError, OSError, ValueError) as error:
        parser.error(str(error))
    results = []
    failed = False
    if not args.json:
        print("时长按 BootLog 计，事件为系统启动秒。设置取同一 PID 连续三槽的第三槽，— 表示缺少观测。")
    for tag in tags:
        try:
            item = summarize(tag)
        except (OSError, ValueError) as error:
            failed = True
            print(f"{tag} 回放失败，{error}", file=sys.stderr)
            results.append({"tag": tag, "error": "invalid_capture"})
            continue
        try:
            if timing := host_timing(tag):
                item["host"] = timing
        except (OSError, ValueError) as error:
            failed = True
            print(f"{tag} 计时不可用，{error}", file=sys.stderr)
            item["timing_error"] = "invalid_timing"
        results.append(item)
        if not args.json:
            print_row(item)
    if args.json:
        print(json.dumps(results, ensure_ascii=False, indent=2))
    return 2 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
