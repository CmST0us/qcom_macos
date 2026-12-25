#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

DRY_RUN=0
USER_NAME="${Q8B_LAB_USER:-unixnu}"
USER_PASS="${Q8B_LAB_PASSWORD:-password}"
DATA_GIB="${Q8B_DATA_GIB:-10}"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --gib) DATA_GIB="$2"; shift 2 ;;
    --user) USER_NAME="$2"; shift 2 ;;
    *) die "未知参数: $1" ;;
  esac
done

OS_DMG="$IPSW_DIR/141-22233-021.dmg"
OUT_DBR="$UNIXNU_WORK/runtime/data.dbr"
CMD_TEXT=$(cat <<EOF
mkdir -p "$(dirname "$OUT_DBR")" && \\
printf '{"name":"${USER_NAME}","password":"<PASSWORD>"}\\n' | sudo python3 "$UNIXNU_DIR/scripts/make-macos-data-seed.py" \\
  "$OS_DMG" "$OUT_DBR" --gib "$DATA_GIB" --skip-setup --user-stdin --auto-login && \\
sudo chown "\$(id -u):\$(id -g)" "$OUT_DBR"
EOF
)

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run: 生成 APFS Data 种子需要本机 root 保留系统文件属主，请在终端执行："
  printf '\n%s\n\n' "$CMD_TEXT"
  exit 0
fi

[ -f "$OS_DMG" ] || die "缺少 OS DMG: $OS_DMG"
mkdir -p "$(dirname "$OUT_DBR")"
printf '{"name":"%s","password":"%s"}\n' "$USER_NAME" "$USER_PASS" | \
  sudo python3 "$UNIXNU_DIR/scripts/make-macos-data-seed.py" \
    "$OS_DMG" "$OUT_DBR" --gib "$DATA_GIB" --skip-setup --user-stdin --auto-login
sudo chown "$(id -u):$(id -g)" "$OUT_DBR"
ls -lh "$OUT_DBR"
