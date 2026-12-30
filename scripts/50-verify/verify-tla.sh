#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd python3
require_cmd java
# 由 Python 的 SPECS 统一维护执行顺序（WirelessRadioHandoff、DualPortEthernet）和 --model 筛选。
exec python3 -B "$SCRIPTS_DIR/lib/verify_tla_conformance.py" "$@"
