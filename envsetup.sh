# Optional shell integration for the Q8B unixnu CLI.
# Usage: source ./envsetup.sh   (compatible with both bash and zsh)

if [ -n "${BASH_SOURCE:-}" ]; then
  _q8b_src="${BASH_SOURCE[0]}"
elif [ -n "${ZSH_VERSION:-}" ]; then
  _q8b_src="${(%):-%x}"
else
  _q8b_src="$0"
fi

_q8b_previous="${Q8B_TOP:-}"
export Q8B_TOP="$(cd "$(dirname "$_q8b_src")" && pwd)"
unset _q8b_src

if [ -n "$_q8b_previous" ] && [ "$Q8B_TOP" != "$_q8b_previous" ]; then
  if [ "${Q8B_DL_DIR:-}" = "$_q8b_previous/dl" ]; then unset Q8B_DL_DIR; fi
  if [ "${Q8B_OUT_DIR:-}" = "$_q8b_previous/out" ]; then unset Q8B_OUT_DIR; fi
  unset Q8B_CONFIG Q8B_ENV_CONFIG Q8B_STORAGE Q8B_ENV_STORAGE
fi
unset _q8b_previous
if [ -z "${Q8B_CONFIG:-}" ] || [ "$Q8B_CONFIG" = "${Q8B_ENV_CONFIG:-}" ]; then
  Q8B_CONFIG="$(python3 -B "$Q8B_TOP/scripts/lib/board_config.py" --selected)" || return $?
  export Q8B_ENV_CONFIG="$Q8B_CONFIG"
fi
export Q8B_CONFIG
if [ -z "${Q8B_STORAGE:-}" ] || [ "$Q8B_STORAGE" = "${Q8B_ENV_STORAGE:-}" ]; then
  Q8B_STORAGE="$(python3 -B "$Q8B_TOP/scripts/lib/board_config.py" --storage)" || return $?
  export Q8B_ENV_STORAGE="$Q8B_STORAGE"
fi
export Q8B_STORAGE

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

unixnu() {
  "$Q8B_TOP/unixnu" "$@" || return $?
  case " $* " in
    *" target select "*|*" defconfig "*)
      Q8B_CONFIG="$(python3 -B "$Q8B_TOP/scripts/lib/board_config.py" --selected)" || return $?
      Q8B_STORAGE="$(python3 -B "$Q8B_TOP/scripts/lib/board_config.py" --storage)" || return $?
      export Q8B_CONFIG Q8B_ENV_CONFIG="$Q8B_CONFIG" Q8B_STORAGE Q8B_ENV_STORAGE="$Q8B_STORAGE" ;;
  esac
}

q8b_configs() {
  unixnu target list
}

q8b_lunch() {
  local chosen="${1:-}"
  if [ -z "$chosen" ]; then
    echo "Available qcom_macos defconfigs:"
    q8b_configs
    echo "Usage: q8b_lunch [defconfig_name] [--storage ufs|nvme]"
    return 0
  fi
  unixnu target select "$@"
}

q8b_make() {
  make -C "$Q8B_TOP" --no-print-directory "$@"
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
echo "   Q8B_STORAGE      = $Q8B_STORAGE"
echo "   Q8B_BACKEND      = $Q8B_BACKEND"
echo "   Q8B_DOCKER_IMAGE = $Q8B_DOCKER_IMAGE"
echo "   Q8B_DL_DIR       = $Q8B_DL_DIR"
echo "   Commands: unixnu --help | unixnu target list | unixnu build"
echo "             q8b_configs | q8b_lunch | q8b_docker_build | q8b_make"
echo "             q8b_qemu | q8b_tla | q8b_flash | q8b_doctor | croot"
echo "================================================================"
