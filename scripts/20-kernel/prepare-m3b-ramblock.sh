#!/usr/bin/env bash
# Apply the Q8B initialization policy to a build-local copy of pinned RamBlock.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
dest="$BUILD_DIR/m3b/RamBlock"
mkdir -p "$dest/Test"
src="$UNIXNU_DIR/drivers/RamBlock"
cp "$src"/*.cpp "$src"/*.h "$src/LICENSE" "$dest/"
cp "$src/Test/"*.cpp "$dest/Test/"
patch -s -d "$dest" -p1 < "$BOARD_DIR/patches/ramblock/init-empty.patch"
"${CXX:-c++}" -std=c++17 -O2 "$dest/Test/persist.cpp" -o "$BUILD_DIR/m3b/test-persist"
"$BUILD_DIR/m3b/test-persist"
