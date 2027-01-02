#!/usr/bin/env bash
# Shared constants and helpers for qcom_macos layered scripts.
# All paths resolve strictly relative to this repository root.

_QCOM_MACOS_LIB_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$_QCOM_MACOS_LIB_DIR/../.." && pwd)"
BOARD_DIR="$REPO_ROOT/board"
FIRMWARE_DIR="$REPO_ROOT/firmware"
SPECS_DIR="$REPO_ROOT/specs/tla"
SCRIPTS_DIR="$REPO_ROOT/scripts"
THIRD_PARTY_DIR="$REPO_ROOT/third_party"
UNIXNU_DIR="$THIRD_PARTY_DIR/UniXNU"
SHENG_DIR="$THIRD_PARTY_DIR/UniXNU-sheng"
BUILD_DIR="$REPO_ROOT/build"
OUT_DIR="$REPO_ROOT/out"
BACKUPS_DIR="$REPO_ROOT/backups"

OS_PROFILE="macos-27.3-26C5035r"
IPSW_BUILD="26C5035r"
UNIXNU_WORK="$UNIXNU_DIR/out/RadxaQ8B/$OS_PROFILE/RadxaQ8B_macos"
IPSW_DIR="$UNIXNU_DIR/out/ipsw/$IPSW_BUILD"

# Verified LUN 0 4K geometry (matches specs/tla/UfsPartitionSafety.tla)
QCOM_MACOS_USERDATA_FIRST_LBA=23658752
QCOM_MACOS_USERDATA_LAST_LBA=31246079
QCOM_MACOS_USERDATA_BLOCKS=7587328
QCOM_MACOS_BOOTLOG_BLOCKS=8192
QCOM_MACOS_EARLYLOG_START_LBA=16
QCOM_MACOS_EARLYLOG_COUNT=240
QCOM_MACOS_UEFI_BOOTNEXT="000A"

log() {
  printf '[QcomMacos] %s\n' "$*"
}

die() {
  printf '[QcomMacos] ERROR: %s\n' "$*" >&2
  exit 1
}

require_cmd() {
  local cmd="$1"
  local hint="${2:-}"
  if ! command -v "$cmd" >/dev/null 2>&1; then
    die "缺少命令: $cmd${hint:+ ($hint)}"
  fi
}

detect_llvm_clang() {
  local candidate
  for candidate in \
    "${LLVM_CLANG:-}" \
    "/opt/homebrew/opt/llvm/bin/clang" \
    "/usr/local/opt/llvm/bin/clang" \
    "$(command -v clang 2>/dev/null || true)"; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

detect_lld_link() {
  local candidate
  for candidate in \
    "${LLD_LINK:-}" \
    "/opt/homebrew/bin/lld-link" \
    "/opt/homebrew/opt/lld/bin/lld-link" \
    "/opt/homebrew/opt/llvm/bin/lld-link" \
    "$(command -v lld-link 2>/dev/null || true)"; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

detect_tla2tools() {
  local candidate
  for candidate in \
    "${TLA2TOOLS_JAR:-}" \
    "$HOME/.local/share/tla/tla2tools.jar" \
    "/opt/homebrew/share/tla/tla2tools.jar" \
    "$REPO_ROOT/tools/tla2tools.jar"; do
    if [ -n "$candidate" ] && [ -f "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  return 1
}

detect_qemu_edk2() {
  local candidate
  for candidate in \
    "${QEMU_EDK2_CODE:-}" \
    "/opt/homebrew/share/qemu/edk2-aarch64-code.fd" \
    "/usr/local/share/qemu/edk2-aarch64-code.fd" \
    "/usr/share/AAVMF/AAVMF_CODE.fd"; do
    if [ -n "$candidate" ] && [ -f "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  done
  if [ -d "/opt/homebrew/Cellar/qemu" ]; then
    candidate="$(find /opt/homebrew/Cellar/qemu -name "edk2-aarch64-code.fd" -type f 2>/dev/null | head -n 1 || true)"
    if [ -n "$candidate" ] && [ -f "$candidate" ]; then
      printf '%s\n' "$candidate"
      return 0
    fi
  fi
  return 1
}

verify_qemu_adreno_stage() {
  "${QCOM_MACOS_PYTHON:-python3}" -B - "$SCRIPTS_DIR/lib" "$1" <<'PY'
import json, re, sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from mk_esp_image import ADRENO_PAYLOAD, adreno_stage_metadata, validate_staged_files

stage = Path(sys.argv[2])
options = re.fullmatch(r"adreno-metal(-host)?(?:-dpu([23]))?(-vpu)?", stage.name)
if not options:
    raise SystemExit("Invalid M5 QEMU stage name")
manifest = json.loads((stage / "manifest.json").read_bytes())
payload = {name: (stage / name).read_bytes() for name in ADRENO_PAYLOAD}
validate_staged_files(payload, manifest["files"], native=True)
adreno_stage_metadata(payload, manifest, usb_host=bool(options[1]), dpu_mode=int(options[2] or 0), video=bool(options[3]))
PY
}

copy_qemu_sidecars() {
  python3 - "$1" "$2" "$3" <<'PY'
import hashlib, json, os, subprocess, sys
from pathlib import Path
stage, image, mode = Path(sys.argv[1]), sys.argv[2], sys.argv[3]
files = json.loads((stage / "manifest.json").read_text())["files"]
names = ["kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot"]
names.extend(p for p in ("scratch-data.img", "kernel.macho.gpuaddon") if p in files)
if mode != "tcp":
    names.append("BOOT_ARGS.TXT")
for name in names:
    src = stage / name
    if hashlib.sha256(src.read_bytes()).hexdigest() != files[name]["sha256"]:
        raise SystemExit(f"Stale QEMU sidecar {name}")
    subprocess.run(["mcopy", "-i", image, src, "::/EFI/Q8B/"], check=True,
                   env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
PY
}

boot_args_for_profile() {
  local profile="$1"
  local base="-v serial=3 vc-text=1 debug=0x14e -enable_kprintf_spam kt_fixed_zones=120 -no_slto_panic use_contiguous_hint=0 timebase-hz=24000000 acm_fastsim=1 kernel_stack_pages=2 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 aks=1 aks-sls=3 offline-key-events=1 log=1"
  # SC8280XP GICD_TYPER=0x7b041e (ITLines=30, max_intid=992): native ICC_SGI1R_EL1 only.
  case "$profile" in
    single)
      printf '%s\n' "$base"
      ;;
    smp)
      printf '%s smp=1 armcpu-self-ipi=1 armcpu-edge=1\n' "$base"
      ;;
    data-init)
      printf '%s smp=1 armcpu-self-ipi=1 armcpu-edge=1 data-init-empty=1 aks-data-identity=2 data-persist=2\n' "$base"
      ;;
    data-resume)
      # The overlay header may precede the first successful Data mount.
      # Load the existing identity or finish an interrupted exclusive creation.
      printf '%s smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks-data-identity=2 data-persist=2\n' "$base"
      ;;
    *)
      die "未知 profile: $profile（可选: single | smp | data-init | data-resume）"
      ;;
  esac
}
