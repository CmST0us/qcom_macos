#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

log "构建 userdata-root.img (SHNGROOT v2)"
(cd "$UNIXNU_DIR" && ./unixnu build userdata -D "$BOARD_DIR")
IMG="$UNIXNU_WORK/userdata/userdata-root.img"
[ -f "$IMG" ] || die "未生成 $IMG"
ls -lh "$IMG"
shasum -a 256 "$IMG"
