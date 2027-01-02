#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

exec "${QCOM_MACOS_PYTHON:-python3}" -I -B "$SCRIPTS_DIR/lib/extract_raw_windows.py" policies "$@"
