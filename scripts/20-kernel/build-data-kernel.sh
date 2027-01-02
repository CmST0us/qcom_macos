#!/usr/bin/env bash
# Native installations discover the APFS volume on UFS. RAM trials use a separate provider.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
cd "$REPO_ROOT"
export QCOM_MACOS_DL_DIR="${QCOM_MACOS_DL_DIR:-$REPO_ROOT/dl}"
if [[ "$QCOM_MACOS_DL_DIR" != /* ]]; then QCOM_MACOS_DL_DIR="$REPO_ROOT/$QCOM_MACOS_DL_DIR"; fi
seed=""
steps=(kernel)
extra=()
if [ "${QCOM_MACOS_NATIVE_APFS:-0}" = 1 ]; then
    [ -z "${QCOM_MACOS_DATA_RAMDISK:-}" ] || die "原生 APFS 与 RAM Data 参数冲突"
    provider="$BOARD_DIR/package/BootPayload"
    export CPATH="$provider"
else
    provider="$BUILD_DIR/data-boot/RamBlock"
    seed="${QCOM_MACOS_DATA_RAMDISK:-$QCOM_MACOS_DL_DIR/q8b-data-seed/data.dbr}"
    [ -s "$seed" ] || die "先用 make data-seed 准备试验卷"
    steps+=(runtime)
    extra=(--data-ramdisk "$seed" --trust-cache "$BUILD_DIR/data-boot/runtime/original.trustcache")
fi
out="$BUILD_DIR/data-boot/unixnu"
if [ "${QCOM_MACOS_RECOVERY_BUILD:-0}" = 1 ]; then
    [[ -n "$seed" && "${QCOM_MACOS_BUILD_ADRENO:-0}" = 0 && "${QCOM_MACOS_BOOT_BENCH:-0}" = 0 ]] ||
        die "Recovery 只使用独立 RAM Data 内核"
    out="$BUILD_DIR/recovery/unixnu"
    export CPATH="$BOARD_DIR/package/Recovery"
elif [ "${QCOM_MACOS_BUILD_ADRENO:-0}" = 1 ]; then
    out="$BUILD_DIR/adreno/unixnu"
    if [ "${QCOM_MACOS_BOOT_BENCH:-0}" = 1 ]; then out="$BUILD_DIR/commissioning/unixnu"; fi
    export RADXA_Q8B_ADRENO_FIRMWARE="$QCOM_MACOS_DL_DIR/q8b-adreno"
    export RADXA_Q8B_VIDEO_FIRMWARE="$QCOM_MACOS_DL_DIR/q8b-video"
fi
source "$SCRIPTS_DIR/20-kernel/kernel-workspace.sh"
opts=(-D "$BOARD_DIR" --out "$out" --local-module "driver:RamBlock=$provider")
"${unixnu[@]}" defconfig RadxaQ8B_macos_defconfig "${opts[@]}"
"${unixnu[@]}" build "${steps[@]}" "${opts[@]}" \
    --kernelcache "$IPSW_DIR/kernelcache.decompressed" ${extra[@]+"${extra[@]}"}
python3 - "$UNIXNU_DIR" "$work" "$seed" <<'PY'
from pathlib import Path
import hashlib, json, os, sys
tree, work = map(Path, sys.argv[1:3])
directory = work / 'kernel'
mapping = json.loads((directory / 'kernel.map.json').read_text())
report = json.loads((directory / 'kernel.json').read_text())
if mapping['conflicts'] or mapping['stats']['conflicts'] or mapping['matcher_signature'] != report['matcher_signature']:
    raise SystemExit("Prelink map conflicts or inconsistent matcher")
if report['missing'] or report['stubbed'] or not report['mapping_complete'] or not report['candidate_written']:
    raise SystemExit("Prelink closure incomplete or stubbed")
with (directory / 'kernel.macho').open('rb') as kernel:
    if report['candidate_sha256'] != hashlib.file_digest(kernel, 'sha256').hexdigest():
        raise SystemExit("Prelink report does not match kernel.macho")
print("Prelink complete, no conflicts, unresolved closure references or stubs")
if not sys.argv[3]:
    kernel = (directory / "kernel.macho").read_bytes()
    if b"Q8B native APFS Data" not in kernel or b"Q8BINIT2" in kernel or b"SHNGDATA" in kernel:
        raise SystemExit("Expected the native APFS kernel without a Data overlay")
    if b"Q8B NVMe layout v3" not in kernel or b"[q8b-nvme-pcie]" not in kernel:
        raise SystemExit("Missing the Q8B NVMe root transport")
    print("Q8B Data: native APFS on UFS or NVMe")
    sys.exit(0)
sys.path.insert(0, str(tree / 'scripts'))
from unixnu.runtime import seed_uuid
volume = seed_uuid(tree, Path(sys.argv[3]))
for path in [work / '.config', work / 'tree/build/xnu/owner-data-volume.h', work / 'kernel/kernel.macho']:
    if volume.encode() not in path.read_bytes():
        raise SystemExit(f"Data UUID mismatch in {path.name}")
print(f"Q8B kernel Data UUID {volume}")
if os.environ.get("QCOM_MACOS_RECOVERY_BUILD") == "1":
    image = (directory / "kernel.macho").read_bytes()
    for marker in (b"q8b-recovery", b"Q8BRecoveryInitialize", b"Q8BRecoveryComplete",
                   b"writable RAM Data online", b"[q8b-nvme-pcie]"):
        if marker not in image:
            raise SystemExit(f"Recovery kernel lacks {marker!r}")
PY
