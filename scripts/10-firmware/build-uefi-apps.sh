#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

CLANG="$(detect_llvm_clang)" || die "未找到 clang"
LLD="$(detect_lld_link)" || die "未找到 lld-link (brew install lld)"
OUT_FW="$BUILD_DIR/firmware"
LZ4="$THIRD_PARTY_DIR/lz4/lib"
INSTALLER="$FIRMWARE_DIR/installer"
RECOVERY="$FIRMWARE_DIR/recovery"
LOADER="$FIRMWARE_DIR/loader"
FASTBOOT="$FIRMWARE_DIR/fastboot"
SLOTS=("$LOADER/slot_manager.c" "$LOADER/boot_slots.c" "$LOADER/slot_extents.c" "$LOADER/slot_payload.c")
SHA_DIR="$UNIXNU_DIR/drivers/Adreno740"
emulation=0
efi_role=standard
mkdir -p "$BUILD_DIR"
work="$(mktemp -d "$BUILD_DIR/.uefi.XXXXXXXX")"
trap 'rm -rf "$work"' EXIT
images=()

build_efi() {
  local name="$1"
  shift
  local src obj efi="$work/$name.efi"
  local objs=() flags=()
  local common=(--target=aarch64-unknown-windows -ffreestanding -fno-stack-protector
                -fno-builtin -fshort-wchar -O2 -Wall -Wextra -Wno-unused-parameter)
  if [ "$#" -gt 1 ]; then
    common+=(-ffunction-sections -I"$LZ4")
  fi
  case "$efi_role" in
    reset|recovery)
      common+=(-DQCOM_MACOS_RECOVERY)
      if [ "$efi_role" = reset ]; then common+=(-DQCOM_MACOS_RECOVERY_RESET); fi
      if [ "$emulation" = 1 ] && [ "${QCOM_MACOS_RECOVERY_FULL_TEST:-0}" != 1 ]; then
        common+=(-DQCOM_MACOS_RECOVERY_ZERO_FIXTURE)
      fi
      ;;
    ram-fastboot)
      common+=(-DQCOM_MACOS_RECOVERY -DQCOM_MACOS_RAM_FASTBOOT -Wno-unused-function)
      if [ "$emulation" = 1 ]; then common+=(-DQCOM_MACOS_NVME_EMULATION -DQCOM_MACOS_FASTBOOT_QEMU_SLIRP=1); fi
      ;;
    qemu-fastboot) common+=(-DQCOM_MACOS_FASTBOOT_QEMU_SLIRP=1) ;;
  esac
  log "编译 UEFI 应用: $name ($# sources)"
  for src in "$@"; do
    obj="$work/${name}_${#objs[@]}_$(basename "${src%.*}").o"
    flags=("${common[@]}")
    if [[ "$src" == *.cpp ]]; then
      flags+=(-fno-rtti -fno-exceptions -I"$INSTALLER/freestanding" -I"$SHA_DIR")
    fi
    if [[ "$src" == *.S ]]; then flags+=(-I"$work"); fi
    if [ "$emulation" = 1 ] && [ "$src" = "$LOADER/slot_manager.c" ]; then flags+=(-DQCOM_MACOS_NVME_EMULATION); fi
    if [ "$src" = "$INSTALLER/nvme_install.c" ] || [ "$src" = "$RECOVERY/media.c" ]; then
      flags+=(-Wno-unused-function)
      if [ "$emulation" = 1 ]; then
        flags+=(-DQCOM_MACOS_NVME_EMULATION)
      fi
    fi
    if [ "$src" = "$LZ4/lz4.c" ]; then
      # Keep only LZ4_decompress_safe and its dependencies in the EFI application.
      flags+=(-flto -U_MSC_VER -DLZ4_FREESTANDING=1 -DLZ4_memcpy=__builtin_memcpy
              -DLZ4_memset=__builtin_memset -DLZ4_memmove=__builtin_memmove)
    fi
    "$CLANG" "${flags[@]}" -c "$src" -o "$obj"
    objs+=("$obj")
  done
  "$LLD" /subsystem:efi_application /entry:efi_main /nodefaultlib \
    /opt:ref /timestamp:0 "/out:$efi" "${objs[@]}"
  file -b "$efi" | grep -Eiq 'PE32\+.*(Aarch64|ARM64)' || die "$efi 不是有效 PE32+ AArch64 镜像"
  images+=("$efi")
}

build_boot_apps() {
  [ -f "$LZ4/lz4.c" ] || die "缺少锁定的 LZ4 源码，请运行 make fetch"
  HOST_CC="$(command -v cc || command -v clang || command -v gcc || true)"
  [ -n "$HOST_CC" ] || die "未找到宿主 C 编译器用于 test_fb_proto"
  log "运行宿主 Fastboot 协议单测 (test_fb_proto)"
  "$HOST_CC" -Wall -Wextra -Werror -O2 \
    "$FIRMWARE_DIR/fastboot/fb_proto.c" \
    "$FIRMWARE_DIR/fastboot/test_fb_proto.c" \
    -o "$work/test_fb_proto"
  "$work/test_fb_proto"

  "$HOST_CC" -Wall -Wextra -Werror -O2 \
    "$FIRMWARE_DIR/fastboot/boot_image.c" \
    "$FIRMWARE_DIR/fastboot/test_boot_image.c" \
    -o "$work/test_boot_image"
  "$work/test_boot_image"

  build_efi "QcomMacosStart" \
    "$FIRMWARE_DIR/loader/qcom_macos_start.c" \
    "$FIRMWARE_DIR/loader/kernel_volume.c" \
    "$FIRMWARE_DIR/fastboot/boot_image.c" \
    "$LZ4/lz4.c"
  build_efi "RadxaQ8BProbe" "$FIRMWARE_DIR/probe/radxa_q8b_probe.c"
  build_efi "RadxaQ8BUfsProbe" "$FIRMWARE_DIR/probe/radxa_q8b_ufs_probe.c"
  build_efi "RadxaQ8BRamTest" "$FIRMWARE_DIR/probe/radxa_q8b_ramtest.c"
  build_tcp_fastboot QcomMacosFastboot
}

build_tcp_fastboot() {
  build_efi "$1" \
    "$FIRMWARE_DIR/fastboot/qcom_macos_fastboot.c" \
    "$FIRMWARE_DIR/fastboot/boot_image.c" \
    "$FIRMWARE_DIR/loader/kernel_volume.c" \
    "$FIRMWARE_DIR/fastboot/fb_proto.c" \
    "$FIRMWARE_DIR/fastboot/fb_storage.c" \
    "$FIRMWARE_DIR/fastboot/fb_tcp.c"
}

case "${1:-}" in
  --ram-fastboot|--qemu-ram-fastboot)
    app=RadxaQ8BRamFastboot
    transport="$FASTBOOT/fb_usb_efi.c"
    if [ "$1" = --qemu-ram-fastboot ]; then
      app=RadxaQ8BRamFastbootTest
      transport="$FASTBOOT/fb_tcp.c"
      emulation=1
    fi
    efi_role=ram-fastboot build_efi "$app" "$INSTALLER/nvme_install.c" "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp" \
      "$FASTBOOT/fb_proto.c" "$FASTBOOT/ram_install.c" "$transport"
    if [ "$emulation" = 1 ]; then
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-ram-fastboot.py" "$work/$app.efi"
      exit 0
    fi
    shift
    ;;
  --slot-manager|--qemu-slots)
    app=QcomMacosSlotStart
    if [ "$1" = --qemu-slots ]; then
      emulation=1
      app=QcomMacosSlotStartTest
    fi
    build_efi "$app" "$LOADER/slot_start.c" "${SLOTS[@]}" "$LOADER/kernel_volume.c" \
      "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp"
    if [ "$emulation" = 1 ]; then
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-slots.py" "$work/$app.efi"
      exit 0
    fi
    shift
    ;;
  --qemu-fastboot)
    efi_role=qemu-fastboot build_tcp_fastboot QcomMacosFastbootTest
    shift
    ;;
  --recovery-lab|--recovery-reset|--qemu-reset)
    cd "$REPO_ROOT"
    python="${QCOM_MACOS_PYTHON:-python3}"
    embed=("$python" -I -B "$SCRIPTS_DIR/10-firmware/embed-recovery.py" "$work/embedded.S")
    if [ "$1" = --recovery-lab ]; then
      "${embed[@]}"
      build_efi QcomMacosApfsLab "$RECOVERY/lab.c" "$RECOVERY/runtime.c" "$FIRMWARE_DIR/loader/kernel_volume.c" \
        "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp" "$work/embedded.S"
    else
      app=QcomMacos-RadxaQ8B-ResetData
      if [ "$1" = --qemu-reset ]; then
        app=QcomMacosResetDataTest
        emulation=1
        "$python" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-reset.py" --prepare "$work/reset.bin"
        "${embed[@]}" --fixture "$work/reset.bin"
      elif [ "${2:-}" = --source ]; then
        "${embed[@]}" --system "${3:?--source requires a Recovery source}"
        shift 2
      else
        "${embed[@]}" --system "$UNIXNU_WORK/userdata/userdata-root.img"
      fi
      efi_role=reset build_efi "$app" "$INSTALLER/nvme_install.c" "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp" \
        "$RECOVERY/menu.c" "$RECOVERY/media.c" "$RECOVERY/runtime.c" "$FIRMWARE_DIR/loader/kernel_volume.c" "$work/embedded.S"
      if [ "$emulation" = 1 ] && [ "${2:-}" != --check-only ]; then
        "$python" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-reset.py" "$work/$app.efi"
        exit 0
      fi
    fi
    shift
    ;;
  --ufs-inventory)
    build_efi RadxaQ8BUfsInventory "$RECOVERY/test_ufs_probe.c"
    shift
    ;;
  --recovery|--qemu-recovery|--recovery-test|--qemu-slot-update)
    app=QcomMacos-Recovery
    if [ "$1" != --recovery ]; then
      emulation=1
      app=QcomMacosRecoveryTest
    fi
    [ -f "$SHA_DIR/NativeAdrenoSha256.cpp" ] || die "缺少锁定的 UniXNU 源码，请运行 ./unixnu fetch"
    efi_role=recovery build_efi "$app" "$INSTALLER/nvme_install.c" "$INSTALLER/nvme_tcp.c" \
      "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp" \
      "$RECOVERY/menu.c" "$RECOVERY/media.c" "$RECOVERY/runtime.c" "$LOADER/kernel_volume.c" \
      "$RECOVERY/slot_media.c" "$RECOVERY/slot_update.c" "${SLOTS[@]}"
    if [ "$1" = --qemu-recovery ]; then
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-recovery.py" "$work/$app.efi"
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-provision.py" "$work/$app.efi"
      exit 0
    fi
    if [ "$1" = --qemu-slot-update ]; then
      build_efi QcomMacosSlotStartTest "$LOADER/slot_start.c" "${SLOTS[@]}" "$LOADER/kernel_volume.c" \
        "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp"
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-slot-update.py" \
        "$work/$app.efi" "$work/QcomMacosSlotStartTest.efi"
      exit 0
    fi
    shift
    ;;
  --storage-installer|--nvme-installer|--qemu-nvme-installer)
    app=QcomMacos-Installer
    if [ "$1" = --nvme-installer ]; then app=Q8BNvmeInstall; fi
    if [ "$1" = --qemu-nvme-installer ]; then
      emulation=1
    fi
    shift
    [ -f "$SHA_DIR/NativeAdrenoSha256.cpp" ] || die "缺少锁定的 UniXNU 源码，请运行 ./unixnu fetch"
    build_efi "$app" "$INSTALLER/nvme_install.c" "$INSTALLER/nvme_tcp.c" \
      "$INSTALLER/nvme_hash.cpp" "$SHA_DIR/NativeAdrenoSha256.cpp" "$LOADER/slot_extents.c"
    if [ "$emulation" = 1 ]; then
      "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/50-verify/verify-qemu-nvme-installer.py" \
        "$work/$app.efi"
      exit 0
    fi
    ;;
  ""|--check-only) build_boot_apps ;;
  *) die "未知 UEFI 构建参数 $1" ;;
esac

if [ "${1:-}" = --check-only ]; then
  log "已校验 ${#images[@]} 个 UEFI 应用"
  exit 0
fi

# Publish only the checked images. DarwinBoot and other firmware share this directory.
"${QCOM_MACOS_PYTHON:-python3}" -I -B - "$SCRIPTS_DIR/lib" "$OUT_FW" "${images[@]}" <<'PY'
from pathlib import Path
import shutil
import sys

sys.path.insert(0, sys.argv[1])
from artifact_publish import media_writer, publication
from release_names import previous_names

output = Path(sys.argv[2])
if output.is_symlink():
    raise SystemExit(f"Refusing redirected firmware directory: {output}")
images = list(map(Path, sys.argv[3:]))
retired = previous_names(image.name for image in images)
with media_writer(output), publication(output, commit_last=(images[0].name,), optional=retired) as staged:
    for image in images:
        shutil.move(image, staged / image.name)
PY
log "已发布 ${#images[@]} 个 UEFI 应用到 $OUT_FW"
