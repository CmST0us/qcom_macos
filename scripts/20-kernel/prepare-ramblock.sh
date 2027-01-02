#!/usr/bin/env bash
# Apply the Q8B initialization policy to a build-local copy of pinned RamBlock.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

out="$BUILD_DIR/data-boot"
[ ! -L "$out" ] || die "拒绝向符号链接发布 RamBlock: $out"
mkdir -p "$out"
work="$(mktemp -d "$out/.ramblock.XXXXXXXX")"
cleanup() {
  if [[ $? -ne 0 && ( -e "$work/previous" || -L "$work/previous" ) ]]; then
    log "RamBlock 恢复未完成，已保留备份 $work/previous" >&2
  else
    rm -rf "$work"
  fi
}
trap cleanup EXIT

src="$UNIXNU_DIR/drivers/RamBlock"
patches="$BOARD_DIR/patches/ramblock"
dest="$work/RamBlock"
mkdir -p "$dest/Test"
cp "$src"/*.cpp "$src"/*.h "$src/LICENSE" "$dest/"
cp "$src/Test/"*.cpp "$dest/Test/"

apply_patch() {
  patch -s -f --no-backup-if-mismatch -d "$dest" -p1 < "$patches/$1"
}
apply_patch init-empty.patch
cp "$patches/QcomMacosRamTrial.h" "$patches/QcomMacosSnapshot.h" "$dest/"
apply_patch ram-trial.patch
apply_patch snapshot.patch
apply_patch direct-store.patch

"${CXX:-c++}" -std=c++17 -O2 "$dest/Test/persist.cpp" -o "$work/test-persist"
"$work/test-persist"
lz4="$THIRD_PARTY_DIR/lz4/lib"
"${CC:-cc}" -O2 -c "$lz4/lz4.c" -o "$work/test-lz4.o"
crypto=()
if [[ "$(uname)" != Darwin ]]; then crypto=(-lcrypto); fi
"${CXX:-c++}" -std=c++17 -O2 -I"$dest" -I"$lz4" "$BOARD_DIR/scripts/test_qcom_macos_ram_trial.cpp" \
  "$work/test-lz4.o" ${crypto[@]+"${crypto[@]}"} -o "$work/test-ram-trial"
"$work/test-ram-trial"

# RamBlock owns a complete source tree. A file overlay would retain removed headers.
"${QCOM_MACOS_PYTHON:-python3}" -I -B - "$SCRIPTS_DIR/lib" "$work" <<'PY'
import os
from pathlib import Path
import sys

sys.path.insert(0, sys.argv[1])
from artifact_publish import _exchange, media_writer

work = Path(sys.argv[2])
candidate = work / "RamBlock"
current = work.parent / candidate.name
previous = work / "previous"
with media_writer(work):  # Lock the stable parent even if current is a broken symlink.
    if not os.path.lexists(current):
        candidate.rename(current)
    elif not _exchange(candidate, current):
        try:
            current.rename(previous)
            candidate.rename(current)
        except BaseException:
            if os.path.lexists(previous):
                if not candidate.exists():
                    current.rename(candidate)
                previous.rename(current)
            raise
PY
