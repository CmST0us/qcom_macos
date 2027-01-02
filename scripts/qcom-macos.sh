#!/usr/bin/env bash
set -euo pipefail
SCRIPTS_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPTS_DIR/.." && pwd)"

usage() {
  cat <<'EOF'
用法: ./scripts/qcom-macos.sh <command> [args...]

分层命令:
  00-env:     doctor | fetch | docker-image | docker-image-full
  10-fw:      build-uefi | build-darwinboot
  20-kernel:  test-isa | build-kernel [KERNELCACHE]
  30-storage: build-policies | build-userdata | make-data-seed [--dry-run] | stage [--profile P] [--boot-mode auto|oneshot]
  build:      plan | why | os-release | ufs-release | nvme-release | boot-image | os-package | install | update
  40-image:   esp-image | edl-bundle | fastboot-bundle | release
  40-deploy:  qemu [args...] | flash-edl [args...] | flash-fastboot [args...] | flash-userdata [--dry-run] | flash-esp [args...] | boot-once [args...] | harvest [args...]
  50-verify:  verify-tla | verify-repo

日常构建请运行 `./unixnu --help`。可用 `source ./envsetup.sh` 在当前 Shell 加载 unixnu 和 q8b_* 命令。
EOF
}

cmd="${1:-help}"
shift || true

case "$cmd" in
  doctor)            exec bash "$SCRIPTS_DIR/00-env/doctor.sh" "$@" ;;
  fetch)             exec bash "$SCRIPTS_DIR/00-env/fetch-deps.sh" "$@" ;;
  docker-image)      exec make -C "$REPO_ROOT" docker-image "$@" ;;
  docker-image-full) exec make -C "$REPO_ROOT" docker-image-full "$@" ;;
  plan|why|release|os-release|ufs-release|nvme-release|boot-image|os-package|build-uefi|\
  install|update|os-install|os-update|ufs-install|ufs-update|nvme-install|nvme-update)
    for option in "$@"; do
      if [[ "$option" = --* ]]; then exec "$REPO_ROOT/unixnu" "$cmd" "$@"; fi
    done
    exec make -C "$REPO_ROOT" --no-print-directory "$cmd" "$@" ;;
  build-darwinboot)
    if [ "$#" = 0 ]; then exec make -C "$REPO_ROOT" build-darwinboot; fi
    exec bash "$SCRIPTS_DIR/10-firmware/build-darwinboot.sh" "$@" ;;
  test-isa)          exec bash "$SCRIPTS_DIR/20-kernel/test-isa-emu.sh" "$@" ;;
  build-kernel)
    if [ "$#" = 0 ]; then exec make -C "$REPO_ROOT" kernel; fi
    make -C "$REPO_ROOT" xnu-headers test-ramblock-store
    exec bash "$SCRIPTS_DIR/20-kernel/build-kernel.sh" "$@" ;;
  build-policies)
    if [ "$#" = 0 ]; then exec make -C "$REPO_ROOT" policies; fi
    exec bash "$SCRIPTS_DIR/30-storage/build-policies.sh" "$@" ;;
  build-userdata)
    if [ "$#" = 0 ]; then exec make -C "$REPO_ROOT" userdata; fi
    exec bash "$SCRIPTS_DIR/30-storage/build-userdata.sh" "$@" ;;
  make-data-seed)    exec bash "$SCRIPTS_DIR/30-storage/make-data-seed.sh" "$@" ;;
  stage)
    if [ "$#" = 0 ]; then exec make -C "$REPO_ROOT" stage; fi
    exec bash "$SCRIPTS_DIR/30-storage/stage-payload.sh" "$@" ;;
  esp-image)         exec make -C "$REPO_ROOT" esp-image "$@" ;;
  edl-bundle)        exec make -C "$REPO_ROOT" edl-bundle "$@" ;;
  fastboot-bundle)   exec make -C "$REPO_ROOT" fastboot-bundle "$@" ;;
  qemu)              exec bash "$SCRIPTS_DIR/40-deploy/qemu-smoke.sh" "$@" ;;
  flash-edl)         exec make -C "$REPO_ROOT" flash-edl FLASH_ARGS="$*" ;;
  flash-fastboot)    exec make -C "$REPO_ROOT" flash-fastboot FLASH_ARGS="$*" ;;
  flash-userdata)    exec bash "$SCRIPTS_DIR/40-deploy/flash-userdata.sh" "$@" ;;
  flash-esp)         exec bash "$SCRIPTS_DIR/40-deploy/flash-esp.sh" "$@" ;;
  boot-once)         exec bash "$SCRIPTS_DIR/40-deploy/boot-once.sh" "$@" ;;
  harvest)           exec bash "$SCRIPTS_DIR/40-deploy/harvest-logs.sh" "$@" ;;
  verify-tla)        exec bash "$SCRIPTS_DIR/50-verify/verify-tla.sh" "$@" ;;
  verify-repo)       exec bash "$SCRIPTS_DIR/50-verify/verify-repo.sh" "$@" ;;
  help|-h|--help)    usage ;;
  *) printf '未知命令: %s\n\n' "$cmd" >&2; usage >&2; exit 2 ;;
esac
