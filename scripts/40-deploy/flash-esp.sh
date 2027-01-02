#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PROFILE="smp"
DRY_RUN=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile) PROFILE="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    *) die "未知参数: $1" ;;
  esac
done

case "$PROFILE" in
  data-*) die "持久化 Data 双系统请使用 make oneshot-pack 和 make dualboot-arm，固件从一次性 QFB2 读取配套文件" ;;
esac

[ -f "$BACKUPS_DIR/sda-gpt-orig.bin" ] || die "缺少 GPT 备份: $BACKUPS_DIR/sda-gpt-orig.bin"
[ -f "$BACKUPS_DIR/sda1-efi-orig.img.gz" ] || die "缺少 ESP 备份: $BACKUPS_DIR/sda1-efi-orig.img.gz"

STAGE_DIR="$BUILD_DIR/stage/$PROFILE"
QCOM_MACOS_START="$BUILD_DIR/firmware/QcomMacosStart.efi"
DARWIN_BOOT="$BUILD_DIR/firmware/DarwinBoot.efi"
[ -f "$STAGE_DIR/manifest.json" ] || die "缺少 $STAGE_DIR/manifest.json，请先运行 stage --profile $PROFILE"
[ -f "$QCOM_MACOS_START" ] || die "缺少 $QCOM_MACOS_START，请先运行 build-uefi"
[ -f "$DARWIN_BOOT" ] || die "缺少 $DARWIN_BOOT，请先运行 build-darwinboot"
python3 - "$STAGE_DIR" <<'PY'
import hashlib, json, sys
from pathlib import Path
stage = Path(sys.argv[1])
manifest = json.loads((stage / "manifest.json").read_text())
if manifest["boot_mode"] != "oneshot" or manifest["profile"] != stage.name:
    raise SystemExit("Stage a dual-boot oneshot profile before publishing the ESP")
for name, item in manifest["files"].items():
    if hashlib.sha256((stage / name).read_bytes()).hexdigest() != item["sha256"]:
        raise SystemExit(f"Staging checksum mismatch for {name}")
PY

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run: will mount /dev/sda1 via losetup -f --show --sector-size 512, push Q8BStart.efi, DarwinBoot.efi, and $STAGE_DIR/*, verify sha256, unmount and losetup -d"
  cat "$STAGE_DIR/manifest.json"
  exit 0
fi

require_cmd adb
LOCAL_LIST=("$QCOM_MACOS_START" "$DARWIN_BOOT")
STAGED_NAMES=(kernel.macho kernel.macho.adt kernel.macho.trustcache kernel.macho.vroot BOOT_ARGS.TXT BOOT_XNU.FLAG)
if [ -f "$STAGE_DIR/scratch-data.img" ]; then
  STAGED_NAMES+=(scratch-data.img)
fi

adb shell 'set -e
mkdir -p /mnt/esp
LOOP=$(losetup -f --show --sector-size 512 /dev/sda1)
echo "$LOOP" > /run/qcom_macos_esp.loop
mount "$LOOP" /mnt/esp
mkdir -p /mnt/esp/EFI/Q8B /mnt/esp/EFI/UniXNU/Drivers
rm -f /mnt/esp/EFI/Q8B/kernel.macho /mnt/esp/EFI/Q8B/kernel.macho.adt \
      /mnt/esp/EFI/Q8B/kernel.macho.trustcache /mnt/esp/EFI/Q8B/kernel.macho.vroot \
      /mnt/esp/EFI/Q8B/kernel.macho.gpuaddon /mnt/esp/EFI/Q8B/scratch-data.img \
      /mnt/esp/EFI/Q8B/BOOT_ARGS.TXT /mnt/esp/EFI/Q8B/BOOT_XNU.FLAG /mnt/esp/EFI/Q8B/BOOT_ONCE.FLAG'

cleanup_remote() {
  adb shell 'if [ -f /run/qcom_macos_esp.loop ]; then
    LOOP=$(cat /run/qcom_macos_esp.loop)
    sync
    mountpoint -q /mnt/esp && umount /mnt/esp || true
    losetup -d "$LOOP" || true
    rm -f /run/qcom_macos_esp.loop
  fi' >/dev/null 2>&1 || true
}
trap cleanup_remote EXIT

adb push "$QCOM_MACOS_START" /mnt/esp/EFI/Q8B/Q8BStart.efi
adb push "$DARWIN_BOOT" /mnt/esp/EFI/UniXNU/Drivers/DarwinBoot.efi
for name in "${STAGED_NAMES[@]}"; do
  adb push "$STAGE_DIR/$name" "/mnt/esp/EFI/Q8B/$name"
done

# Verify SHA-256 parity on device before unmounting
for name in kernel.macho kernel.macho.adt kernel.macho.trustcache kernel.macho.vroot BOOT_ARGS.TXT; do
  LOCAL_SHA=$(shasum -a 256 "$STAGE_DIR/$name" | awk '{print $1}')
  DEV_SHA=$(adb shell "sha256sum /mnt/esp/EFI/Q8B/$name" | awk '{print $1}')
  [ "$LOCAL_SHA" = "$DEV_SHA" ] || die "SHA-256 校验失败 ($name): local=$LOCAL_SHA dev=$DEV_SHA"
done
if [ -f "$STAGE_DIR/scratch-data.img" ]; then
  LOCAL_SHA=$(shasum -a 256 "$STAGE_DIR/scratch-data.img" | awk '{print $1}')
  DEV_SHA=$(adb shell "sha256sum /mnt/esp/EFI/Q8B/scratch-data.img" | awk '{print $1}')
  [ "$LOCAL_SHA" = "$DEV_SHA" ] || die "SHA-256 校验失败 (scratch-data.img): local=$LOCAL_SHA dev=$DEV_SHA"
fi

adb shell 'set -e
sync
df -h /mnt/esp
LOOP=$(cat /run/qcom_macos_esp.loop)
umount /mnt/esp
losetup -d "$LOOP"
rm -f /run/qcom_macos_esp.loop'
trap - EXIT
log "PASS: /dev/sda1 ESP staged and detached (profile=$PROFILE)"
