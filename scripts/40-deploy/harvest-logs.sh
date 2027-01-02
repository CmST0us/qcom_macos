#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

TAG="$(date -u +%Y%m%dT%H%M%SZ)"
POWER_CYCLE=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --tag) TAG="$2"; shift 2 ;;
    --power-cycle) POWER_CYCLE=1; shift ;;
    *) die "未知参数: $1" ;;
  esac
done

require_cmd adb
require_cmd python3

if [ "$POWER_CYCLE" -eq 1 ] && ! adb get-state >/dev/null 2>&1; then
  python3 "$SCRIPTS_DIR/lib/power.py"
fi
adb wait-for-device

RUN_DIR="$OUT_DIR/runs/$TAG"
mkdir -p "$RUN_DIR"
BOOTLOG_SKIP=$((QCOM_MACOS_USERDATA_BLOCKS - QCOM_MACOS_BOOTLOG_BLOCKS))

adb shell "set -e
mkdir -p /mnt/esp
LOOP=\$(losetup -f --show --sector-size 512 /dev/sda1)
mount \"\$LOOP\" /mnt/esp
cp /mnt/esp/EFI/Q8B/XNU_PREBOOT.LOG /tmp/qcom_macos_preboot.log
umount /mnt/esp
losetup -d \"\$LOOP\"
dd if=/dev/sda of=/tmp/qcom_macos_hdr.bin bs=4096 skip=$QCOM_MACOS_EARLYLOG_START_LBA count=1 status=none
dd if=/dev/sda of=/tmp/qcom_macos_early.bin bs=4096 skip=$((QCOM_MACOS_EARLYLOG_START_LBA + 1)) count=$((QCOM_MACOS_EARLYLOG_COUNT - 1)) status=none
dd if=/dev/sda3 of=/tmp/qcom_macos_logwin.bin bs=4096 skip=$BOOTLOG_SKIP count=$QCOM_MACOS_BOOTLOG_BLOCKS status=none"

adb pull /tmp/qcom_macos_preboot.log "$RUN_DIR/XNU_PREBOOT.LOG"
adb pull /tmp/qcom_macos_hdr.bin "$RUN_DIR/early_hdr.bin"
adb pull /tmp/qcom_macos_early.bin "$RUN_DIR/early.bin"
adb pull /tmp/qcom_macos_logwin.bin "$RUN_DIR/logwin.bin"

python3 - "$RUN_DIR" <<'PY'
from pathlib import Path
import sys
d = Path(sys.argv[1])
hdr = (d / "early_hdr.bin").read_bytes().split(b"\0", 1)[0].decode("utf-8", "replace")
(d / "early_hdr.txt").write_text(hdr, encoding="utf-8")
early = (d / "early.bin").read_bytes().rstrip(b"\0")
(d / "early.log").write_bytes(early)
print("=== EARLY HEADER ===")
print(hdr)
print(f"=== EARLY LOG ({len(early)} bytes) ===")
PY

DECODER="$SHENG_DIR/scripts/read-sheng-log.py"
if [ -f "$DECODER" ]; then
  rm -rf "$RUN_DIR/decoded"
  python3 "$DECODER" --decode "$RUN_DIR/logwin.bin" --out "$RUN_DIR/decoded" || true
fi
log "日志已保存至: $RUN_DIR"
