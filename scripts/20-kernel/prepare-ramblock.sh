#!/usr/bin/env bash
# Apply the Q8B initialization policy to a build-local copy of pinned RamBlock.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
dest="$BUILD_DIR/data-boot/RamBlock"
mkdir -p "$dest/Test"
src="$UNIXNU_DIR/drivers/RamBlock"
cp "$src"/*.cpp "$src"/*.h "$src/LICENSE" "$dest/"
cp "$src/Test/"*.cpp "$dest/Test/"
patch -s -d "$dest" -p1 < "$BOARD_DIR/patches/ramblock/init-empty.patch"
cp "$BOARD_DIR/patches/ramblock/Q8BRamTrial.h" "$BOARD_DIR/patches/ramblock/Q8BSnapshot.h" "$dest/"
patch -s -d "$dest" -p1 < "$BOARD_DIR/patches/ramblock/ram-trial.patch"
patch -s -d "$dest" -p1 < "$BOARD_DIR/patches/ramblock/snapshot.patch"
patch -s -d "$dest" -p1 < "$BOARD_DIR/patches/ramblock/direct-store.patch"
"${CXX:-c++}" -std=c++17 -O2 "$dest/Test/persist.cpp" -o "$BUILD_DIR/data-boot/test-persist"
"$BUILD_DIR/data-boot/test-persist"
lz4="$THIRD_PARTY_DIR/lz4/lib"
"${CC:-cc}" -O2 -c "$lz4/lz4.c" -o "$BUILD_DIR/data-boot/test-lz4.o"
crypto=()
if [[ "$(uname)" != Darwin ]]; then crypto=(-lcrypto); fi
"${CXX:-c++}" -std=c++17 -O2 -I"$dest" -I"$lz4" "$BOARD_DIR/scripts/test_q8b_ram_trial.cpp" \
  "$BUILD_DIR/data-boot/test-lz4.o" ${crypto[@]+"${crypto[@]}"} -o "$BUILD_DIR/data-boot/test-ram-trial"
"$BUILD_DIR/data-boot/test-ram-trial"
