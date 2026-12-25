#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PROFILE="smp"
BOOT_MODE="oneshot"
EXTRA_ARGS=()
while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile) PROFILE="$2"; shift 2 ;;
    --boot-mode) BOOT_MODE="$2"; shift 2 ;;
    --kernel|--vroot|--trust-cache|--data-ramdisk|--unique-chip-id|--out-dir)
      EXTRA_ARGS+=("$1" "$2"); shift 2 ;;
    *) die "未知参数: $1" ;;
  esac
done

BOOT_ARGS="$(boot_args_for_profile "$PROFILE")"
log "暂存 payload (profile=$PROFILE, boot_mode=$BOOT_MODE)"
if [ "${#EXTRA_ARGS[@]}" -gt 0 ]; then
  python3 "$SCRIPTS_DIR/lib/stage_payload.py" --profile "$PROFILE" --boot-mode "$BOOT_MODE" --boot-args "$BOOT_ARGS" "${EXTRA_ARGS[@]}"
else
  python3 "$SCRIPTS_DIR/lib/stage_payload.py" --profile "$PROFILE" --boot-mode "$BOOT_MODE" --boot-args "$BOOT_ARGS"
fi
