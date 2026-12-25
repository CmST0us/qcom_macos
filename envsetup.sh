# Buildroot / Yocto / AOSP style environment setup for qcom_macos.
# Usage: source ./envsetup.sh   (compatible with both bash and zsh)

if [ -n "${BASH_SOURCE:-}" ]; then
  _q8b_src="${BASH_SOURCE[0]}"
elif [ -n "${ZSH_VERSION:-}" ]; then
  _q8b_src="${(%):-%x}"
else
  _q8b_src="$0"
fi

export Q8B_TOP="$(cd "$(dirname "$_q8b_src")" && pwd)"
unset _q8b_src

if [ -z "${Q8B_CONFIG:-}" ]; then
  if [ -f "$Q8B_TOP/.q8b-config" ]; then
    Q8B_CONFIG="$(tr -d '[:space:]' < "$Q8B_TOP/.q8b-config")"
  else
    Q8B_CONFIG="q8b_macos27_edl_standalone_defconfig"
  fi
fi
export Q8B_CONFIG

if [ -z "${Q8B_BACKEND:-}" ]; then
  if command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    Q8B_BACKEND="docker"
  else
    Q8B_BACKEND="host"
  fi
fi
export Q8B_BACKEND
export Q8B_DOCKER_IMAGE="${Q8B_DOCKER_IMAGE:-qcom-macos-builder:sdk-lite}"
export Q8B_DL_DIR="${Q8B_DL_DIR:-$Q8B_TOP/dl}"
export Q8B_OUT_DIR="${Q8B_OUT_DIR:-$Q8B_TOP/out}"

croot() {
  cd "$Q8B_TOP" || return $?
}

q8b_configs() {
  local f
  for f in "$Q8B_TOP"/configs/*_defconfig; do
    [ -f "$f" ] || continue
    basename "$f"
  done
}

q8b_lunch() {
  local chosen="${1:-}"
  if [ -z "$chosen" ]; then
    echo "Available qcom_macos defconfigs:"
    q8b_configs
    echo "Usage: q8b_lunch <defconfig_name>"
    return 0
  fi
  case "$chosen" in
    *_defconfig) ;;
    *) chosen="${chosen}_defconfig" ;;
  esac
  if [ ! -f "$Q8B_TOP/configs/$chosen" ]; then
    echo "[envsetup] ERROR: config not found: configs/$chosen" >&2
    return 1
  fi
  export Q8B_CONFIG="$chosen"
  printf '%s\n' "$chosen" > "$Q8B_TOP/.q8b-config"
  echo "[envsetup] Selected Q8B_CONFIG=$Q8B_CONFIG"
}

q8b_make() {
  make -C "$Q8B_TOP" \
    Q8B_CONFIG="$Q8B_CONFIG" \
    Q8B_BACKEND="$Q8B_BACKEND" \
    Q8B_DOCKER_IMAGE="$Q8B_DOCKER_IMAGE" \
    Q8B_DL_DIR="$Q8B_DL_DIR" \
    Q8B_OUT_DIR="$Q8B_OUT_DIR" \
    "$@"
}

q8b_docker_build() {
  local target="${1:-sdk-lite}"
  case "$target" in
    sdk-lite) q8b_make docker-image ;;
    full-xnu) q8b_make docker-image-full ;;
    *) echo "Usage: q8b_docker_build [sdk-lite|full-xnu]" >&2; return 1 ;;
  esac
}

q8b_docker_shell() {
  q8b_make docker-shell
}

q8b_flash() {
  local mode="${1:-edl}"
  shift || true
  case "$mode" in
    edl)      q8b_make flash-edl FLASH_ARGS="$*" ;;
    fastboot) q8b_make flash-fastboot FLASH_ARGS="$*" ;;
    adb-dev)  q8b_make flash-adb-dev FLASH_ARGS="$*" ;;
    *) echo "Usage: q8b_flash [edl|fastboot|adb-dev] [args...]" >&2; return 1 ;;
  esac
}

q8b_qemu() {
  q8b_make qemu-smoke
}

q8b_tla() {
  q8b_make verify-tla
}

q8b_doctor() {
  q8b_make doctor
}

echo "================================================================"
echo " qcom_macos build environment ready"
echo "   Q8B_TOP          = $Q8B_TOP"
echo "   Q8B_CONFIG       = $Q8B_CONFIG"
echo "   Q8B_BACKEND      = $Q8B_BACKEND"
echo "   Q8B_DOCKER_IMAGE = $Q8B_DOCKER_IMAGE"
echo "   Q8B_DL_DIR       = $Q8B_DL_DIR"
echo "   Commands: q8b_configs | q8b_lunch | q8b_docker_build | q8b_make"
echo "             q8b_qemu | q8b_tla | q8b_flash | q8b_doctor | croot"
echo "================================================================"
