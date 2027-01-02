#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PROFILE="smp"
BOOT_MODE="oneshot"
adreno_kernel=0
dpu_mode=""
custom_kernel_paths=0
custom_ramdisk=0
EXTRA_ARGS=()
while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile) PROFILE="$2"; shift 2 ;;
    --boot-mode) BOOT_MODE="$2"; shift 2 ;;
    --adreno-kernel) adreno_kernel=1; shift ;;
    --dpu)
      [[ -z "$dpu_mode" && "$2" = [023] ]] || die "独立包仅允许指定一次 --dpu 0、2 或 3"
      dpu_mode="$2"
      EXTRA_ARGS+=("$1" "$2"); shift 2 ;;
    --trial-bootlog|--trial-account|--trial-auth|--usb-host|--video|--network|--bluetooth|--typec|--display-audio) EXTRA_ARGS+=("$1"); shift ;;
    --kernel|--vroot|--unixnu-out)
      custom_kernel_paths=1
      EXTRA_ARGS+=("$1" "$2"); shift 2 ;;
    --data-ramdisk)
      custom_ramdisk=1
      EXTRA_ARGS+=("$1" "$2"); shift 2 ;;
    --trust-cache|--unique-chip-id|--usb-device-id|--out-dir|--mount-runtime|--memory-mib)
      EXTRA_ARGS+=("$1" "$2"); shift 2 ;;
    *) die "未知参数: $1" ;;
  esac
done

if [[ "$dpu_mode" = [23] && "$PROFILE" != adreno-metal ]]; then
  die "--dpu $dpu_mode 仅用于 adreno-metal 常驻引导"
fi
base_profile="$PROFILE"
runtime="$BUILD_DIR/data-boot/runtime"
out="$BUILD_DIR/data-boot/unixnu"
if [ "$adreno_kernel" = 1 ]; then
  [[ "$PROFILE" == data-resume && "$BOOT_MODE" == oneshot ]] || die "--adreno-kernel 仅用于一次性 data-resume 试验"
  [ "$custom_kernel_paths" = 0 ] || die "--adreno-kernel 要求使用配套的 Adreno 内核和 root-policies"
  out="$BUILD_DIR/adreno/unixnu"
fi
if [ "$PROFILE" = cpu-metal ]; then
  base_profile=data-init
  runtime="$BUILD_DIR/cpu-metal/runtime"
elif [ "$PROFILE" = adreno-metal ]; then
  [ "$BOOT_MODE" = auto ] || die "adreno-metal 需要 auto 常驻引导"
  [ "$custom_ramdisk" = 0 ] || die "adreno-metal 直接使用 APFS Data，拒绝 --data-ramdisk"
  base_profile=data-resume
  out="$BUILD_DIR/adreno/unixnu"
  runtime="$BUILD_DIR/adreno/native-runtime"
fi
BOOT_ARGS="$(boot_args_for_profile "$base_profile")"
if [[ "$base_profile" == data-* ]]; then
  if [ "$(uname -s)" = Darwin ]; then export PATH="$BUILD_DIR/data-boot/python/bin:$PATH"; fi
  work="$out/RadxaQ8B/$OS_PROFILE/RadxaQ8B_macos"
  if [ "$PROFILE" = adreno-metal ]; then
    BOOT_ARGS+=" q8b-apfs=1"
  elif [ "$custom_ramdisk" = 0 ]; then
    EXTRA_ARGS+=(--data-ramdisk "${QCOM_MACOS_DATA_RAMDISK:-${QCOM_MACOS_DL_DIR:-$REPO_ROOT/dl}/q8b-data-seed/data.dbr}")
  fi
  EXTRA_ARGS=(--kernel "$work/kernel/kernel.macho" --unixnu-out "$out"
              --vroot "$work/tree/build/sheng-source-storage/root-policies.bin"
              --mount-runtime "$runtime"
              ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"})
fi
log "暂存 payload (profile=$PROFILE, boot_mode=$BOOT_MODE)"
"${QCOM_MACOS_PYTHON:-python3}" "$SCRIPTS_DIR/lib/stage_payload.py" --profile "$PROFILE" \
  --boot-mode "$BOOT_MODE" --boot-args "$BOOT_ARGS" ${EXTRA_ARGS[@]+"${EXTRA_ARGS[@]}"}
