#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

dry_run=0
user_name="${Q8B_LAB_USER:-}"
gib="${Q8B_DATA_GIB:-10}"
python="${Q8B_PYTHON:-python3.13}"
dest="${Q8B_DATA_RAMDISK:-${Q8B_DL_DIR:-$REPO_ROOT/dl}/q8b-m3b/data.dbr}"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --dry-run) dry_run=1; shift ;;
    --gib) gib="$2"; shift 2 ;;
    --user) user_name="$2"; shift 2 ;;
    *) die "未知参数 $1" ;;
  esac
done
[ "$gib" = 10 ] || die "Q8B M3b 使用固定 10 GiB Data 窗口"
if [ -e "$dest" ]; then
  log "已保留现有 Data 种子"
  shasum -a 256 "$dest"
  exit 0
fi
if [ "$dry_run" -eq 1 ]; then
  log "使用 macOS 宿主的 sudo 保留文件属主，执行 make m3b-seed 生成 $gib GiB APFS 种子"
  exit 0
fi
require_cmd "$python"
os_image="$IPSW_DIR/141-22233-021.dmg"
[ -f "$os_image" ] || die "缺少 OS DMG $os_image"
mkdir -p "$(dirname "$dest")"
work=$(mktemp -d "$(dirname "$dest")/seed.XXXXXXXX")
trap 'rm -f "$work/data.dbr"; rmdir "$work"' EXIT
cmd=(sudo "$(command -v "$python")" -E -s "$UNIXNU_DIR/scripts/make-macos-data-seed.py"
     "$os_image" "$work/data.dbr" --gib "$gib")
if [ -n "$user_name" ]; then
  Q8B_LAB_USER="$user_name" "$python" -c '
import getpass, json, os
print(json.dumps(dict(name=os.environ["Q8B_LAB_USER"],
                      password=os.getenv("Q8B_LAB_PASSWORD") or getpass.getpass())))' |
    "${cmd[@]}" --user-stdin
else
  "${cmd[@]}"
fi
sudo chown "$(id -u):$(id -g)" "$work/data.dbr"
# Atomic exclusive publication keeps a concurrent build from replacing a seed.
ln "$work/data.dbr" "$dest"
shasum -a 256 "$dest"
