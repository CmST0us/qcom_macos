#!/usr/bin/env bash
set -euo pipefail
source "$(cd "$(dirname "$0")/../lib" && pwd)/common.sh"

PROFILE="smp"
BOOT_MODE="auto"
ESP_INPUT=""
DPU_MODE=""
VIDEO=0
USB_HOST=0
TIMEOUT_S=20
while [ "$#" -gt 0 ]; do
  case "$1" in
    --profile) PROFILE="$2"; shift 2 ;;
    --boot-mode) BOOT_MODE="$2"; shift 2 ;;
    --esp-image) ESP_INPUT="$2"; shift 2 ;;
    --dpu)
      [[ -z "$DPU_MODE" && "$2" = [023] ]] || die "独立包仅允许指定一次 --dpu 0、2 或 3"
      DPU_MODE="$2"; shift 2 ;;
    --usb-host) USB_HOST=1; shift ;;
    --video) VIDEO=1; shift ;;
    --timeout) TIMEOUT_S="$2"; shift 2 ;;
    *) die "未知参数: $1" ;;
  esac
done

DPU_MODE="${DPU_MODE:-0}"
STAGE_NAME="$PROFILE"
if [[ ( "$PROFILE" = adreno-metal || "$PROFILE" = cpu-metal ) && "$USB_HOST" = 1 ]]; then STAGE_NAME="$STAGE_NAME-host"; fi
if [[ "$DPU_MODE" != 0 || "$VIDEO" = 1 ]]; then
  [ "$PROFILE" = adreno-metal ] || die "DPU 和 VPU 需要 adreno-metal 常驻配置"
  if [[ "$BOOT_MODE" = auto && -z "$ESP_INPUT" ]]; then die "原生图形常驻测试需要 --esp-image"; fi
  if [ "$DPU_MODE" != 0 ]; then STAGE_NAME="$STAGE_NAME-dpu$DPU_MODE"; fi
  if [ "$VIDEO" = 1 ]; then STAGE_NAME="$STAGE_NAME-vpu"; fi
fi

require_cmd qemu-system-aarch64 "brew install qemu"
require_cmd mcopy "brew install mtools"
require_cmd mdir "brew install mtools"
require_cmd python3

EDK2_CODE="$(detect_qemu_edk2)" || die "未找到 edk2-aarch64-code.fd"
case "$PROFILE" in
  single|smp|data-init|data-resume|cpu-metal|adreno-metal) ;;
  *) die "未知 QEMU profile $PROFILE" ;;
esac
QEMU_DIR="$BUILD_DIR/qemu/$STAGE_NAME"
ONESHOT_MODE=0
case "$BOOT_MODE" in
  usb-boot|usb-bad-crc) QEMU_DIR="$BUILD_DIR/qemu/$STAGE_NAME-$BOOT_MODE" ;;
  oneshot|oneshot-bad-crc|oneshot-truncated|oneshot-bad-base) ONESHOT_MODE=1; QEMU_DIR="$BUILD_DIR/qemu/$PROFILE-$BOOT_MODE" ;;
esac
if [ "$PROFILE" = adreno-metal ]; then
  case "$BOOT_MODE" in
    auto|usb-boot|usb-bad-crc) ;;
    *) die "adreno-metal 需要常驻引导或 USB 救援测试" ;;
  esac
fi
if [ "$ONESHOT_MODE" = 1 ]; then
  umask 077
  # Disposable Data can be present even in rejected or consumed FAT requests.
  trap 'rm -f "$QEMU_DIR/BOOT_XNU.FLAG" "$QEMU_DIR/esp.img" "$QEMU_DIR/esp-after.img" "$QEMU_DIR/disk.img"' EXIT
fi
rm -rf "$QEMU_DIR"
mkdir -p "$QEMU_DIR"

ESP_IMG="$QEMU_DIR/esp.img"
DISK_IMG="$QEMU_DIR/disk.img"
VARS_FD="$QEMU_DIR/vars.fd"
LOG_FILE="$QEMU_DIR/qemu.log"
PREBOOT_LOG="$QEMU_DIR/XNU_PREBOOT.LOG"

if [ -n "$ESP_INPUT" ]; then
  [ -f "$ESP_INPUT" ] || die "缺少指定的 esp.img: $ESP_INPUT"
  log "复用独立发布镜像进行 QEMU 验证: $ESP_INPUT"
  cp "$ESP_INPUT" "$ESP_IMG"
  ESP_BYTES=$(wc -c < "$ESP_IMG" | tr -d ' ')
  ESP_MIB=$((ESP_BYTES / 1048576))
  if [ "$PROFILE" = adreno-metal ]; then
    "${QCOM_MACOS_PYTHON:-python3}" -B - "$SCRIPTS_DIR/lib" "$ESP_INPUT" "$ESP_IMG" "$DPU_MODE" "$USB_HOST" "$VIDEO" <<'PY'
import json
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from mk_edl_bundle import validate_adreno_esp
from mk_esp_image import sha256_file

meta = json.loads(Path(sys.argv[2]).with_suffix(".json").read_text())
image = Path(sys.argv[3])
dpu = int(sys.argv[4])
video = sys.argv[6] == "1"
host = meta.get("native_graphics", {}).get("usb_host")
if ("cpu_graphics" in meta or type(host) is not bool or type(meta.get("usb_fastboot")) is not bool
        or host != (sys.argv[5] == "1")
        or meta.get("boot_mode") != "auto" or meta.get("flag_file") != "AUTO_BOOT.FLAG"
        or meta.get("fat_bps") != 512 or meta.get("sha256") != sha256_file(image)):
    raise SystemExit("M5 QEMU input does not match the resident ESP metadata")
validate_adreno_esp(image, meta, usb_host=host, dpu_mode=dpu, video=video)
PY
  fi
else
  require_cmd mformat "brew install mtools"
  require_cmd mmd "brew install mtools"
  QCOM_MACOS_START="$BUILD_DIR/firmware/QcomMacosStart.efi"
  DARWIN_BOOT="$BUILD_DIR/firmware/DarwinBoot.efi"
  STAGE_DIR="$BUILD_DIR/stage/$STAGE_NAME"
  if [ "$ONESHOT_MODE" = 1 ]; then STAGE_DIR="$BUILD_DIR/data-boot/$PROFILE"; fi
  [ -f "$QCOM_MACOS_START" ] || die "缺少 $QCOM_MACOS_START，请先运行 build-uefi"
  [ -f "$DARWIN_BOOT" ] || die "缺少 $DARWIN_BOOT，请先运行 build-darwinboot"
  [ -f "$STAGE_DIR/kernel.macho" ] || die "缺少 $STAGE_DIR/kernel.macho，请先运行 stage --profile $PROFILE"
  if [ "$PROFILE" = adreno-metal ]; then verify_qemu_adreno_stage "$STAGE_DIR"; fi

  FLAG_NAME="BOOT_XNU.FLAG"
  if [ "$ONESHOT_MODE" = 1 ]; then
    CONTENT_MIB=$(python3 - "$BUILD_DIR" "$QEMU_DIR" "$PROFILE" "$BOOT_MODE" <<'PY'
import hashlib, json, shutil, sys
from pathlib import Path

build, dest = map(Path, sys.argv[1:3])
profile, mode = sys.argv[3:]
src = build / "data-boot/trial"
info = json.loads((src / "trial.json").read_text())
payload = bytearray((src / "BOOT_XNU.FLAG").read_bytes())
if info["profile"] != profile or hashlib.sha256(payload).hexdigest() != info["sha256"]:
    raise SystemExit("Repack the requested M3b profile")
if info.get("base_sha256"):
    if payload[:4] not in (b"QFD2", b"QFD3") or payload[:4].decode() != info.get("delta_format", "QFD2"):
        raise SystemExit("Delta payload and trial baseline metadata disagree")
    (dest / "delta-format").write_bytes(payload[:4])
elif payload[:4] != b"QFB2":
    raise SystemExit("Expected a complete QFB2 payload without a baseline")
files = [build / "data-boot/runtime/original.trustcache", build / "data-boot" / profile / "kernel.macho.vroot"]
if info.get("base_sha256"):
    base = dest / "kernel.macho"
    shutil.copyfile(build / "cpu-metal/firmware-base.macho", base)
    if base.stat().st_size != 142950400 or hashlib.sha256(base.read_bytes()).hexdigest() != info["base_sha256"]:
        raise SystemExit("Delta baseline size or SHA256 mismatch")
    if mode == "oneshot-bad-base":
        # Change a reserved Mach-O header byte only in the private QEMU copy.
        with base.open("r+b") as f:
            f.seek(28)
            changed = f.read(1)[0] ^ 1
            f.seek(28)
            f.write(bytes([changed]))
    files.append(base)
elif mode == "oneshot-bad-base":
    raise SystemExit("oneshot-bad-base requires a delta trial")
if mode == "oneshot-bad-crc":
    payload[12] ^= 1
if mode == "oneshot-truncated":
    payload = payload[:1]
(dest / "BOOT_XNU.FLAG").write_bytes(payload)
content = len(payload) + sum(path.stat().st_size for path in files)
print((content + 1024**2 - 1) // 1024**2)
PY
    )
  else
    CONTENT_MIB=$(du -sm "$STAGE_DIR" | awk '{print $1}')
  fi
  ESP_MIB=$((CONTENT_MIB + 64))
  if [ "$ESP_MIB" -lt 224 ]; then ESP_MIB=224; fi
  dd if=/dev/zero of="$ESP_IMG" bs=1048576 count="$ESP_MIB" status=none
  MTOOLS_SKIP_CHECK=1 mformat -F -i "$ESP_IMG" -v Q8BQEMU ::
  MTOOLS_SKIP_CHECK=1 mmd -i "$ESP_IMG" ::/EFI ::/EFI/BOOT ::/EFI/UniXNU ::/EFI/UniXNU/Drivers ::/EFI/Q8B
  MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QCOM_MACOS_START" ::/EFI/BOOT/BOOTAA64.EFI
  MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$DARWIN_BOOT" ::/EFI/UniXNU/Drivers/DarwinBoot.efi
  if [ "$ONESHOT_MODE" = 1 ]; then
    MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$BUILD_DIR/data-boot/runtime/original.trustcache" ::/EFI/Q8B/kernel.macho.trustcache
    MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$STAGE_DIR/kernel.macho.vroot" ::/EFI/Q8B/
    if [ -f "$QEMU_DIR/kernel.macho" ]; then
      MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/kernel.macho" ::/EFI/Q8B/
    fi
  else
    copy_qemu_sidecars "$STAGE_DIR" "$ESP_IMG" "$BOOT_MODE"
  fi
  if [ "$BOOT_MODE" = usb-boot ]; then
    # Exercise the Linux publisher against test files. The simulated ESP has
    # no resident kernel, so a successful DarwinBoot handoff requires RAM I/O.
    [ "$(uname -s)" = Linux ] || die "请在 Linux 或 QCOM_MACOS_BACKEND=docker 下运行 qemu-usb-boot"
    FB="$FIRMWARE_DIR/fastboot"
    LZ4="$THIRD_PARTY_DIR/lz4/lib"
    cc -O2 -Wall -Wextra -Werror -DQCOM_MACOS_BOOT_FIXTURE -I"$LZ4" \
      "$FB/test_usb_boot.c" "$FB/usb/boot.c" "$FB/boot_image.c" "$LZ4/lz4.c" \
      -lz -o "$QEMU_DIR/test_usb_boot"
    (cd "$QEMU_DIR" && ./test_usb_boot "$STAGE_DIR/kernel.macho")
    MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/esp/EFI/Q8B/FBBOOT.LZ4" ::/EFI/Q8B/
    FLAG_NAME="AUTO_BOOT.FLAG"
  elif [ "$ONESHOT_MODE" = 0 ]; then
    MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$STAGE_DIR/kernel.macho" ::/EFI/Q8B/
    if [ "$BOOT_MODE" = "auto" ] || [ "$BOOT_MODE" = usb-bad-crc ]; then
      FLAG_NAME="AUTO_BOOT.FLAG"
    fi
  fi
  if [ "$ONESHOT_MODE" = 0 ]; then printf '1' > "$QEMU_DIR/$FLAG_NAME"; fi
  MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/$FLAG_NAME" "::/EFI/Q8B/$FLAG_NAME"
fi

if [ "$BOOT_MODE" = usb-bad-crc ]; then
  # Reuse the Linux-generated request but spoil its CRC. Only the installed
  # kernel is allowed to reach DarwinBoot on this pass.
  python3 - "$BUILD_DIR/qemu/$STAGE_NAME-usb-boot/esp/EFI/Q8B/FBBOOT.LZ4" "$QEMU_DIR/FBBOOT.LZ4" <<'PY'
from pathlib import Path
import sys

payload = bytearray(Path(sys.argv[1]).read_bytes())
if payload[:4] != b"QFB1":
    raise SystemExit("Missing QFB1 test payload")
payload[12] ^= 1
Path(sys.argv[2]).write_bytes(payload)
PY
  MTOOLS_SKIP_CHECK=1 mcopy -i "$ESP_IMG" "$QEMU_DIR/FBBOOT.LZ4" ::/EFI/Q8B/
fi

# The universal loader binds the ESP to its parent and verifies both GPTs.
if [[ "$PROFILE" = adreno-metal && -n "$ESP_INPUT" ]]; then
  python3 -B - "$ESP_IMG" "$DISK_IMG" "$VARS_FD" "$SCRIPTS_DIR/50-verify/verify-qemu-boot-health.py" <<'PY'
from pathlib import Path
import runpy
import sys

health = runpy.run_path(sys.argv[4])
source = Path(sys.argv[1])
with source.open("rb") as esp, Path(sys.argv[2]).open("x+b") as disk:
    size = source.stat().st_size
    health["write_gpt"](disk, size)
    health["restore_esp"](disk, esp, size)
with Path(sys.argv[3]).open("xb") as nvram:
    nvram.truncate(64 << 20)
PY
else
  # Legacy and RAM trials need only a single 512B-sector GPT partition.
  python3 - "$ESP_IMG" "$DISK_IMG" "$VARS_FD" <<'PY'
import struct, uuid, zlib, sys
from pathlib import Path

esp = Path(sys.argv[1]).read_bytes()
disk_path = Path(sys.argv[2])
vars_path = Path(sys.argv[3])
assert len(esp) % 512 == 0
esp_secs = len(esp) // 512
first_lba = 2048
last_lba = first_lba + esp_secs - 1
total_secs = last_lba + 2048

buf = bytearray(total_secs * 512)
buf[446 + 4] = 0xEE
struct.pack_into("<I", buf, 446 + 8, 1)
struct.pack_into("<I", buf, 446 + 12, min(total_secs - 1, 0xFFFFFFFF))
buf[510:512] = b"\x55\xAA"

esp_type = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
part_guid = uuid.UUID("B8A21CC3-FF53-4AF4-ADB3-672415B8DBDA").bytes_le
disk_guid = uuid.UUID("11223344-5566-7788-99AA-BBCCDDEEFF00").bytes_le
entries = bytearray(128 * 128)
entries[0:16] = esp_type
entries[16:32] = part_guid
struct.pack_into("<QQQ", entries, 32, first_lba, last_lba, 0)
u16 = "Q8BESP".encode("utf-16le")
entries[56:56 + len(u16)] = u16
entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

def make_hdr(cur_lba, bak_lba, entry_lba):
    h = bytearray(92)
    h[0:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", h, 24, cur_lba, bak_lba, 2048, total_secs - 34)
    h[56:72] = disk_guid
    struct.pack_into("<QIII", h, 72, entry_lba, 128, 128, entries_crc)
    crc = zlib.crc32(h) & 0xFFFFFFFF
    struct.pack_into("<I", h, 16, crc)
    return h

buf[512:512 + 92] = make_hdr(1, total_secs - 1, 2)
buf[2 * 512:2 * 512 + len(entries)] = entries
buf[first_lba * 512:first_lba * 512 + len(esp)] = esp
bak_entry_lba = total_secs - 33
buf[bak_entry_lba * 512:bak_entry_lba * 512 + len(entries)] = entries
buf[(total_secs - 1) * 512:(total_secs - 1) * 512 + 92] = make_hdr(total_secs - 1, 1, bak_entry_lba)

disk_path.write_bytes(buf)
vars_path.write_bytes(bytes(64 * 1024 * 1024))
PY
fi

log "启动 QEMU AAVMF 烟雾测试 (profile=$PROFILE, boot_mode=$BOOT_MODE, timeout=${TIMEOUT_S}s)"
python3 -B - "$EDK2_CODE" "$VARS_FD" "$DISK_IMG" "$LOG_FILE" "$TIMEOUT_S" "$BOOT_MODE" "$BUILD_DIR" "$PROFILE" "$SCRIPTS_DIR/lib" <<'PY'
import json, os, re, subprocess, sys, time
from pathlib import Path

edk2, vars_fd, disk, log_path, timeout_s = sys.argv[1], sys.argv[2], sys.argv[3], Path(sys.argv[4]), float(sys.argv[5])
expect_rejection = sys.argv[6] in ("oneshot-bad-crc", "oneshot-truncated", "oneshot-bad-base")
native = sys.argv[8] == "adreno-metal"
span_mib = None
if native:
    sys.path.insert(0, sys.argv[9])
    from resident_package_policy import ADRENO_MEMORY_MIB, validate_adreno_handoff
    span_mib = ADRENO_MEMORY_MIB
elif sys.argv[6].startswith("oneshot"):
    trial = json.loads((Path(sys.argv[7]) / "data-boot/trial/trial.json").read_text())
    span_mib = trial.get("memory_mib")
    if span_mib not in (None, 6144, 12256):
        raise SystemExit("Unknown Q8B physical memory span")
cmd = [
    "qemu-system-aarch64",
    "-M", "virt",
    "-cpu", "max,pauth-impdef=on",
    "-m", "16384" if span_mib == 12256 else "8192",
    "-nic", "none",
    "-nographic",
    "-monitor", "none",
    "-drive", f"if=pflash,format=raw,readonly=on,file={edk2}",
    "-drive", f"if=pflash,format=raw,file={vars_fd}",
    "-drive", f"if=virtio,format=raw,file={disk}",
]
t0 = time.time()
with log_path.open("wb") as lf:
    proc = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT)
    while time.time() - t0 < timeout_s:
        if proc.poll() is not None:
            break
        txt = log_path.read_text(errors="replace")
        if "hand-off to the kernel" in txt or "Loader->Boot FAILED" in txt:
            time.sleep(1.5)
            break
        if expect_rejection and time.time() - t0 > 2:
            result = subprocess.run(["mtype", "-i", disk + "@@1048576", "::/EFI/Q8B/XNU_PREBOOT.LOG"],
                                    capture_output=True, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
            if b"Discarded boot request" in result.stdout:
                break
        time.sleep(0.4)
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
txt = log_path.read_text(errors="replace")
print(f"[qemu] elapsed={time.time() - t0:.1f}s")
if expect_rejection:
    if "hand-off to the kernel" in txt:
        raise SystemExit("Corrupt request reached XNU")
    sys.exit(0)
if span_mib:
    owned = re.search(r"DARWINBOOT: ARM64 [^\r\n]* owned=(0x[0-9A-Fa-f]+)", txt)
    if not owned or int(owned[1], 16) != span_mib << 20:
        report = subprocess.run(["mtype", "-i", disk + "@@1048576", "::/EFI/Q8B/XNU_PREBOOT.LOG"],
                                capture_output=True, env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
        if report.stdout:
            log_path.with_name("XNU_PREBOOT.LOG").write_bytes(report.stdout)
            print(report.stdout.decode(errors="replace")[-1900:], file=sys.stderr)
        print(txt[-1900:], file=sys.stderr)
        raise SystemExit("DarwinBoot did not hand off the requested memory span")
if native:
    validate_adreno_handoff(txt)
for needle in ("DARWINBOOT: inputs validated; exiting boot services", "DARWINBOOT: hand-off to the kernel"):
    if needle not in txt:
        print(txt[-2500:], file=sys.stderr)
        raise SystemExit(f"[qemu] FAIL: missing '{needle}'")
print("[qemu] PASS: DarwinBoot validated inputs and handed off to XNU")
PY

rm -f "$PREBOOT_LOG" "$QEMU_DIR/esp-after.img"
dd if="$DISK_IMG" of="$QEMU_DIR/esp-after.img" bs=1048576 skip=1 count="$ESP_MIB" status=none
MTOOLS_SKIP_CHECK=1 mcopy -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/XNU_PREBOOT.LOG "$PREBOOT_LOG"
cat "$PREBOOT_LOG"

if [[ "$PROFILE" = adreno-metal || ( "$PROFILE" = cpu-metal && "$BOOT_MODE" = auto ) ]]; then
  grep -Fq 'ArgsSource: BOOT_ARGS.TXT' "$PREBOOT_LOG" || die "$PROFILE 未读取常驻引导参数"
  "${QCOM_MACOS_PYTHON:-python3}" -B - "$SCRIPTS_DIR/lib" "$PREBOOT_LOG" "$PROFILE" "$ESP_IMG" "$DPU_MODE" "$VIDEO" <<'PY'
import re
import sys
from pathlib import Path
sys.path.insert(0, sys.argv[1])
from resident_package_policy import RESIDENT_PROFILES, validate_boot_args

lines = Path(sys.argv[2]).read_text().splitlines()
args = [line.removeprefix("BootArgs: ") for line in lines if line.startswith("BootArgs: ")]
if len(args) != 1:
    raise SystemExit("Expected a single resident BootArgs line")
mode = RESIDENT_PROFILES[sys.argv[3]]
ramdisks = [line for line in lines if line.startswith("Ramdisk:")]
expected = r"Ramdisk: none" if mode == 4 else r"Ramdisk: [1-9][0-9]* bytes"
if len(ramdisks) != 1 or not re.fullmatch(expected, ramdisks[0]):
    raise SystemExit("Data provider differs from the selected boot profile")
handoff = args[0]
if "BootMode: STANDALONE_AUTO" in lines:
    handoff, _, attempt = handoff.rpartition(" q8b-boot=0x")
    if not re.fullmatch(r"[0-9a-f]{16}", attempt) or not int(attempt, 16):
        raise SystemExit("Missing resident boot attempt")
elif "q8b-boot=" in handoff:
    raise SystemExit("A one-shot boot received a resident attempt")
if mode == 4 or "BootMode: STANDALONE_AUTO" in lines:
    import runpy
    from mk_esp_image import run_mtools
    health = runpy.run_path(str(Path(sys.argv[1]).parent / "50-verify/verify-qemu-boot-health.py"))
    source = run_mtools(["mcopy", "-i", sys.argv[4], "::/EFI/Q8B/BOOT_ARGS.TXT", "-"]).rstrip("\r\n")
    if handoff != health["handoff_args"](source, lines):
        raise SystemExit("QEMU handoff differs from the resolved resident ESP arguments")
    handoff = health["storage_args"](source, nvme=False)
validate_boot_args(handoff, gpu_mode=mode, dpu_mode=int(sys.argv[5]), video=sys.argv[6] == "1")
PY
fi

if [ "$ONESHOT_MODE" = 1 ]; then
  list=$(MTOOLS_SKIP_CHECK=1 mdir -b -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/)
  if grep -qi 'BOOT_XNU.FLAG' <<< "$list"; then die "一次性 M3b 请求未消费"; fi
  if [ -f "$QEMU_DIR/kernel.macho" ]; then
    MTOOLS_SKIP_CHECK=1 mtype -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/kernel.macho | cmp - "$QEMU_DIR/kernel.macho"
    if [ "$BOOT_MODE" != oneshot-truncated ]; then
      delta_format="$(cat "$QEMU_DIR/delta-format")"
      grep -q "$delta_format restored kernel " "$PREBOOT_LOG" || die "缺少 $delta_format 基线还原记录"
    fi
  fi
  if [ "$BOOT_MODE" != oneshot ]; then
    grep -q 'Discarded boot request' "$PREBOOT_LOG" || die "缺少拒绝记录"
    if grep -Eq 'Verified QFB2|BootMode:|Install one-shot|Loader->Boot' "$PREBOOT_LOG"; then die "损坏请求进入启动路径"; fi
    if [ "$BOOT_MODE" != oneshot-truncated ]; then grep -q 'Rejected corrupt or invalid QFB2' "$PREBOOT_LOG"; fi
    log "PASS: $BOOT_MODE consumed and rejected before DarwinBoot"
    exit 0
  fi
  grep -q 'BootMode: ONESHOT_BUNDLE' "$PREBOOT_LOG" || die "未使用 M3b 临时内核"
  grep -q 'QFB2 id=' "$PREBOOT_LOG" || die "缺少 QFB2 请求 ID"
  grep -q 'Verified QFB2 crc32=' "$PREBOOT_LOG" || die "缺少 QFB2 校验记录"
  grep -q 'ArgsSource: QFB2' "$PREBOOT_LOG" || die "未读取 QFB2 引导参数"
  grep -q 'DarwinBoot read entire QFB2 kernel from memory' "$PREBOOT_LOG" || die "未完整读取 QFB2 内核"
  grep -Eq 'Ramdisk: [1-9][0-9]* bytes' "$PREBOOT_LOG" || die "缺少 Data"
  grep -Eq 'QFB2 trust=[1-9][0-9]* addon=[1-9][0-9]*' "$PREBOOT_LOG" || die "缺少 M3b 挂载工具"
  python3 -B - "$SCRIPTS_DIR/lib" "$BUILD_DIR/data-boot/trial/trial.json" "$PREBOOT_LOG" <<'PY'
import json
from pathlib import Path
import sys
sys.path.insert(0, sys.argv[1])
from activation_diagnostics import handoff_arguments

trial = json.loads(Path(sys.argv[2]).read_text())
lines = Path(sys.argv[3]).read_text().splitlines()
expected = handoff_arguments(trial, lines)
if [line for line in lines if line.startswith("BootArgs:")] != ["BootArgs: " + expected]:
    raise SystemExit("QEMU boot arguments differ from the trial and RTC sample")
if len(expected.encode("ascii")) >= 1024:
    raise SystemExit("DarwinBoot command line overflow")
print(f"[QEMU] verified {len(expected)} boot argument bytes")
PY
  log "PASS: QFB2 kernel, ADT, Data and arguments consumed"
elif [ "$BOOT_MODE" = usb-boot ] || [ "$BOOT_MODE" = usb-bad-crc ]; then
  MTOOLS_SKIP_CHECK=1 mdir -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/AUTO_BOOT.FLAG >/dev/null
  if MTOOLS_SKIP_CHECK=1 mdir -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/FBBOOT.LZ4 >/dev/null 2>&1; then
    die "临时启动请求未消费"
  fi
  if [ "$BOOT_MODE" = usb-boot ]; then
    grep -q "BootMode: USB_FASTBOOT_BOOT" "$PREBOOT_LOG" || die "未使用 USB 启动请求"
    grep -q "DarwinBoot read entire USB kernel from memory" "$PREBOOT_LOG" || die "缺少内存读取记录"
    log "PASS: USB kernel consumed once, AUTO_BOOT.FLAG preserved"
  else
    grep -q "Rejected corrupt or invalid USB kernel" "$PREBOOT_LOG" || die "未检测到损坏的临时内核"
    grep -q "BootMode: STANDALONE_AUTO" "$PREBOOT_LOG" || die "未恢复默认引导"
    if grep -q "Install USB kernel volume" "$PREBOOT_LOG"; then die "损坏载荷进入内存卷"; fi
    log "PASS: bad CRC rejected, installed kernel handed off"
  fi
elif [ "$BOOT_MODE" = "auto" ]; then
  grep -q "BootMode: STANDALONE_AUTO" "$PREBOOT_LOG" || die "XNU_PREBOOT.LOG 未记录 BootMode: STANDALONE_AUTO"
  MTOOLS_SKIP_CHECK=1 mdir -i "$QEMU_DIR/esp-after.img" ::/EFI/Q8B/ | grep -qi "AUTO_BOOT" || die "AUTO_BOOT.FLAG 被意外删除！"
  log "PASS: STANDALONE_AUTO verified and AUTO_BOOT.FLAG preserved"
fi
