#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

dry_run=0
lab=0
volume=""
user_name="${QCOM_MACOS_LAB_USER:-}"
gib="${QCOM_MACOS_DATA_GIB:-10}"
python="${QCOM_MACOS_PYTHON:-python3.13}"
dest="${QCOM_MACOS_DATA_RAMDISK:-${QCOM_MACOS_DL_DIR:-$REPO_ROOT/dl}/q8b-data-seed/data.dbr}"
original="$dest"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --dry-run) dry_run=1; shift ;;
    --lab-output) lab=1; dest="$2"; shift 2 ;;
    --gib) gib="$2"; shift 2 ;;
    --user) user_name="$2"; shift 2 ;;
    *) die "未知参数 $1" ;;
  esac
done
[ "$gib" = 10 ] || die "Q8B M3b 使用固定 10 GiB Data 窗口"
if [ "$lab" = 1 ]; then
  [ -n "$dest" ] && [ -s "$original" ] || die "需要原始 Data 种子和独立的 RAM_DATA_SEED 路径"
  [ ! -e "$dest" ] && [ ! -L "$dest" ] || die "预配置试验卷的输出路径必须为空"
  umask 077
fi
if [ -e "$dest" ]; then
  log "已保留现有 Data 种子"
  shasum -a 256 "$dest"
  exit 0
fi
if [ "$dry_run" -eq 1 ]; then
  log "使用 macOS 宿主的 sudo 保留文件属主，生成 $gib GiB APFS 种子 $dest"
  exit 0
fi
require_cmd "$python"
os_image="$IPSW_DIR/141-22233-021.dmg"
[ -f "$os_image" ] || die "缺少 OS DMG $os_image"
mkdir -p "$(dirname "$dest")"
work=$(mktemp -d "$(dirname "$dest")/seed.XXXXXXXX")
trap 'rm -f "$work/data.dbr"; rmdir "$work"' EXIT
cmd=(sudo "$(command -v "$python")" -E -s -B "$UNIXNU_DIR/scripts/make-macos-data-seed.py"
     "$os_image" "$work/data.dbr" --gib "$gib")
if [ "$lab" = 1 ]; then
  # Only the disposable image is built as an already configured Mac.
  # Use the same kernel-bound APFS volume UUID and require an interactive login.
  volume="$("$python" -I -B - "$UNIXNU_DIR" "$original" <<'PY'
from pathlib import Path
import sys
tree, original = map(Path, sys.argv[1:])
sys.path.insert(0, str(tree / "scripts"))
from unixnu.runtime import seed_uuid
print(seed_uuid(tree, original))
PY
)"
  cmd+=(--volume-uuid "$volume" --skip-setup)
  if [ -z "$user_name" ]; then
    cmd+=(--interactive-user)
  fi
fi
if [ -n "$user_name" ]; then
  QCOM_MACOS_LAB_USER="$user_name" "$python" -c '
import getpass, json, os
print(json.dumps(dict(name=os.environ["QCOM_MACOS_LAB_USER"],
                      password=os.getenv("QCOM_MACOS_LAB_PASSWORD") or getpass.getpass())))' |
    "${cmd[@]}" --user-stdin
else
  "${cmd[@]}"
fi
[ -f "$work/data.dbr" ] && [ ! -L "$work/data.dbr" ] && [ -s "$work/data.dbr" ] || die "制卷工具未输出有效的普通文件"
if [ ! -O "$work/data.dbr" ]; then
  sudo chown "$(id -u):$(id -g)" "$work/data.dbr"
fi
if [ "$lab" = 1 ]; then chmod 600 "$work/data.dbr"; fi
# Validate before publishing. os.link treats a concurrently created directory
# as an occupied destination, never as a place to put another data.dbr.
"$python" -I -B - "$UNIXNU_DIR" "$original" "$work/data.dbr" "$dest" "$volume" <<'PY'
import hashlib
import os
from pathlib import Path
import sys
from types import SimpleNamespace

tree, original, source, dest = map(Path, sys.argv[1:5])
volume = sys.argv[5]
data = source.read_bytes()
if volume:
    sys.path[:0] = [str(tree / "scripts"), str(tree / "drivers/DarwinBoot/Test")]
    from packed_ramdisk import regions, seed_identity
    from unixnu.runtime import seed_uuid
    size, blocks = regions(data)
    original_size, original_blocks = regions(original.read_bytes())
    if (size != 10 * 1024**3 or size != original_size or
            seed_uuid(tree, SimpleNamespace(read_bytes=lambda: data)) != volume or
            seed_identity(size, blocks) == seed_identity(original_size, original_blocks)):
        raise SystemExit("预配置试验卷需要相同的容量和 APFS UUID，以及独立的逻辑身份")
digest = hashlib.sha256(data).hexdigest()
os.link(source, dest)
print(f"{digest}  {dest}")
PY
