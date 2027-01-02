# Optional shell integration for the QcomMacos unixnu CLI.
# Usage: source ./envsetup.sh   (compatible with both bash and zsh)

if [ -n "${BASH_SOURCE:-}" ]; then
  _qcom_macos_src="${BASH_SOURCE[0]}"
elif [ -n "${ZSH_VERSION:-}" ]; then
  _qcom_macos_src="${(%):-%x}"
else
  _qcom_macos_src="$0"
fi

_qcom_macos_previous="${QCOM_MACOS_TOP:-}"
export QCOM_MACOS_TOP="$(cd "$(dirname "$_qcom_macos_src")" && pwd)"
unset _qcom_macos_src

if [ -n "$_qcom_macos_previous" ] && [ "$QCOM_MACOS_TOP" != "$_qcom_macos_previous" ]; then
  if [ "${QCOM_MACOS_DL_DIR:-}" = "$_qcom_macos_previous/dl" ]; then unset QCOM_MACOS_DL_DIR; fi
  if [ "${QCOM_MACOS_OUT_DIR:-}" = "$_qcom_macos_previous/out" ]; then unset QCOM_MACOS_OUT_DIR; fi
  unset QCOM_MACOS_CONFIG QCOM_MACOS_ENV_CONFIG QCOM_MACOS_STORAGE QCOM_MACOS_ENV_STORAGE
fi
unset _qcom_macos_previous
if [ -z "${QCOM_MACOS_CONFIG:-}" ] || [ "$QCOM_MACOS_CONFIG" = "${QCOM_MACOS_ENV_CONFIG:-}" ]; then
  QCOM_MACOS_CONFIG="$(python3 -B "$QCOM_MACOS_TOP/scripts/lib/board_config.py" --selected)" || return $?
  export QCOM_MACOS_ENV_CONFIG="$QCOM_MACOS_CONFIG"
fi
export QCOM_MACOS_CONFIG
if [ -z "${QCOM_MACOS_STORAGE:-}" ] || [ "$QCOM_MACOS_STORAGE" = "${QCOM_MACOS_ENV_STORAGE:-}" ]; then
  QCOM_MACOS_STORAGE="$(python3 -B "$QCOM_MACOS_TOP/scripts/lib/board_config.py" --storage)" || return $?
  export QCOM_MACOS_ENV_STORAGE="$QCOM_MACOS_STORAGE"
fi
export QCOM_MACOS_STORAGE

if [ -z "${QCOM_MACOS_BACKEND:-}" ]; then
  if command -v docker >/dev/null 2>&1 && docker info >/dev/null 2>&1; then
    QCOM_MACOS_BACKEND="docker"
  else
    QCOM_MACOS_BACKEND="host"
  fi
fi
export QCOM_MACOS_BACKEND
export QCOM_MACOS_DOCKER_IMAGE="${QCOM_MACOS_DOCKER_IMAGE:-qcom-macos-builder:sdk-lite}"
export QCOM_MACOS_DL_DIR="${QCOM_MACOS_DL_DIR:-$QCOM_MACOS_TOP/dl}"
export QCOM_MACOS_OUT_DIR="${QCOM_MACOS_OUT_DIR:-$QCOM_MACOS_TOP/out}"

croot() {
  cd "$QCOM_MACOS_TOP" || return $?
}

unixnu() {
  "$QCOM_MACOS_TOP/unixnu" "$@" || return $?
  case " $* " in
    *" target select "*|*" defconfig "*)
      QCOM_MACOS_CONFIG="$(python3 -B "$QCOM_MACOS_TOP/scripts/lib/board_config.py" --selected)" || return $?
      QCOM_MACOS_STORAGE="$(python3 -B "$QCOM_MACOS_TOP/scripts/lib/board_config.py" --storage)" || return $?
      export QCOM_MACOS_CONFIG QCOM_MACOS_ENV_CONFIG="$QCOM_MACOS_CONFIG" QCOM_MACOS_STORAGE QCOM_MACOS_ENV_STORAGE="$QCOM_MACOS_STORAGE" ;;
  esac
}

qcom_macos_configs() {
  unixnu target list
}

qcom_macos_lunch() {
  local chosen="${1:-}"
  if [ -z "$chosen" ]; then
    echo "Available qcom_macos defconfigs:"
    qcom_macos_configs
    echo "Usage: qcom_macos_lunch [defconfig_name] [--storage ufs|nvme]"
    return 0
  fi
  unixnu target select "$@"
}

qcom_macos_make() {
  make -C "$QCOM_MACOS_TOP" --no-print-directory "$@"
}

qcom_macos_docker_build() {
  local target="${1:-sdk-lite}"
  case "$target" in
    sdk-lite) qcom_macos_make docker-image ;;
    full-xnu) qcom_macos_make docker-image-full ;;
    *) echo "Usage: qcom_macos_docker_build [sdk-lite|full-xnu]" >&2; return 1 ;;
  esac
}

qcom_macos_docker_shell() {
  qcom_macos_make docker-shell
}

qcom_macos_flash() {
  local mode="${1:-edl}"
  shift || true
  case "$mode" in
    edl)      qcom_macos_make flash-edl FLASH_ARGS="$*" ;;
    fastboot) qcom_macos_make flash-fastboot FLASH_ARGS="$*" ;;
    adb-dev)  qcom_macos_make flash-adb-dev FLASH_ARGS="$*" ;;
    *) echo "Usage: qcom_macos_flash [edl|fastboot|adb-dev] [args...]" >&2; return 1 ;;
  esac
}

qcom_macos_qemu() {
  qcom_macos_make qemu-smoke
}

qcom_macos_tla() {
  qcom_macos_make verify-tla
}

qcom_macos_doctor() {
  qcom_macos_make doctor
}

# Entry points used by pre-Installer shell scripts.
q8b_configs() { qcom_macos_configs "$@"; }
q8b_lunch() { qcom_macos_lunch "$@"; }
q8b_make() { qcom_macos_make "$@"; }
q8b_docker_build() { qcom_macos_docker_build "$@"; }
q8b_docker_shell() { qcom_macos_docker_shell "$@"; }
q8b_flash() { qcom_macos_flash "$@"; }
q8b_qemu() { qcom_macos_qemu "$@"; }
q8b_tla() { qcom_macos_tla "$@"; }
q8b_doctor() { qcom_macos_doctor "$@"; }

echo "================================================================"
echo " QcomMacos build environment ready"
echo "   QCOM_MACOS_TOP          = $QCOM_MACOS_TOP"
echo "   QCOM_MACOS_CONFIG       = $QCOM_MACOS_CONFIG"
echo "   QCOM_MACOS_STORAGE      = $QCOM_MACOS_STORAGE"
echo "   QCOM_MACOS_BACKEND      = $QCOM_MACOS_BACKEND"
echo "   QCOM_MACOS_DOCKER_IMAGE = $QCOM_MACOS_DOCKER_IMAGE"
echo "   QCOM_MACOS_DL_DIR       = $QCOM_MACOS_DL_DIR"
echo "   Commands: unixnu --help | unixnu target list | unixnu build"
echo "             qcom_macos_configs | qcom_macos_lunch | qcom_macos_docker_build | qcom_macos_make"
echo "             qcom_macos_qemu | qcom_macos_tla | qcom_macos_flash | qcom_macos_doctor | croot"
echo "================================================================"
