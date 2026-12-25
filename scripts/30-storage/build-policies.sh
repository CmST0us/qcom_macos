#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd python3
log "提取 IPSW raw windows 并生成签名 VerifiedRoot 策略"
python3 "$SCRIPTS_DIR/lib/extract_raw_windows.py"
RAW_DIR="$BUILD_DIR/raw-windows"
for name in OS SystemOS App; do
  [ -f "$RAW_DIR/${name}.raw" ] || die "缺少 ${RAW_DIR}/${name}.raw"
  python3 "$UNIXNU_DIR/scripts/make-root-policies.py" \
    --image "$RAW_DIR/${name}.raw" \
    --out "$BOARD_DIR/scripts/policies/$OS_PROFILE/$name"
done
log "VerifiedRoot 策略生成完成"
