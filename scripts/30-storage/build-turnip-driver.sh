#!/usr/bin/env bash
# Build just the native M5 Turnip ICD. The runtime packager signs the final copy.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
cd "$REPO_ROOT"

python="${QCOM_MACOS_PYTHON:-python3.13}"
for tool in "$python" xcrun ninja glslangValidator flex make m4 git curl tar; do
    require_cmd "$tool"
done
exec "$python" -B "$SCRIPTS_DIR/30-storage/build-turnip-driver.py"
