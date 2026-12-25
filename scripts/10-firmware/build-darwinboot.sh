#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

OUT_FW="$BUILD_DIR/firmware"
mkdir -p "$OUT_FW"
DEST="$OUT_FW/DarwinBoot.efi"
SRC="$UNIXNU_DIR/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"

if [ ! -f "$SRC" ] && [ "${1:-}" = "--rebuild" ]; then
  log "重新构建 DarwinBoot.efi"
  (cd "$UNIXNU_DIR" && bash scripts/build-darwinboot.sh)
fi

if [ ! -f "$SRC" ]; then
  die "未找到 $SRC；请先执行 ./third_party/UniXNU/scripts/build-darwinboot.sh 或传 --rebuild"
fi

cp "$SRC" "$DEST"
ls -lh "$DEST"
shasum -a 256 "$DEST"
