#!/usr/bin/env python3
"""从通用正式 ESP 生成同版更新槽，或使用指定的双槽管理器生成首次装机 ESP。"""
import argparse
import json
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from boot_slot_media import build_slot, build_slot_esp  # noqa: E402


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--esp", type=Path, required=True, help="通用正式 esp.img，同目录需有 esp.json")
    parser.add_argument("--release", type=int, required=True, help="非零 uint64 启动组件发布号")
    parser.add_argument("--manager", type=Path, help="指定双槽 Q8BStart.efi 时生成 512 MiB 的首次装机 ESP")
    parser.add_argument("--out", type=Path, required=True, help="输出文件，默认生成单份 192 MiB 更新槽")
    args = parser.parse_args()
    try:
        if args.manager is None:
            result = build_slot(args.esp, args.out, release=args.release)
        else:
            result = build_slot_esp(args.esp, args.manager, args.out, release=args.release)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, SystemExit) as error:
        parser.exit(1, f"[boot-update] {error}\n")
    print(json.dumps(result, indent=2))


if __name__ == "__main__":
    main()
