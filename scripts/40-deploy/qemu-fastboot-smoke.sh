#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PORT="${Q8B_QEMU_FB_PORT:-15554}"
TIMEOUT_S=25

require_cmd qemu-system-aarch64 "brew install qemu"
require_cmd fastboot "install android-platform-tools"
require_cmd mformat "brew install mtools"
require_cmd mmd "brew install mtools"
require_cmd mcopy "brew install mtools"
require_cmd mdir "brew install mtools"
require_cmd python3

EDK2_CODE="$(detect_qemu_edk2)" || die "未找到 edk2-aarch64-code.fd"
Q8B_START="$BUILD_DIR/firmware/Q8BStart.efi"
Q8B_FASTBOOT="$BUILD_DIR/firmware/Q8BFastboot.efi"
DARWIN_BOOT="$BUILD_DIR/firmware/DarwinBoot.efi"
STAGE="$BUILD_DIR/stage/${1:-smp}"
KERNEL=""
[ -f "$Q8B_START" ] || die "缺少 $Q8B_START，请先运行 build-uefi"
[ -f "$Q8B_FASTBOOT" ] || die "缺少 $Q8B_FASTBOOT，请先运行 build-uefi"

QEMU_DIR="$BUILD_DIR/qemu-fastboot"
rm -rf "$QEMU_DIR"
mkdir -p "$QEMU_DIR"

ESP_IMG="$QEMU_DIR/esp.img"
DISK_IMG="$QEMU_DIR/disk.img"
VARS_FD="$QEMU_DIR/vars.fd"
LOG_FILE="$QEMU_DIR/qemu.log"
TMP_ARGS="$QEMU_DIR/test-bootargs.txt"
TMP_PART="$QEMU_DIR/testpart-16k.bin"
if [[ "${1:-}" = m5-init* ]]; then
  [ -f "$DARWIN_BOOT" ] || die "缺少 DarwinBoot.efi，请先运行 build-darwinboot"
  verify_qemu_m5_stage "$STAGE"
  cp "$STAGE/BOOT_ARGS.TXT" "$TMP_ARGS"
else
  printf '%s\n' "-v serial=3 window-auto=0 native-ufs-coherent=0 fb-e2e=ok" > "$TMP_ARGS"
fi
python3 - "$TMP_PART" <<'PY'
import sys
from pathlib import Path
pattern = (b"Q8B-GPT-DYNAMIC-OK-2026!" * 700)[:16384]
Path(sys.argv[1]).write_bytes(pattern)
PY

dd if=/dev/zero of="$ESP_IMG" bs=1048576 count=64 status=none
MTOOLS_SKIP_CHECK=1 mformat -F -i "$ESP_IMG" -v Q8BFB ::
MTOOLS_SKIP_CHECK=1 mmd -i "$ESP_IMG" ::/EFI ::/EFI/BOOT ::/EFI/Q8B
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$Q8B_START" ::/EFI/BOOT/BOOTAA64.EFI
MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$Q8B_FASTBOOT" ::/EFI/Q8B/Q8BFastboot.efi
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

python3 - "$ESP_IMG" "$DISK_IMG" "$VARS_FD" <<'PY'
import struct, uuid, zlib, sys
from pathlib import Path

esp = Path(sys.argv[1]).read_bytes()
esp_secs = len(esp) // 512
esp_first = 2048
esp_last = esp_first + esp_secs - 1
test_secs = 4096  # 2 MiB raw partition
test_first = esp_last + 1
test_last = test_first + test_secs - 1
total_secs = test_last + 2048

buf = bytearray(total_secs * 512)
buf[446 + 4] = 0xEE
struct.pack_into("<I", buf, 446 + 8, 1)
struct.pack_into("<I", buf, 446 + 12, min(total_secs - 1, 0xFFFFFFFF))
buf[510:512] = b"\x55\xAA"

entries = bytearray(128 * 128)
def put_entry(idx, type_guid, uniq_guid, first, last, name):
    off = idx * 128
    entries[off:off + 16] = uuid.UUID(type_guid).bytes_le
    entries[off + 16:off + 32] = uuid.UUID(uniq_guid).bytes_le
    struct.pack_into("<QQQ", entries, off + 32, first, last, 0)
    u16 = name.encode("utf-16le")
    entries[off + 56:off + 56 + len(u16)] = u16

put_entry(0, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "B8A21CC3-FF53-4AF4-ADB3-672415B8DBDA", esp_first, esp_last, "efi")
put_entry(1, "0FC63DAF-8483-4772-8E79-3D69D8477DE4", "77777777-2222-3333-4444-555555555555", test_first, test_last, "testpart")

entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
dg = uuid.UUID("11223344-5566-7788-99AA-BBCCDDEEFF00").bytes_le

def make_hdr(cur_lba, bak_lba, entry_lba):
    h = bytearray(92)
    h[0:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", h, 24, cur_lba, bak_lba, 2048, total_secs - 34)
    h[56:72] = dg
    struct.pack_into("<QIII", h, 72, entry_lba, 128, 128, entries_crc)
    struct.pack_into("<I", h, 16, zlib.crc32(h) & 0xFFFFFFFF)
    return h

buf[512:512 + 92] = make_hdr(1, total_secs - 1, 2)
buf[2 * 512:2 * 512 + len(entries)] = entries
buf[esp_first * 512:esp_first * 512 + len(esp)] = esp
bak = total_secs - 33
buf[bak * 512:bak * 512 + len(entries)] = entries
buf[(total_secs - 1) * 512:(total_secs - 1) * 512 + 92] = make_hdr(total_secs - 1, 1, bak)
Path(sys.argv[2]).write_bytes(buf)
Path(sys.argv[3]).write_bytes(bytes(64 * 1024 * 1024))
PY

log "启动 QEMU AAVMF + virtio-net-pci Fastboot TCP 端到端测试 (port=$PORT)"
python3 -u - "$EDK2_CODE" "$VARS_FD" "$DISK_IMG" "$LOG_FILE" "$PORT" "$TMP_ARGS" "$TMP_PART" "$TIMEOUT_S" "$KERNEL" <<'PY'
import subprocess, sys, time
from pathlib import Path

edk2, vars_fd, disk, log_path, port, tmp_args, tmp_part, timeout_s = (
    sys.argv[1], sys.argv[2], sys.argv[3], Path(sys.argv[4]),
    sys.argv[5], sys.argv[6], sys.argv[7], float(sys.argv[8])
)
kernel = sys.argv[9]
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
        for needle in (
            "product: Q8B-SC8280XP",
            "serialno: Q8B-MACOS-01",
            "max-download-size: 0x24000000",
            "partition-size:efi: 0x4000000",
            "partition-size:testpart: 0x200000",
        ):
            if needle not in out_all:
                raise SystemExit(f"[qemu-fastboot] FAIL: missing '{needle}' in getvar all")

        out_oem = run_fb("oem", "status", expect_ok=True)
        if "esp=ok" not in out_oem or "gpt_parts=2" not in out_oem:
            raise SystemExit("[qemu-fastboot] FAIL: expected esp=ok and gpt_parts=2 in oem status")
        if "boot_fail_cnt=3" not in out_oem:
            raise SystemExit("[qemu-fastboot] FAIL: rescue lost the pending counter")
        run_fb("oem", "clear-bootfail", expect_ok=True)
        if "boot_fail_cnt=0" not in run_fb("oem", "status", expect_ok=True):
            raise SystemExit("[qemu-fastboot] FAIL: explicit clear did not reset the counter")

        run_fb("flash", "bootargs", tmp_args, expect_ok=True)
        run_fb("flash", "testpart", tmp_part, expect_ok=True)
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
PY

dd if="$DISK_IMG" of="$QEMU_DIR/esp-after.img" bs=512 skip=2048 count=$((64 * 2048)) status=none
MTOOLS_SKIP_CHECK=1 mcopy -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/BOOT_ARGS.TXT "$QEMU_DIR/BOOT_ARGS.after"
cmp "$TMP_ARGS" "$QEMU_DIR/BOOT_ARGS.after" || die "读回的 BOOT_ARGS.TXT 与写入内容不一致！"

dd if="$DISK_IMG" of="$QEMU_DIR/testpart-after.bin" bs=512 skip=$((2048 + 64 * 2048)) count=32 status=none
cmp "$TMP_PART" "$QEMU_DIR/testpart-after.bin" || die "读回的 testpart 原始块数据与写入内容不一致！"

if MTOOLS_SKIP_CHECK=1 mdir -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/ | grep -qi "ENTER_FA"; then
  die "ENTER_FASTBOOT.FLAG 未被消费！"
fi
log "PASS: Q8BStart -> Q8BFastboot TCP4 dynamic GPT E2E verified (efi + testpart discovered, bootargs & testpart byte-exact, nonexistent_part rejected)"
