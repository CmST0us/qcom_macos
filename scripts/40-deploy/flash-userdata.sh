#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

DRY_RUN=0
IMAGE="$UNIXNU_WORK/userdata/userdata-root.img"
while [ "$#" -gt 0 ]; do
  case "$1" in
    --dry-run) DRY_RUN=1; shift ;;
    --image) IMAGE="$2"; shift 2 ;;
    *) die "未知参数: $1" ;;
  esac
done

# TLA+ UfsPartitionSafety: BackupBeforeMutate
[ -f "$BACKUPS_DIR/sda-gpt-orig.bin" ] || die "缺少 GPT 备份: $BACKUPS_DIR/sda-gpt-orig.bin"
[ -f "$BACKUPS_DIR/sda1-efi-orig.img.gz" ] || die "缺少 ESP 备份: $BACKUPS_DIR/sda1-efi-orig.img.gz"
[ -f "$IMAGE" ] || die "缺少镜像: $IMAGE"

LOCAL_HDR_SHA=$(head -c 4096 "$IMAGE" | shasum -a 256 | awk '{print $1}')
IMG_BYTES=$(wc -c < "$IMAGE" | tr -d ' ')
MAX_BYTES=$((QCOM_MACOS_USERDATA_BLOCKS * 4096))
[ "$IMG_BYTES" -le "$MAX_BYTES" ] || die "镜像超出 userdata 容量 ($IMG_BYTES > $MAX_BYTES)"

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run: will flash $IMAGE ($IMG_BYTES bytes, hdr_sha256=$LOCAL_HDR_SHA) -> /dev/sda3 (userdata, $QCOM_MACOS_USERDATA_BLOCKS x 4K blocks)"
  exit 0
fi

require_cmd adb
adb shell "set -e
LABEL=\$(blkid -s PARTLABEL -o value /dev/sda3)
BLOCKS=\$(( \$(blockdev --getsize64 /dev/sda3) / 4096 ))
test \"\$LABEL\" = \"userdata\"
test \"\$BLOCKS\" = \"$QCOM_MACOS_USERDATA_BLOCKS\"
echo \"preflight OK: sda3 PARTLABEL=\$LABEL blocks=\$BLOCKS\""

log "刷写 $IMAGE -> Q8B /dev/sda3"
adb exec-in 'dd of=/dev/sda3 bs=4M conv=fsync status=none' < "$IMAGE"
DEV_HDR_SHA=$(adb shell 'head -c 4096 /dev/sda3 | sha256sum' | awk '{print $1}')
[ "$DEV_HDR_SHA" = "$LOCAL_HDR_SHA" ] || die "头部 SHA-256 不一致: dev=$DEV_HDR_SHA local=$LOCAL_HDR_SHA"
log "PASS: /dev/sda3 header SHA-256 verified ($DEV_HDR_SHA)"
