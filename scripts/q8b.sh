#!/usr/bin/env bash
set -euo pipefail
SCRIPTS_DIR="$(cd "$(dirname "$0")" && pwd)"

usage() {
  cat <<'EOF'
用法: ./scripts/q8b.sh <command> [args...]

分层命令:
  00-env:     doctor | fetch
  10-fw:      build-uefi | build-darwinboot
  20-kernel:  test-isa | build-kernel [KERNELCACHE]
  30-storage: build-policies | build-userdata | make-data-seed [--dry-run] | stage [--profile single|smp|m3b-init|m3b-resume]
  40-deploy:  qemu [--profile P] | flash-userdata [--dry-run] | flash-esp [--profile P] [--dry-run] | boot-once [--no-power|--dry-run] | harvest [--tag T] [--power-cycle]
  50-verify:  verify-tla | verify-repo
EOF
}

cmd="${1:-help}"
shift || true

case "$cmd" in
  doctor)           exec bash "$SCRIPTS_DIR/00-env/doctor.sh" "$@" ;;
  fetch)            exec bash "$SCRIPTS_DIR/00-env/fetch-deps.sh" "$@" ;;
  build-uefi)       exec bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" "$@" ;;
  build-darwinboot) exec bash "$SCRIPTS_DIR/10-firmware/build-darwinboot.sh" "$@" ;;
  test-isa)         exec bash "$SCRIPTS_DIR/20-kernel/test-isa-emu.sh" "$@" ;;
  build-kernel)     exec bash "$SCRIPTS_DIR/20-kernel/build-kernel.sh" "$@" ;;
  build-policies)   exec bash "$SCRIPTS_DIR/30-storage/build-policies.sh" "$@" ;;
  build-userdata)   exec bash "$SCRIPTS_DIR/30-storage/build-userdata.sh" "$@" ;;
  make-data-seed)   exec bash "$SCRIPTS_DIR/30-storage/make-data-seed.sh" "$@" ;;
  stage)            exec bash "$SCRIPTS_DIR/30-storage/stage-payload.sh" "$@" ;;
  qemu)             exec bash "$SCRIPTS_DIR/40-deploy/qemu-smoke.sh" "$@" ;;
  flash-userdata)   exec bash "$SCRIPTS_DIR/40-deploy/flash-userdata.sh" "$@" ;;
  flash-esp)        exec bash "$SCRIPTS_DIR/40-deploy/flash-esp.sh" "$@" ;;
  boot-once)        exec bash "$SCRIPTS_DIR/40-deploy/boot-once.sh" "$@" ;;
  harvest)          exec bash "$SCRIPTS_DIR/40-deploy/harvest-logs.sh" "$@" ;;
  verify-tla)       exec bash "$SCRIPTS_DIR/50-verify/verify-tla.sh" "$@" ;;
  verify-repo)      exec bash "$SCRIPTS_DIR/50-verify/verify-repo.sh" "$@" ;;
  help|-h|--help)   usage ;;
  *) printf '未知命令: %s\n\n' "$cmd" >&2; usage >&2; exit 2 ;;
esac
