#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd clang
mkdir -p "$BUILD_DIR"
BIN="$BUILD_DIR/test_qcom_macos_isa_emu"
log "编译并运行 qcom_macos_isa_emu 主机端 bit-exact 单测"
clang -O2 -Wall -Wextra \
  "$BOARD_DIR/scripts/qcom_macos_isa_emu.c" \
  "$BOARD_DIR/scripts/test_qcom_macos_isa_emu.c" \
  -o "$BIN"
"$BIN"
