#!/usr/bin/env bash
# Shared by both kernel recipes after selecting their output tree.
work="$out/RadxaQ8B/$OS_PROFILE/RadxaQ8B_macos"
venv="$BUILD_DIR/data-boot/python"
python="${QCOM_MACOS_PYTHON:-python3.13}"
# A previous make invocation can select the very environment that needs repair.
case "${python#./}" in
    "$venv"/bin/*|build/data-boot/python/bin/*) python=python3.13 ;;
esac
require_cmd "$python"
export PYTHONDONTWRITEBYTECODE=1
"$python" -I -B "$SCRIPTS_DIR/20-kernel/prepare_unixnu.py" \
    --workspace "$UNIXNU_DIR" "$out" "$work" "$venv"
export PATH="$venv/bin:$PATH"
unixnu=("$venv/bin/python3" "$UNIXNU_DIR/unixnu")
