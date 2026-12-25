#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd python3
require_cmd java
python3 "$SCRIPTS_DIR/lib/verify_tla_conformance.py"
