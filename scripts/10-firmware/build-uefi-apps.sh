#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

CLANG="$(detect_llvm_clang)" || die "未找到 clang"
LLD="$(detect_lld_link)" || die "未找到 lld-link (brew install lld)"
OUT_FW="$BUILD_DIR/firmware"
mkdir -p "$OUT_FW"

build_efi() {
  local src="$1"
  local name="$2"
  local obj="$OUT_FW/${name}.o"
  local efi="$OUT_FW/${name}.efi"
  log "编译 UEFI 应用: $name"
  "$CLANG" --target=aarch64-unknown-windows -ffreestanding -fno-stack-protector \
    -fno-builtin -fshort-wchar -O2 -Wall -Wextra -Wno-unused-parameter \
    -c "$src" -o "$obj"
  "$LLD" /subsystem:efi_application /entry:efi_main /nodefaultlib \
    "/out:$efi" "$obj"
  file "$efi" | grep -q "PE32+.*Aarch64" || die "$efi 不是有效 PE32+ AArch64 镜像"
}

build_efi "$FIRMWARE_DIR/loader/q8b_start.c" "Q8BStart"
build_efi "$FIRMWARE_DIR/probe/q8b_probe.c" "Q8BProbe"
build_efi "$FIRMWARE_DIR/probe/q8b_ufs_probe.c" "Q8BUfsProbe"
build_efi "$FIRMWARE_DIR/probe/q8b_ramtest.c" "Q8BRamTest"
ls -lh "$OUT_FW"/*.efi
