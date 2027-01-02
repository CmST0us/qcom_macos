#!/usr/bin/env bash
# Assemble only the Q8B mount helper and its owner module for the UniXNU runtime.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
require_cmd xcrun
require_cmd codesign
out="$BUILD_DIR/data-boot/runtime"
mkdir -p "$out"
work=$(mktemp -d "$out/runtime.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
mkdir "$work/bootshim"
helper="$work/bootshim/apfs_boot_util"
xcrun --sdk macosx clang -target arm64e-apple-macos27.0 -O2 -Wall -Wextra -Werror \
    -DQCOM_MACOS_ABSENT_STANDIN=1 -fblocks -framework CoreFoundation \
    "$BOARD_DIR/runtime/apfs_boot_util.c" -o "$helper"
codesign --force --sign - --pagesize 16384 --identifier org.unixnu.QcomMacos.apfs_boot_util "$helper"
codesign --verify --strict "$helper"
hash=$(codesign --display --verbose=4 "$helper" 2>&1 | sed -n 's/^CDHash=//p')
[[ "$hash" =~ ^[0-9a-f]{40}$ ]] || die "缺少挂载工具的 CDHash"

python3 - "$work/empty.bin" <<'PY'
from pathlib import Path
import struct
import sys
Path(sys.argv[1]).write_bytes(struct.pack("<8sIIQ", b"NGPUADD2", 0, 0, 24))
PY
python3 "$UNIXNU_DIR/scripts/addon-add-dir.py" "$work/empty.bin" \
    "$work/kernel.macho.gpuaddon" bootshim "$work/bootshim"
python3 "$UNIXNU_DIR/scripts/bundle-ipsw-trust.py" "$work/original.trustcache" \
    "$IPSW_DIR/141-22106-021.dmg.trustcache" \
    "$IPSW_DIR/141-22145-021.dmg.aea.trustcache" \
    "$IPSW_DIR/141-22233-021.dmg.aea.trustcache"
python3 "$UNIXNU_DIR/scripts/trust-append-module.py" "$work/original.trustcache" \
    "$work/kernel.macho.trustcache" "$hash"
for name in kernel.macho.gpuaddon kernel.macho.trustcache original.trustcache; do
    mv "$work/$name" "$out/$name"
done
log "Q8B APFS mount helper CDHash=$hash"
