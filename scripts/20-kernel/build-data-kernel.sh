#!/usr/bin/env bash
# Build the seed-bound kernel separately from the recovery kernel.
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"
cd "$REPO_ROOT"
export Q8B_DL_DIR="${Q8B_DL_DIR:-$REPO_ROOT/dl}"
if [[ "$Q8B_DL_DIR" != /* ]]; then Q8B_DL_DIR="$REPO_ROOT/$Q8B_DL_DIR"; fi
seed="${Q8B_DATA_RAMDISK:-$Q8B_DL_DIR/q8b-data-seed/data.dbr}"
[ -s "$seed" ] || die "先用 make data-seed 准备 Data 种子"
out="$BUILD_DIR/data-boot/unixnu"
if [ "${Q8B_BUILD_ADRENO:-0}" = 1 ]; then
    out="$BUILD_DIR/adreno/unixnu"
    if [ "${Q8B_BOOT_BENCH:-0}" = 1 ]; then out="$BUILD_DIR/commissioning/unixnu"; fi
    export Q8B_ADRENO_FIRMWARE="$Q8B_DL_DIR/q8b-adreno"
    export Q8B_VIDEO_FIRMWARE="$Q8B_DL_DIR/q8b-video"
fi
source "$SCRIPTS_DIR/20-kernel/kernel-workspace.sh"
opts=(-D "$BOARD_DIR" --out "$out" --local-module "driver:RamBlock=$BUILD_DIR/data-boot/RamBlock")
"${unixnu[@]}" defconfig q8b_macos_defconfig "${opts[@]}"
"${unixnu[@]}" build kernel runtime "${opts[@]}" \
    --kernelcache "$IPSW_DIR/kernelcache.decompressed" --data-ramdisk "$seed" \
    --trust-cache "$BUILD_DIR/data-boot/runtime/original.trustcache"
python3 - "$UNIXNU_DIR" "$work" "$seed" <<'PY'
from pathlib import Path
import hashlib, json, sys
tree, work, seed = map(Path, sys.argv[1:])
sys.path.insert(0, str(tree / 'scripts'))
from unixnu.runtime import seed_uuid
volume = seed_uuid(tree, seed)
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
for path in [work / '.config', work / 'tree/build/xnu/owner-data-volume.h', work / 'kernel/kernel.macho']:
    if volume.encode() not in path.read_bytes():
        raise SystemExit(f"Data UUID mismatch in {path.name}")
print(f"Q8B kernel Data UUID {volume}")
PY
