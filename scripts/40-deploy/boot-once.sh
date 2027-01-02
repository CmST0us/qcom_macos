#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

NO_POWER=0
DRY_RUN=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --no-power) NO_POWER=1; shift ;;
    --dry-run) DRY_RUN=1; shift ;;
    *) die "未知参数: $1" ;;
  esac
done

BOOTLOG_SEEK=$((QCOM_MACOS_USERDATA_BLOCKS - QCOM_MACOS_BOOTLOG_BLOCKS))

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run: clear LBA ${QCOM_MACOS_EARLYLOG_START_LBA}..$((QCOM_MACOS_EARLYLOG_START_LBA + QCOM_MACOS_EARLYLOG_COUNT - 1)) on /dev/sda, zero sda3 block $BOOTLOG_SEEK, run efibootmgr -n $QCOM_MACOS_UEFI_BOOTNEXT (volatile only), then power-cycle Port C2"
  exit 0
fi

require_cmd adb
adb shell "set -e
test \"\$(blockdev --getss /dev/sda)\" = \"4096\"
test \"\$(( \$(blockdev --getsize64 /dev/sda3) / 4096 ))\" = \"$QCOM_MACOS_USERDATA_BLOCKS\"
dd if=/dev/zero of=/dev/sda bs=4096 seek=$QCOM_MACOS_EARLYLOG_START_LBA count=$QCOM_MACOS_EARLYLOG_COUNT conv=fsync status=none
dd if=/dev/zero of=/dev/sda3 bs=4096 seek=$BOOTLOG_SEEK count=1 conv=fsync status=none
sync
efibootmgr -n $QCOM_MACOS_UEFI_BOOTNEXT
efibootmgr | grep -E 'BootNext|BootOrder|Boot$QCOM_MACOS_UEFI_BOOTNEXT'"

if [ "$NO_POWER" -eq 0 ]; then
  python3 "$SCRIPTS_DIR/lib/power.py"
else
  log "已设置 BootNext=$QCOM_MACOS_UEFI_BOOTNEXT（跳过自动断电）"
fi
