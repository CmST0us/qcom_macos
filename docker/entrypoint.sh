#!/usr/bin/env bash
set -euo pipefail
if [ -d /opt/unixnu-linux/bin ]; then
  export PATH="/opt/unixnu-linux/bin:$PATH"
fi
export TLA2TOOLS_JAR="${TLA2TOOLS_JAR:-/opt/tla/tla2tools.jar}"
export QCOM_MACOS_BACKEND=host
exec "$@"
