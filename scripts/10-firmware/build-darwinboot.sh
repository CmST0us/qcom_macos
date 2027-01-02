#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

OUT_FW="$BUILD_DIR/firmware"
SRC="$UNIXNU_DIR/build/DarwinBoot/DEBUG_CLANGPDB/AARCH64/DarwinBoot.efi"

if [ ! -f "$SRC" ] && [ "${1:-}" = "--rebuild" ]; then
  log "重新构建 DarwinBoot.efi"
  (cd "$UNIXNU_DIR" && bash scripts/build-darwinboot.sh)
fi

if [ ! -f "$SRC" ]; then
  die "未找到 ${SRC}。请先执行 ./third_party/UniXNU/scripts/build-darwinboot.sh 或传 --rebuild"
fi

"${QCOM_MACOS_PYTHON:-python3}" -I -B - "$SCRIPTS_DIR/lib" "$SRC" "$OUT_FW" <<'PY'
import hashlib
from pathlib import Path
import shutil
import sys

sys.path.insert(0, sys.argv[1])
from artifact_publish import file_revision, media_writer, publication

source, output = map(Path, sys.argv[2:])
if output.is_symlink():
    raise SystemExit(f"Refusing redirected firmware directory: {output}")
with media_writer(output), publication(output, commit_last=(source.name,)) as staged:
    revision = file_revision(source)
    candidate = staged / source.name
    shutil.copy(source, candidate)
    data = candidate.read_bytes()
    if data != source.read_bytes() or file_revision(source) != revision:
        raise SystemExit(f"DarwinBoot changed during staging: {source}")
    # Match the image and driver identity checks used by verify-resident-release.py.
    pe = int.from_bytes(data[60:64], "little")
    if (not data.startswith(b"MZ") or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\xaa"
            or data[pe + 24:pe + 26] != b"\x0b\x02" or b"DARWINBOOT" not in data):
        raise SystemExit(f"Invalid PE32+ AArch64 DarwinBoot driver: {source}")
    digest = hashlib.sha256(data).hexdigest()
print(f"{digest}  {output / source.name}")
PY
