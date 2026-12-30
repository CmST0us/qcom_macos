#!/usr/bin/env python3
"""只读回放一轮已回收的 Q8B MT7925 无线试验。"""
import argparse
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import mt7925_radio_verify  # noqa: E402


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--tag", required=True, help="out/hardware-captures 下的 q8b-xxxxxxxx 标签")
    parser.add_argument("--goal", required=True, choices=mt7925_radio_verify.GOALS,
                        help="scan 核验 Wi-Fi 与 BLE 扫描，peer 加验 BLE 往返，online 加验 WPA2 联网，"
                             "full 加验往返和联网，corewlan 加验系统无线接口与扫描缓存，"
                             "manager 独立核验 airportd 主动扫描与多批非空 GET11 交付，"
                             "system 核验系统蓝牙接管，system-online 同时核验联网")
    parser.add_argument("--require-host", action="store_true", help="同时要求板端 BLE 往返和同轮宿主 ble-peer.log")
    args = parser.parse_args(argv)
    try:
        mt7925_radio_verify.verify(args.tag, args.goal, require_host=args.require_host)
    except ValueError as error:
        print(f"[MT7925 radio] {args.goal} FAIL  {error}", file=sys.stderr)
        return 1
    print(f"[MT7925 radio] {args.tag} {args.goal} PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
