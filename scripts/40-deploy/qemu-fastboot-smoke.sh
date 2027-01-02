#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PORT="${QCOM_MACOS_QEMU_FB_PORT:-15554}"
TIMEOUT_S=25

require_cmd qemu-system-aarch64 "brew install qemu"
require_cmd fastboot "install android-platform-tools"
require_cmd mformat "brew install mtools"
require_cmd mmd "brew install mtools"
require_cmd mcopy "brew install mtools"
require_cmd mdir "brew install mtools"
require_cmd python3

EDK2_CODE="$(detect_qemu_edk2)" || die "未找到 edk2-aarch64-code.fd"
QCOM_MACOS_START="$BUILD_DIR/firmware/QcomMacosStart.efi"
QCOM_MACOS_FASTBOOT="$BUILD_DIR/firmware/QcomMacosFastbootTest.efi"
DARWIN_BOOT="$BUILD_DIR/firmware/DarwinBoot.efi"
STAGE="$BUILD_DIR/stage/${1:-smp}"
KERNEL=""
[ -f "$QCOM_MACOS_START" ] || die "缺少 $QCOM_MACOS_START，请先运行 build-uefi"
[ -f "$QCOM_MACOS_FASTBOOT" ] || die "缺少 $QCOM_MACOS_FASTBOOT，请先运行 ./unixnu build fastboot-test-efi"

QEMU_DIR="$(mktemp -d "${TMPDIR:-$BUILD_DIR}/q8b-fastboot.XXXXXXXX")"
trap 'rm -rf "$QEMU_DIR"' EXIT

DISK_IMG="$QEMU_DIR/disk.img"
VARS_FD="$QEMU_DIR/vars.fd"
LOG_FILE="$QEMU_DIR/qemu.log"
TMP_ARGS="$QEMU_DIR/test-bootargs.txt"
TMP_PART="$QEMU_DIR/system-16k.bin"
if [[ "${1:-}" = adreno-metal* ]]; then
  [ -f "$DARWIN_BOOT" ] || die "缺少 DarwinBoot.efi，请先运行 build-darwinboot"
  verify_qemu_adreno_stage "$STAGE"
  cp "$STAGE/BOOT_ARGS.TXT" "$TMP_ARGS"
else
  printf '%s\n' "-v serial=3 window-auto=0 native-ufs-coherent=0 fb-e2e=ok" > "$TMP_ARGS"
fi
# Format only the ESP inside the sparse LUN. A 512-byte GPT has 32 entry
# sectors per copy, and all four partitions retain their physical byte offsets.
read -r ESP_OFFSET ESP_SECTORS < <(python3 -B - "$SCRIPTS_DIR/lib" "$DISK_IMG" "$VARS_FD" "$TMP_PART" <<'PY'
import os
from pathlib import Path
import sys

sys.path.insert(0, sys.argv[1])
from legacy_ufs import FULL
from ufs_layout import ALIGN, BLOCK

disk, variables, sample = map(Path, sys.argv[2:])
primary, backup = FULL.gpt(512)
with disk.open("xb") as stream:
    stream.truncate(ALIGN * BLOCK)
    if os.fstat(stream.fileno()).st_blocks * 512 >= ALIGN * BLOCK:
        raise SystemExit("QEMU Fastboot requires sparse files")
    stream.truncate(FULL.total * BLOCK)
    stream.write(primary)
    stream.seek(-len(backup), os.SEEK_END)
    stream.write(backup)
with variables.open("xb") as stream:
    stream.truncate(64 << 20)
sample.write_bytes((b"Q8B-GPT-DYNAMIC-OK-2026!" * 700)[:16384])
print(ALIGN * BLOCK, FULL.efi_blocks * BLOCK // 512)
PY
)
ESP_IMG="$DISK_IMG@@$ESP_OFFSET"
MTOOLS_SKIP_CHECK=1 mformat -F -T "$ESP_SECTORS" -i "$ESP_IMG" -v Q8BFB ::
MTOOLS_SKIP_CHECK=1 mmd -i "$ESP_IMG" ::/EFI ::/EFI/BOOT ::/EFI/Q8B
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QCOM_MACOS_START" ::/EFI/BOOT/BOOTAA64.EFI
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QCOM_MACOS_FASTBOOT" ::/EFI/Q8B/Q8BFastboot.efi
if [ -f "$STAGE/kernel.macho" ] && [ -f "$DARWIN_BOOT" ]; then
  KERNEL="$STAGE/kernel.macho"
  MTOOLS_SKIP_CHECK=1 mmd -i "$ESP_IMG" ::/EFI/UniXNU ::/EFI/UniXNU/Drivers
  MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$DARWIN_BOOT" ::/EFI/UniXNU/Drivers/
  copy_qemu_sidecars "$STAGE" "$ESP_IMG" tcp
else
  log "未暂存 XNU 和 DarwinBoot，跳过 TCP 内核交接"
fi
printf '1' > "$QEMU_DIR/ENTER_FASTBOOT.FLAG"
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/ENTER_FASTBOOT.FLAG" ::/EFI/Q8B/ENTER_FASTBOOT.FLAG
printf '3' > "$QEMU_DIR/BOOT_FAIL.CNT"
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/BOOT_FAIL.CNT" ::/EFI/Q8B/BOOT_FAIL.CNT

log "启动 QEMU AAVMF + virtio-net-pci Fastboot TCP 端到端测试 (port=$PORT)"
python3 -B -u - "$EDK2_CODE" "$VARS_FD" "$DISK_IMG" "$LOG_FILE" "$PORT" "$TMP_ARGS" "$TMP_PART" "$TIMEOUT_S" "$KERNEL" "$SCRIPTS_DIR/lib" <<'PY'
import struct, subprocess, sys, time
from pathlib import Path

sys.path.insert(0, sys.argv[10])
from legacy_ufs import FULL
from ufs_layout import ALIGN, BLOCK

edk2, vars_fd, disk, log_path, port, tmp_args, tmp_part, timeout_s = (
    sys.argv[1], sys.argv[2], sys.argv[3], Path(sys.argv[4]),
    sys.argv[5], sys.argv[6], sys.argv[7], float(sys.argv[8])
)
kernel = sys.argv[9]
primary, backup = FULL.gpt(512)
sample = Path(tmp_part).read_bytes()
# Nonzero witnesses catch an erase even if a failed request writes before
# reporting its error. Include the system guard and both protected tails.
markers = {
    FULL.store_first - 1: b"G" * BLOCK,
    FULL.store_first: b"D" * len(sample),
    FULL.log_first - 1: b"d" * BLOCK,
    FULL.log_first: b"L" * len(sample),
    FULL.total - ALIGN - 1: b"l" * BLOCK,
}

def check_gpt(stream):
    stream.seek(0)
    if stream.read(len(primary)) != primary:
        raise SystemExit("[qemu-fastboot] FAIL: primary GPT mismatch")
    stream.seek(FULL.total * BLOCK - len(backup))
    if stream.read(len(backup) + 1) != backup:
        raise SystemExit("[qemu-fastboot] FAIL: backup GPT or disk size mismatch")

with open(disk, "r+b") as stream:
    check_gpt(stream)
    stream.seek(ALIGN * BLOCK)
    bpb = stream.read(512)
    if (struct.unpack_from("<H", bpb, 11)[0] != 512 or
            struct.unpack_from("<I", bpb, 32)[0] * 512 != FULL.efi_blocks * BLOCK):
        raise SystemExit("[qemu-fastboot] FAIL: ESP FAT geometry mismatch")
    for lba, value in markers.items():
        stream.seek(lba * BLOCK)
        stream.write(value)

cmd = [
    "qemu-system-aarch64",
    "-M", "virt",
    "-cpu", "max,pauth-impdef=on",
    "-m", "8192" if kernel else "1024",
    "-nographic",
    "-monitor", "none",
    "-drive", f"if=pflash,format=raw,readonly=on,file={edk2}",
    "-drive", f"if=pflash,format=raw,file={vars_fd}",
    "-drive", f"if=virtio,format=raw,file={disk}",
    "-netdev", f"user,id=n0,hostfwd=tcp:127.0.0.1:{port}-:5554",
    "-device", "virtio-net-pci,netdev=n0,romfile=",
]

def run_fb(*args, expect_ok=True):
    full = ["fastboot", "-s", f"tcp:127.0.0.1:{port}", *args]
    res = subprocess.run(full, capture_output=True, text=True, timeout=180 if args[0] == "boot" else 15)
    combined = (res.stdout or "") + "\n" + (res.stderr or "")
    print(f"[fastboot] {' '.join(args)} -> rc={res.returncode}")
    print(combined.strip())
    if expect_ok and res.returncode != 0:
        raise SystemExit(f"[qemu-fastboot] FAIL: expected rc=0 for {args}")
    if not expect_ok and res.returncode == 0:
        raise SystemExit(f"[qemu-fastboot] FAIL: expected non-zero rc for {args}")
    return combined

t0 = time.time()
with log_path.open("wb") as lf:
    proc = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT)
    try:
        while time.time() - t0 < timeout_s:
            if proc.poll() is not None:
                break
            txt = log_path.read_text(errors="replace")
            if "TCP4 Fastboot listening on" in txt:
                break
            time.sleep(0.3)
        txt = log_path.read_text(errors="replace")
        if "TCP4 Fastboot listening on" not in txt:
            print(txt[-2500:], file=sys.stderr)
            raise SystemExit("[qemu-fastboot] FAIL: Q8BFastboot did not start listening")
        print(f"[qemu-fastboot] listening after {time.time() - t0:.1f}s")
        time.sleep(0.3)

        out_all = run_fb("getvar", "all", expect_ok=True)
        sizes = {p["label"]: p["sectors"] * BLOCK for p in FULL.partitions()}
        sizes["userdata"] = sizes["macos-system"]
        for needle in (
            "product: Q8B-SC8280XP",
            "serialno: Q8B-MACOS-01",
            "max-download-size: 0x24000000",
            "partition-type:macos-data: apfs",
            *(f"partition-size:{name}: {size:#x}" for name, size in sizes.items()),
        ):
            if not any(line.rstrip().endswith(needle) for line in out_all.splitlines()):
                raise SystemExit(f"[qemu-fastboot] FAIL: missing '{needle}' in getvar all")

        out_oem = run_fb("oem", "status", expect_ok=True)
        if "esp=ok" not in out_oem.split() or "gpt_parts=4" not in out_oem.split():
            raise SystemExit("[qemu-fastboot] FAIL: expected esp=ok and gpt_parts=4 in oem status")
        if "boot_fail_cnt=3" not in out_oem:
            raise SystemExit("[qemu-fastboot] FAIL: rescue lost the pending counter")
        run_fb("oem", "clear-bootfail", expect_ok=True)
        if "boot_fail_cnt=0" not in run_fb("oem", "status", expect_ok=True):
            raise SystemExit("[qemu-fastboot] FAIL: explicit clear did not reset the counter")

        run_fb("flash", "bootargs", tmp_args, expect_ok=True)
        run_fb("flash", "macos-system", tmp_part)
        for name in ("macos-data", "q8b-log"):
            for request in (("flash", name, tmp_part), ("erase", name)):
                response = run_fb(*request, expect_ok=False)
                if "protected partition" not in response:
                    raise SystemExit(f"[qemu-fastboot] FAIL: missing firmware denial for {request[:2]}")
        out_missing = run_fb("flash", "nonexistent_part", tmp_args, expect_ok=False)
        if "unknown partition" not in out_missing or "TLA+" in out_missing:
            raise SystemExit("[qemu-fastboot] FAIL: nonexistent_part should report 'unknown partition' without runtime TLA+ gate text")
        invalid = run_fb("boot", tmp_part, expect_ok=False)
        if "expected arm64 Mach-O" not in invalid:
            raise SystemExit("[qemu-fastboot] FAIL: invalid boot payload accepted or unexpected error")
        if kernel:
            response = run_fb("boot", kernel)
            if "Booting XNU from RAM" not in response:
                raise SystemExit("[qemu-fastboot] FAIL: missing XNU preparation response")
            deadline = time.monotonic() + timeout_s
            while time.monotonic() < deadline and proc.poll() is None:
                txt = log_path.read_text(errors="replace")
                if "DARWINBOOT: hand-off to the kernel" in txt:
                    print("[qemu-fastboot] PASS: TCP boot handed the downloaded XNU to DarwinBoot")
                    break
                time.sleep(0.25)
            else:
                raise SystemExit(f"[qemu-fastboot] FAIL: no DarwinBoot handoff\n{txt[-1500:]}")
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()

with open(disk, "rb") as stream:
    check_gpt(stream)
    stream.seek(FULL.system_first * BLOCK)
    if stream.read(len(sample)) != sample:
        raise SystemExit("[qemu-fastboot] FAIL: macos-system readback mismatch")
    for lba, value in markers.items():
        stream.seek(lba * BLOCK)
        if stream.read(len(value)) != value:
            raise SystemExit(f"[qemu-fastboot] FAIL: protected data changed at 4K LBA {lba}")
PY

MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" ::/EFI/Q8B/BOOT_ARGS.TXT "$QEMU_DIR/BOOT_ARGS.after"
cmp "$TMP_ARGS" "$QEMU_DIR/BOOT_ARGS.after" || die "读回的 BOOT_ARGS.TXT 与写入内容不一致！"

files="$(MTOOLS_SKIP_CHECK=1 mdir -a -b -i "$ESP_IMG" ::/EFI/Q8B/)"
if grep -Eqi '/(ENTER_FASTBOOT\.FLAG|BOOT_FAIL\.CNT)$' <<<"$files"; then
  die "ESP 留有已消费的 Fastboot 请求或已清除的启动计数"
fi
log "PASS: TCP4 Fastboot GPT v3, bootargs and macos-system readback, APFS Data and log protection"
