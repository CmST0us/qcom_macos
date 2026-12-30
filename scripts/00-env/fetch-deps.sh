#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

require_cmd git
require_cmd python3

exec python3 -B "$SCRIPTS_DIR/00-env/dependencies.py" fetch
