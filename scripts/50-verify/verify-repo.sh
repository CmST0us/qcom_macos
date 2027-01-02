#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
python="${QCOM_MACOS_PYTHON:-python3}"
require_cmd "$python"

log "1/5 Shell 语法检查 (bash -n)"
while IFS= read -r -d '' shfile; do
  bash -n "$shfile"
done < <(find "$SCRIPTS_DIR" "$REPO_ROOT/docker" -name '*.sh' -type f -print0)
bash -n "$REPO_ROOT/envsetup.sh"

log "2/5 Python 语法检查 (py_compile)"
test -x "$REPO_ROOT/unixnu" || die "unixnu 需要可执行权限"
"$python" -B - "$REPO_ROOT/unixnu" "$SCRIPTS_DIR" "$BOARD_DIR/scripts" <<'PY'
from pathlib import Path
import py_compile
import sys
import tempfile

with tempfile.TemporaryDirectory() as scratch:
    for root in map(Path, sys.argv[1:]):
        for path in (root,) if root.is_file() else root.rglob("*.py"):
            py_compile.compile(str(path), cfile=str(Path(scratch) / "check.pyc"), doraise=True)
PY

log "3/5 路径与自明性命名卫生检查（禁止宿主绝对路径、排泄区引用及里程碑节点命名）"
"$python" - "$REPO_ROOT" <<'PY'
import ast, re, sys
from pathlib import Path

root = Path(sys.argv[1])
scan_roots = [
    "AGENTS.md", "README.md", ".gitignore", ".dockerignore",
    "unixnu", "Makefile", "envsetup.sh", "configs", "mk", "docker",
    "docs", "specs", "scripts", "firmware", "board", "third_party/pins.json",
]
guest_allow = {
    "board/package/BootDiagExport.c",
    "board/package/BootLatencyFiles.h",
}
abs_pat = re.compile(r"/(Users|home)/([A-Za-z0-9_.-]+)")
restroom_pat = re.compile(r"\b" + "rest" + r"room/")
milestone_pat = re.compile(r"(?<![A-Za-z0-9])(m[0-7][ab]?|M[0-7][ab]?|os[1-3]|OS[1-3])(?=[_-]|[A-Z]|[^A-Za-z0-9]|$)")
make_target_pat = re.compile(r"^([A-Za-z0-9_.-]+(?:\s+[A-Za-z0-9_.-]+)*)\s*:(?!=)")
make_var_pat = re.compile(r"^(?:export\s+|override\s+)?([A-Za-z0-9_]+)\s*(?:\?=|:=|\+=|=)")
bad = []

def check_file(p: Path):
    rel = p.relative_to(root).as_posix()
    if any(part in {"__pycache__", ".cache", ".git", "vendor"} for part in p.parts):
        return
    if milestone_pat.search(rel):
        bad.append(f"{rel}: forbidden milestone token in repository path")
    if p.suffix in {".bin", ".o", ".a", ".efi", ".img", ".dmg", ".pyc", ".jar", ".zip", ".pyz"}:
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
    if p.suffix == ".tla":
        for m in re.finditer(r"-+\s*MODULE\s+([A-Za-z0-9_]+)\s*-+", text):
            if milestone_pat.search(m.group(1)):
                bad.append(f"{rel}: forbidden milestone token in TLA+ module {m.group(1)}")
    if p.suffix == ".py" or rel == "unixnu":
        tree = ast.parse(text, filename=rel)
        for node in ast.walk(tree):
            if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef, ast.ClassDef)) and milestone_pat.search(node.name):
                bad.append(f"{rel}:{node.lineno}: forbidden milestone symbol {node.name}")
            elif isinstance(node, ast.alias):
                for ident in filter(None, (node.name, node.asname)):
                    if milestone_pat.search(ident):
                        bad.append(f"{rel}: forbidden milestone import {ident}")
            elif isinstance(node, ast.arg) and milestone_pat.search(node.arg):
                bad.append(f"{rel}:{node.lineno}: forbidden milestone parameter {node.arg}")
            elif isinstance(node, ast.Assign):
                for tgt in node.targets:
                    if isinstance(tgt, ast.Name) and milestone_pat.search(tgt.id):
                        bad.append(f"{rel}:{node.lineno}: forbidden milestone variable {tgt.id}")
    if rel == "Makefile" or rel.startswith(("mk/", "configs/")):
        for lineno, line in enumerate(text.splitlines(), 1):
            s = line.strip()
            if not s or s.startswith("#") or line.startswith("\t"):
                continue
            if vm := make_var_pat.match(s):
                name = vm.group(1)
                if milestone_pat.search(name):
                    bad.append(f"{rel}:{lineno}: forbidden milestone Make/config variable {name}")
                if rel.startswith("configs/") and name in {"QCOM_MACOS_TARGET_NAME", "QCOM_MACOS_BOOT_PROFILE"}:
                    val = s.split("=", 1)[1].strip()
                    if milestone_pat.search(val):
                        bad.append(f"{rel}:{lineno}: forbidden milestone config value {name}={val}")
            elif tm := make_target_pat.match(s):
                for target in tm.group(1).split():
                    if not target.startswith(".") and "$" not in target and milestone_pat.search(target):
                        bad.append(f"{rel}:{lineno}: forbidden milestone Make target {target}")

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
print("[hygiene] PASS: zero forbidden host paths, scratch-dir references, or milestone-named components")
PY

log "4/5 ISA、UART、差量载荷、独立包测试和 UEFI 编译"
bash "$SCRIPTS_DIR/20-kernel/test-isa-emu.sh"
"$python" -I -B "$BOARD_DIR/drivers/ShengUfs/tests/check_qcom_macos_layout.py"
mkdir -p "$BUILD_DIR/radxa-q8b-nvme"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_radxa_q8b_nvme_pcie.cpp" -o "$BUILD_DIR/radxa-q8b-nvme/test-pcie"
"$BUILD_DIR/radxa-q8b-nvme/test-pcie"
"$python" -I -B "$BOARD_DIR/scripts/test_qcom_macos_nvme_host.py"
mkdir -p "$BUILD_DIR/cpu-metal"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_radxa_q8b_uart.cpp" -o "$BUILD_DIR/cpu-metal/test-uart"
"$BUILD_DIR/cpu-metal/test-uart"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_qcom_macos_activation.c" -o "$BUILD_DIR/cpu-metal/test-activation"
"$BUILD_DIR/cpu-metal/test-activation"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_qcom_macos_bootlog.c" -o "$BUILD_DIR/cpu-metal/test-bootlog"
"$BUILD_DIR/cpu-metal/test-bootlog"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_qcom_macos_snapshot_window.cpp" -o "$BUILD_DIR/cpu-metal/test-snapshot-window"
"$BUILD_DIR/cpu-metal/test-snapshot-window"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_radxa_q8b_usb_dma.cpp" -o "$BUILD_DIR/cpu-metal/test-usb-dma"
"$BUILD_DIR/cpu-metal/test-usb-dma"
mkdir -p "$BUILD_DIR/adreno"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_qcom_macos_hdr10.c" -o "$BUILD_DIR/adreno/test-hdr10"
"$BUILD_DIR/adreno/test-hdr10"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_radxa_q8b_adreno_board.cpp" -o "$BUILD_DIR/adreno/test-board"
"$BUILD_DIR/adreno/test-board" --strict
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pthread "$BOARD_DIR/scripts/test_radxa_q8b_dp_audio.cpp" \
  -o "$BUILD_DIR/adreno/test-dp-audio"
"$BUILD_DIR/adreno/test-dp-audio"
audio_src="$REPO_ROOT/third_party/UniXNU-sheng/package"
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pthread "$BOARD_DIR/scripts/test_radxa_q8b_usb_device.cpp" \
  -o "$BUILD_DIR/adreno/test-usb-device"
"$BUILD_DIR/adreno/test-usb-device"
for part in session policy phy dp mirror; do
  "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -pthread -I"$audio_src" \
    "$BOARD_DIR/scripts/test_radxa_q8b_typec_$part.cpp" -o "$BUILD_DIR/adreno/test-typec-$part"
  "$BUILD_DIR/adreno/test-typec-$part"
done
for part in ShengGpr ShengAudioReach; do
  "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$audio_src/$part.c" -o "$BUILD_DIR/adreno/$part.o" -c
done
"${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror -I"$audio_src" "$BOARD_DIR/scripts/test_radxa_q8b_audio_reach.cpp" \
  "$BUILD_DIR/adreno/ShengGpr.o" "$BUILD_DIR/adreno/ShengAudioReach.o" -o "$BUILD_DIR/adreno/test-audio-reach"
"$BUILD_DIR/adreno/test-audio-reach"
for fault in map open oob disconnect; do
  "$BUILD_DIR/adreno/test-audio-reach" "$fault"
done
for part in pipe smmu misr irq async; do
  "${CXX:-c++}" -std=c++17 -O2 -Wall -Wextra -Werror "$BOARD_DIR/scripts/test_radxa_q8b_dpu_${part}.cpp" \
    -o "$BUILD_DIR/adreno/test-dpu-$part"
  "$BUILD_DIR/adreno/test-dpu-$part"
done
if [ "$(uname -s)-$(uname -m)" = Darwin-arm64 ]; then
  "$python" -B "$BOARD_DIR/scripts/test_radxa_q8b_adreno_smmu.py"
  "$python" -B "$BOARD_DIR/scripts/test_radxa_q8b_adreno_client.py"
  xcrun --sdk macosx clang -std=gnu11 -O2 -Wall -Wextra -Werror -framework VideoToolbox \
    -framework CoreMedia -framework CoreVideo -framework CoreFoundation -framework IOSurface \
    "$BOARD_DIR/scripts/test_qcom_macos_video.c" -o "$BUILD_DIR/adreno/test-video"
  "$BUILD_DIR/adreno/test-video"
fi
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_video_vt.py"
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_video_media.py"
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_network_trace.py"
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_radio.py"
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_recovery_data.py"
"$python" -B "$REPO_ROOT/firmware/loader/test_qfb_delta.py"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/loader/test_boot_log_reader.c" \
  -o "$BUILD_DIR/cpu-metal/test-boot-reader"
"$BUILD_DIR/cpu-metal/test-boot-reader"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/recovery/menu.c" \
  "$REPO_ROOT/firmware/recovery/test_menu.c" -o "$BUILD_DIR/cpu-metal/test-recovery-menu"
"$BUILD_DIR/cpu-metal/test-recovery-menu"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/recovery/runtime.c" \
  "$REPO_ROOT/firmware/loader/kernel_volume.c" "$REPO_ROOT/firmware/recovery/test_runtime.c" \
  -o "$BUILD_DIR/cpu-metal/test-recovery-runtime"
"$BUILD_DIR/cpu-metal/test-recovery-runtime"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/recovery/test_ufs_probe.c" \
  -o "$BUILD_DIR/cpu-metal/test-ufs-inventory"
"$BUILD_DIR/cpu-metal/test-ufs-inventory"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/loader/boot_slots.c" \
  "$REPO_ROOT/firmware/loader/test_boot_slots.c" -o "$BUILD_DIR/cpu-metal/test-boot-slots"
"$BUILD_DIR/cpu-metal/test-boot-slots"
"$python" -B "$BOARD_DIR/scripts/test_qcom_macos_slot_health.py"
loader="$REPO_ROOT/firmware/loader"
recovery="$REPO_ROOT/firmware/recovery"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$loader/slot_extents.c" "$loader/test_slot_extents.c" \
  -o "$BUILD_DIR/cpu-metal/test-slot-extents"
"$BUILD_DIR/cpu-metal/test-slot-extents"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -DQCOM_MACOS_SLOT_TEST_SECONDS=14 \
  "$loader/slot_payload.c" "$loader/test_slot_payload.c" \
  "$loader/kernel_volume.c" -o "$BUILD_DIR/cpu-metal/test-slot-payload"
"$BUILD_DIR/cpu-metal/test-slot-payload"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$recovery/slot_update.c" "$recovery/test_slot_update.c" \
  "$loader/boot_slots.c" -o "$BUILD_DIR/cpu-metal/test-slot-update"
"$BUILD_DIR/cpu-metal/test-slot-update"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$loader/slot_manager.c" "$loader/slot_start.c" \
  "$loader/boot_slots.c" "$loader/slot_extents.c" "$loader/test_slot_manager.c" "$recovery/slot_update.c" \
  -o "$BUILD_DIR/cpu-metal/test-slot-manager"
"$BUILD_DIR/cpu-metal/test-slot-manager"
for slirp in 0 1; do
  "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -DQCOM_MACOS_FASTBOOT_QEMU_SLIRP="$slirp" \
    "$REPO_ROOT/firmware/fastboot/test_fb_tcp.c" "$REPO_ROOT/firmware/fastboot/fb_proto.c" \
    -o "$BUILD_DIR/cpu-metal/test-fb-tcp"
  "$BUILD_DIR/cpu-metal/test-fb-tcp"
done
for part in plan probe; do
  "${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/installer/test_nvme_${part}.c" \
    -o "$BUILD_DIR/cpu-metal/test-nvme-$part"
  "$BUILD_DIR/cpu-metal/test-nvme-$part"
done
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror "$REPO_ROOT/firmware/fastboot/test_fb_storage.c" \
  "$REPO_ROOT/firmware/fastboot/fb_storage.c" "$REPO_ROOT/firmware/fastboot/fb_proto.c" -o "$BUILD_DIR/cpu-metal/test-fb-storage"
"$BUILD_DIR/cpu-metal/test-fb-storage"
"${CC:-cc}" -std=c11 -O2 -Wall -Wextra -Werror -I"$THIRD_PARTY_DIR/lz4/lib" \
  "$REPO_ROOT/firmware/loader/test_boot_attempt.c" "$REPO_ROOT/firmware/loader/kernel_volume.c" \
  "$REPO_ROOT/firmware/fastboot/boot_image.c" "$THIRD_PARTY_DIR/lz4/lib/lz4.c" -lz \
  -o "$BUILD_DIR/cpu-metal/test-boot-attempt"
"$BUILD_DIR/cpu-metal/test-boot-attempt"
"$python" -B -m unittest discover -s "$SCRIPTS_DIR/50-verify" -p 'test_*.py'
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --check-only
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --nvme-installer --check-only
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --storage-installer --check-only
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --ram-fastboot --check-only
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --recovery --check-only
bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --slot-manager --check-only
# Link the Data-only configuration without needing macOS release assets or a VM.
QCOM_MACOS_PYTHON="$python" bash "$SCRIPTS_DIR/10-firmware/build-uefi-apps.sh" --qemu-reset --check-only

log "5/5 TLA+ 模型穷举检验与代码静态一致性核验"
bash "$SCRIPTS_DIR/50-verify/verify-tla.sh"
log "ALL REPO VERIFICATION CHECKS PASSED"
