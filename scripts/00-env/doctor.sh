#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

MISSING=0
check_cmd() {
  local label="$1"
  local val="${2:-}"
  if [ -n "$val" ]; then
    printf '  [OK]   %-22s %s\n' "$label" "$val"
  else
    printf '  [MISS] %-22s\n' "$label"
    MISSING=$((MISSING + 1))
  fi
}

log "检查构建与验证环境 (repo: $REPO_ROOT)"
check_cmd "python3" "$(command -v python3 || true)"
check_cmd "git" "$(command -v git || true)"
check_cmd "dtc" "$(command -v dtc || true)"
check_cmd "mformat" "$(command -v mformat || true)"
check_cmd "mcopy" "$(command -v mcopy || true)"
check_cmd "qemu-system-aarch64" "$(command -v qemu-system-aarch64 || true)"
check_cmd "java" "$(command -v java || true)"
check_cmd "llvm clang" "$(detect_llvm_clang || true)"
check_cmd "lld-link" "$(detect_lld_link || true)"
check_cmd "tla2tools.jar" "$(detect_tla2tools || true)"
check_cmd "edk2-aarch64-code.fd" "$(detect_qemu_edk2 || true)"
# The Linux builder sets QCOM_MACOS_BACKEND=host for nested makes.
if [ "$(uname -s)" = Darwin ]; then
  check_cmd "adb" "$(command -v adb || true)"
  check_cmd "xcode iphoneos sdk" "$(xcrun --sdk iphoneos --show-sdk-path 2>/dev/null || true)"
else
  log "adb 和 iPhoneOS SDK 由 macOS 宿主检查"
fi

if command -v python3 >/dev/null && command -v git >/dev/null; then
  python3 -B "$SCRIPTS_DIR/00-env/dependencies.py" check || die "固定源码核验失败"
fi
if [ "$MISSING" -ne 0 ]; then
  die "共有 $MISSING 项依赖缺失"
fi
log "环境检查通过"
