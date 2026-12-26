#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

CLANG="$(detect_llvm_clang)" || die "未找到 clang"
LLD="$(detect_lld_link)" || die "未找到 lld-link (brew install lld)"
OUT_FW="$BUILD_DIR/firmware"
LZ4="$THIRD_PARTY_DIR/lz4/lib"
[ -f "$LZ4/lz4.c" ] || die "缺少锁定的 LZ4 源码，请运行 make fetch"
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

build_efi_multi() {
  local name="$1"
  shift
  local objs=()
  log "编译 UEFI 应用: $name ($# sources)"
  for src in "$@"; do
    local base
    base="$(basename "${src%.c}")"
    local obj="$OUT_FW/${name}_${base}.o"
    local extra=(-ffunction-sections -I"$LZ4")
    if [ "$src" = "$LZ4/lz4.c" ]; then
      # Keep only LZ4_decompress_safe and its dependencies in the EFI application.
      extra+=(-flto -U_MSC_VER -DLZ4_FREESTANDING=1 -DLZ4_memcpy=__builtin_memcpy
              -DLZ4_memset=__builtin_memset -DLZ4_memmove=__builtin_memmove)
    fi
    "$CLANG" --target=aarch64-unknown-windows -ffreestanding -fno-stack-protector \
      -fno-builtin -fshort-wchar -O2 -Wall -Wextra -Wno-unused-parameter \
      "${extra[@]}" -c "$src" -o "$obj"
    objs+=("$obj")
  done
  local efi="$OUT_FW/${name}.efi"
  "$LLD" /subsystem:efi_application /entry:efi_main /nodefaultlib \
    /opt:ref /timestamp:0 "/out:$efi" "${objs[@]}"
  file "$efi" | grep -q "PE32+.*Aarch64" || die "$efi 不是有效 PE32+ AArch64 镜像"
}

HOST_CC="$(command -v cc || command -v clang || command -v gcc || true)"
[ -n "$HOST_CC" ] || die "未找到宿主 C 编译器用于 test_fb_proto"
log "运行宿主 Fastboot 协议单测 (test_fb_proto)"
"$HOST_CC" -Wall -Wextra -Werror -O2 \
  "$FIRMWARE_DIR/fastboot/fb_proto.c" \
  "$FIRMWARE_DIR/fastboot/test_fb_proto.c" \
  -o "$OUT_FW/test_fb_proto"
"$OUT_FW/test_fb_proto"

"$HOST_CC" -Wall -Wextra -Werror -O2 \
  "$FIRMWARE_DIR/fastboot/boot_image.c" \
  "$FIRMWARE_DIR/fastboot/test_boot_image.c" \
  -o "$OUT_FW/test_boot_image"
"$OUT_FW/test_boot_image"

build_efi_multi "Q8BStart" \
  "$FIRMWARE_DIR/loader/q8b_start.c" \
  "$FIRMWARE_DIR/loader/kernel_volume.c" \
  "$FIRMWARE_DIR/fastboot/boot_image.c" \
  "$LZ4/lz4.c"
build_efi "$FIRMWARE_DIR/probe/q8b_probe.c" "Q8BProbe"
build_efi "$FIRMWARE_DIR/probe/q8b_ufs_probe.c" "Q8BUfsProbe"
build_efi "$FIRMWARE_DIR/probe/q8b_ramtest.c" "Q8BRamTest"
build_efi_multi "Q8BFastboot" \
  "$FIRMWARE_DIR/fastboot/q8b_fastboot.c" \
  "$FIRMWARE_DIR/fastboot/boot_image.c" \
  "$FIRMWARE_DIR/loader/kernel_volume.c" \
  "$FIRMWARE_DIR/fastboot/fb_proto.c" \
  "$FIRMWARE_DIR/fastboot/fb_storage.c" \
  "$FIRMWARE_DIR/fastboot/fb_tcp.c"
ls -lh "$OUT_FW"/*.efi
