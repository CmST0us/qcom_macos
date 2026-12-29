#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
python="${Q8B_PYTHON:-python3}"
require_cmd "$python"

log "1/5 Shell 语法检查 (bash -n)"
while IFS= read -r -d '' shfile; do
  bash -n "$shfile"
done < <(find "$SCRIPTS_DIR" "$REPO_ROOT/docker" -name '*.sh' -type f -print0)
bash -n "$REPO_ROOT/envsetup.sh"

log "2/5 Python 语法检查 (py_compile)"
while IFS= read -r -d '' pyfile; do
  "$python" -m py_compile "$pyfile"
done < <(find "$SCRIPTS_DIR" "$BOARD_DIR/scripts" -name '*.py' -type f -print0)

log "3/5 路径卫生检查（禁止硬编码宿主绝对路径与排泄区反向引用）"
"$python" - "$REPO_ROOT" <<'PY'
import re, sys
from pathlib import Path

root = Path(sys.argv[1])
scan_roots = [
    "AGENTS.md", "README.md", ".gitignore", ".dockerignore",
    "Makefile", "envsetup.sh", "configs", "mk", "docker",
    "docs", "specs", "scripts", "firmware", "board", "third_party/pins.json",
]
guest_allow = {
    "board/package/BootDiagExport.c",
    "board/package/BootLatencyFiles.h",
}
abs_pat = re.compile(r"/(Users|home)/([A-Za-z0-9_.-]+)")
restroom_pat = re.compile(r"\b" + "rest" + r"room/")
bad = []

def check_file(p: Path):
    rel = p.relative_to(root).as_posix()
    if any(part in {"__pycache__", ".cache", ".git", "vendor"} for part in p.parts):
        return
    if p.suffix in {".bin", ".o", ".a", ".efi", ".img", ".dmg", ".pyc", ".jar", ".zip"}:
        return
    try:
        text = p.read_text(encoding="utf-8")
    except Exception:
        return
    for lineno, line in enumerate(text.splitlines(), 1):
        for m in abs_pat.finditer(line):
            user = m.group(2)
            if rel in guest_allow and m.group(1) == "Users" and user in {"Shared", "unixnu"}:
                continue
            bad.append(f"{rel}:{lineno}: forbidden host path {m.group(0)}")
        if restroom_pat.search(line):
            bad.append(f"{rel}:{lineno}: forbidden reference to scratch waste dir")

for entry in scan_roots:
    p = root / entry
    if p.is_file():
        check_file(p)
    elif p.is_dir():
        for child in p.rglob("*"):
            if child.is_file():
                check_file(child)

if bad:
    for item in bad:
        print(item, file=sys.stderr)
    raise SystemExit(1)
print("[hygiene] PASS: zero forbidden host paths or scratch-dir references")
PY

log "4/5 ISA、UART、差量载荷、M4 独立包测试和 UEFI 编译"
bash "$SCRIPTS_DIR/20-kernel/test-isa-emu.sh"
"$python" -I -B "$BOARD_DIR/drivers/ShengUfs/tests/check_q8b_layout.py"
mkdir -p "$BUILD_DIR/m4"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_uart.cpp" -o "$BUILD_DIR/m4/test-uart"
"$BUILD_DIR/m4/test-uart"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_activation.c" -o "$BUILD_DIR/m4/test-activation"
"$BUILD_DIR/m4/test-activation"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_bootlog.c" -o "$BUILD_DIR/m4/test-bootlog"
"$BUILD_DIR/m4/test-bootlog"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_snapshot_window.cpp" -o "$BUILD_DIR/m4/test-snapshot-window"
"$BUILD_DIR/m4/test-snapshot-window"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_usb_dma.cpp" -o "$BUILD_DIR/m4/test-usb-dma"
"$BUILD_DIR/m4/test-usb-dma"
mkdir -p "$BUILD_DIR/m5"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_hdr10.c" -o "$BUILD_DIR/m5/test-hdr10"
"$BUILD_DIR/m5/test-hdr10"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_adreno_board.cpp" -o "$BUILD_DIR/m5/test-board"
"$BUILD_DIR/m5/test-board" --strict
for part in pipe smmu misr irq async; do
  "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_q8b_dpu_${part}.cpp" \
    -o "$BUILD_DIR/m5/test-dpu-$part"
  "$BUILD_DIR/m5/test-dpu-$part"
done
if [ "$(uname -s)-$(uname -m)" = Darwin-arm64 ]; then
  "$python" -B "$BOARD_DIR/scripts/test_q8b_adreno_smmu.py"
  "$python" -B "$BOARD_DIR/scripts/test_q8b_adreno_client.py"
  xcrun --sdk macosx clang -std=gnu11 -O2 -Wall -Wextra -Werror -framework VideoToolbox \
    -framework CoreMedia -framework CoreVideo -framework CoreFoundation -framework IOSurface \
    "$BOARD_DIR/scripts/test_q8b_video.c" -o "$BUILD_DIR/m5/test-video"
  "$BUILD_DIR/m5/test-video"
fi
"$python" -B "$BOARD_DIR/scripts/test_q8b_video_vt.py"
"$python" -B "$BOARD_DIR/scripts/test_q8b_video_media.py"
"$python" -B "$BOARD_DIR/scripts/test_q8b_network_trace.py"
"$python" -B "$BOARD_DIR/scripts/test_q8b_radio.py"
"$python" -B "$REPO_ROOT/firmware/loader/test_qfb_delta.py"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/loader/test_boot_log_reader.c" \
  -o "$BUILD_DIR/m4/test-boot-reader"
"$BUILD_DIR/m4/test-boot-reader"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/fastboot/test_fb_storage.c" \
  "$REPO_ROOT/firmware/fastboot/fb_storage.c" "$REPO_ROOT/firmware/fastboot/fb_proto.c" -o "$BUILD_DIR/m4/test-fb-storage"
"$BUILD_DIR/m4/test-fb-storage"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -I"$THIRD_PARTY_DIR/lz4/lib" \
  "$REPO_ROOT/firmware/loader/test_boot_attempt.c" "$REPO_ROOT/firmware/loader/kernel_volume.c" \
  "$REPO_ROOT/firmware/fastboot/boot_image.c" "$THIRD_PARTY_DIR/lz4/lib/lz4.c" -lz \
  -o "$BUILD_DIR/m4/test-boot-attempt"
"$BUILD_DIR/m4/test-boot-attempt"
"$python" -B -m unittest discover -s "$SCRIPTS_DIR/50-verify" -p 'test_m[4567]_*.py'
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh"

log "5/5 TLA+ 模型穷举检验与代码静态一致性核验"
bash "$SCRIPTS_DIR/50-verify/verify-tla.sh"
log "ALL REPO VERIFICATION CHECKS PASSED"
