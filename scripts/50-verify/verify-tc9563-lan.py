#!/usr/bin/env python3
"""只读回放同轮 Q8B 板载 TC9563 有线联网和停机证据。"""
import argparse
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import tc9563_lan_verify  # noqa: E402


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--tag", required=True, help="out/hardware-captures 下的 q8b-xxxxxxxx 标签")
    parser.add_argument("--port", choices=("0", "1"), default="1", help="TC9563 板载端口，默认 1")
    args = parser.parse_args(argv)
    try:
        tc9563_lan_verify.verify(args.tag, int(args.port))
    except ValueError as error:
        print(f"[TC9563 LAN] port={args.port} FAIL  {error}", file=sys.stderr)
        return 1
    print(f"[TC9563 LAN] {args.tag} port={args.port} PASS")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
