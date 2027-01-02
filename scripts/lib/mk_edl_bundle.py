#!/usr/bin/env python3
"""Generate standalone Qualcomm LUN 0 EDL (rawprogram0.xml/patch0.xml) and Fastboot flash package."""
import argparse
import hashlib
import importlib
import json
import os
import re
import shutil
import stat
import struct
import subprocess
import sys
import uuid
import zlib
from pathlib import Path

import board_config
import resident_package_policy
from artifact_publish import file_revision, publication, write_receipt
from release_names import INSTALLER_ZIP
from ufs_layout import ARCHIVE, BLOCK, DATA_IMAGE, LAYOUT_VERSION, LOADER, NO_PATCH, TOOL_PINS
from mk_esp_image import (AUTO_STORAGE_MARKER, NVME_LICENSE, adreno_metadata, image_config, read_adreno_esp,
                          run_mtools, sha256_file)

EFI_TYPE_GUID = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
LINUX_DATA_GUID = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
DISK_GUID = uuid.UUID("8A4E5138-4200-4D41-834F-533237323032").bytes_le
EFI_PART_GUID = uuid.UUID("B8A21CC3-FF53-4AF4-ADB3-672415B8DBDA").bytes_le
USERDATA_PART_GUID = uuid.UUID("91A50C01-7D42-4888-9F1A-2B3C4D5E6F70").bytes_le


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def build_gpt_4k(total_sectors: int, efi_first: int, efi_last: int, ud_first: int, ud_last: int):
    sector = 4096
    entry_count = 128
    entry_size = 128
    entries = bytearray(entry_count * entry_size)  # 4 * 4096 bytes
    entries_blocks = len(entries) // sector
    assert entries_blocks == 4

    def put_entry(idx: int, type_guid: bytes, uniq_guid: bytes, first: int, last: int, name: str):
        off = idx * entry_size
        entries[off:off + 16] = type_guid
        entries[off + 16:off + 32] = uniq_guid
        struct.pack_into("<QQQ", entries, off + 32, first, last, 0)
        u16 = name.encode("utf-16le")
        entries[off + 56:off + 56 + len(u16)] = u16

    put_entry(0, EFI_TYPE_GUID, EFI_PART_GUID, efi_first, efi_last, "efi")
    put_entry(1, LINUX_DATA_GUID, USERDATA_PART_GUID, ud_first, ud_last, "userdata")
    entries_crc = crc32(entries)

    def make_header(cur_lba: int, bak_lba: int, entries_lba: int) -> bytes:
        hdr = bytearray(sector)
        hdr[0:8] = b"EFI PART"
        struct.pack_into("<IIII", hdr, 8, 0x00010000, 92, 0, 0)
        struct.pack_into("<QQQQ", hdr, 24, cur_lba, bak_lba, efi_first, ud_last)
        hdr[56:72] = DISK_GUID
        struct.pack_into("<QIII", hdr, 72, entries_lba, entry_count, entry_size, entries_crc)
        hcrc = crc32(bytes(hdr[:92]))
        struct.pack_into("<I", hdr, 16, hcrc)
        return bytes(hdr)

    bak_hdr_lba = total_sectors - 1
    bak_entries_lba = total_sectors - 1 - entries_blocks  # NUM_DISK_SECTORS - 5
    primary_hdr = make_header(1, bak_hdr_lba, 2)
    backup_hdr = make_header(bak_hdr_lba, 1, bak_entries_lba)

    # Protective MBR (4096-byte sector 0)
    mbr = bytearray(sector)
    mbr[446 + 4] = 0xEE
    struct.pack_into("<I", mbr, 446 + 8, 1)
    struct.pack_into("<I", mbr, 446 + 12, min(total_sectors - 1, 0xFFFFFFFF))
    mbr[510:512] = b"\x55\xAA"

    gpt_main = bytes(mbr) + primary_hdr + bytes(entries)        # 6 sectors (0..5)
    gpt_backup = bytes(entries) + backup_hdr                    # 5 sectors (bak_entries_lba..bak_hdr_lba)

    # Self-verify against XNU RootLayout.h rules
    assert len(gpt_main) == 6 * sector and len(gpt_backup) == 5 * sector
    assert efi_first >= 2 + entries_blocks and ud_last < bak_entries_lba
    assert bak_hdr_lba - ud_last > entries_blocks
    p_hdr = gpt_main[sector:sector + 92]
    assert crc32(p_hdr[:16] + b"\x00\x00\x00\x00" + p_hdr[20:92]) == struct.unpack_from("<I", p_hdr, 16)[0]
    b_hdr = gpt_backup[4 * sector:4 * sector + 92]
    assert crc32(b_hdr[:16] + b"\x00\x00\x00\x00" + b_hdr[20:92]) == struct.unpack_from("<I", b_hdr, 16)[0]
    assert crc32(gpt_main[2 * sector:6 * sector]) == entries_crc
    return gpt_main, gpt_backup


def write_rawprogram_and_patch(out_dir: Path, sector: int, total_sectors: int, efi_first: int, esp_sectors: int,
                               ud_first: int, ud_img_sectors: int, bootlog_blocks: int, earlylog_lba: int):
    # BootLog block 0 sits at (NUM_DISK_SECTORS - 256 - bootlog_blocks) in this archived layout.
    bootlog_back_offset = 256 + bootlog_blocks
    raw_xml = f'''<?xml version="1.0" ?>
<data>
  <!-- Standalone Radxa Dragon Q8B (SC8280XP) LUN 0 macOS 27.3 flash program. -->
  <!-- physical_partition_number is strictly 0; SPI-NOR / XBL / UEFI firmware are never modified. -->
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="gpt_main0.bin" label="PrimaryGPT" num_partition_sectors="6" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="0x0" start_sector="0"/>
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="zero_4k.bin" label="EarlyLogClear" num_partition_sectors="1" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="{hex(earlylog_lba * sector)}" start_sector="{earlylog_lba}"/>
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="esp.img" label="efi" num_partition_sectors="{esp_sectors}" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="{hex(efi_first * sector)}" start_sector="{efi_first}"/>
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="userdata-root.img" label="userdata" num_partition_sectors="{ud_img_sectors}" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="{hex(ud_first * sector)}" start_sector="{ud_first}"/>
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="zero_4k.bin" label="BootLogClear" num_partition_sectors="1" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="0x0" start_sector="NUM_DISK_SECTORS-{bootlog_back_offset}."/>
  <program SECTOR_SIZE_IN_BYTES="{sector}" file_sector_offset="0" filename="gpt_backup0.bin" label="BackupGPT" num_partition_sectors="5" partofsingleimage="false" physical_partition_number="0" read_back_verify="false" sparse="false" start_byte_hex="0x0" start_sector="NUM_DISK_SECTORS-5."/>
</data>
'''
    # Standard Qualcomm patch0.xml dynamically adapting userdata EndingLBA + BackupGPT + CRC32
    patch_xml = f'''<?xml version="1.0" ?>
<patches>
  <!-- Dynamically adjust LUN 0 GPT bounds and CRC32 for actual UFS LUN 0 sector count. -->
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="168" filename="gpt_main0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="2" value="NUM_DISK_SECTORS-257." what="Update userdata EndingLBA in primary partition entries"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="168" filename="DISK" physical_partition_number="0" size_in_bytes="8" start_sector="2" value="NUM_DISK_SECTORS-257." what="Update userdata EndingLBA on disk primary entries"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="168" filename="gpt_backup0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="0" value="NUM_DISK_SECTORS-257." what="Update userdata EndingLBA in backup partition entries"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="168" filename="DISK" physical_partition_number="0" size_in_bytes="8" start_sector="NUM_DISK_SECTORS-5." value="NUM_DISK_SECTORS-257." what="Update userdata EndingLBA on disk backup entries"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="32" filename="gpt_main0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="1" value="NUM_DISK_SECTORS-1." what="Update PrimaryGPT BackupLBA"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="48" filename="gpt_main0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="1" value="NUM_DISK_SECTORS-257." what="Update PrimaryGPT LastUsableLBA"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="24" filename="gpt_backup0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="4" value="NUM_DISK_SECTORS-1." what="Update BackupGPT CurrentLBA"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="48" filename="gpt_backup0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="4" value="NUM_DISK_SECTORS-257." what="Update BackupGPT LastUsableLBA"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="72" filename="gpt_backup0.bin" physical_partition_number="0" size_in_bytes="8" start_sector="4" value="NUM_DISK_SECTORS-5." what="Update BackupGPT PartitionEntryLBA"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="88" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="1" value="CRC32(2,16384)" what="Update PrimaryGPT PartitionEntryArrayCRC32"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="16" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="1" value="0" what="Zero PrimaryGPT HeaderCRC32 before recompute"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="16" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="1" value="CRC32(1,92)" what="Update PrimaryGPT HeaderCRC32"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="88" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="NUM_DISK_SECTORS-1." value="CRC32(NUM_DISK_SECTORS-5.,16384)" what="Update BackupGPT PartitionEntryArrayCRC32"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="16" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="NUM_DISK_SECTORS-1." value="0" what="Zero BackupGPT HeaderCRC32 before recompute"/>
  <patch SECTOR_SIZE_IN_BYTES="{sector}" byte_offset="16" filename="DISK" physical_partition_number="0" size_in_bytes="4" start_sector="NUM_DISK_SECTORS-1." value="CRC32(NUM_DISK_SECTORS-1.,92)" what="Update BackupGPT HeaderCRC32"/>
</patches>
'''
    (out_dir / "rawprogram0.xml").write_text(raw_xml, encoding="utf-8")
    (out_dir / "patch0.xml").write_text(patch_xml, encoding="utf-8")


FLASH_EDL_SH = r'''#!/usr/bin/env bash
set -euo pipefail
PKG_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_TOP="$(cd "$PKG_DIR/../../.." 2>/dev/null && pwd || true)"
YES=0
DO_RESET=1
VERIFY_ALL=0
LOADER="${QCOM_MACOS_EDL_LOADER:-}"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --yes) YES=1; shift ;;
    --dry-run) YES=0; shift ;;
    --no-reset) DO_RESET=0; shift ;;
    --verify-all) VERIFY_ALL=1; shift ;;
    --loader) LOADER="$2"; shift 2 ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

# Locate Firehose loader
if [ -z "$LOADER" ]; then
  for cand in \
    "${QCOM_MACOS_DL_DIR:-}/prog_firehose_ufs.elf" \
    "$REPO_TOP/dl/prog_firehose_ufs.elf" \
    "$HOME/.cache/q8b-ufs-provision/prog_firehose_ufs.elf"; do
    if [ -n "$cand" ] && [ -f "$cand" ]; then
      LOADER="$cand"
      break
    fi
  done
fi

# Locate edl-ng (or fallback to qdl)
EDL_BIN="${EDL_NG_BIN:-$(command -v edl-ng || true)}"
QDL_BIN="${QDL_BIN:-$(command -v qdl || true)}"
if [ -z "$EDL_BIN" ]; then
  for zipcand in \
    "${QCOM_MACOS_DL_DIR:-}"/edl-ng-dist-*.zip \
    "$REPO_TOP"/dl/edl-ng-dist-*.zip \
    "$HOME/.cache/q8b-ufs-provision"/edl-ng-dist-*.zip; do
    if [ -f "$zipcand" ]; then
      OS_TAG="linux"
      [ "$(uname -s)" = "Darwin" ] && OS_TAG="macos"
      ARCH_TAG="arm64"
      case "$(uname -m)" in x86_64|amd64) ARCH_TAG="x64" ;; esac
      EXTRACT_DIR="$PKG_DIR/.host-tools"
      mkdir -p "$EXTRACT_DIR"
      if [ ! -x "$EXTRACT_DIR/edl-ng" ]; then
        unzip -j -o "$zipcand" "edl-ng-${OS_TAG}-${ARCH_TAG}/edl-ng" -d "$EXTRACT_DIR" >/dev/null
        chmod 0755 "$EXTRACT_DIR/edl-ng"
        if [ "$OS_TAG" = "macos" ]; then
          unzip -j -o "$zipcand" "edl-ng-${OS_TAG}-${ARCH_TAG}/libusb-1.0.dylib" -d "$EXTRACT_DIR" >/dev/null || true
        fi
      fi
      EDL_BIN="$EXTRACT_DIR/edl-ng"
      break
    fi
  done
fi

if [ "$VERIFY_ALL" -eq 1 ]; then
  echo "[flash-edl] verifying full SHA256SUMS..."
  (cd "$PKG_DIR" && (command -v sha256sum >/dev/null 2>&1 && sha256sum -c SHA256SUMS || shasum -a 256 -c SHA256SUMS))
fi

if [ -n "$EDL_BIN" ]; then
  CMD=("$EDL_BIN" --loader "${LOADER:-<prog_firehose_ufs.elf>}" --memory UFS rawprogram "$PKG_DIR/rawprogram0.xml" "$PKG_DIR/patch0.xml")
  RESET_CMD=("$EDL_BIN" --loader "${LOADER:-<prog_firehose_ufs.elf>}" --memory UFS reset)
elif [ -n "$QDL_BIN" ]; then
  CMD=("$QDL_BIN" --storage ufs "${LOADER:-<prog_firehose_ufs.elf>}" "$PKG_DIR/rawprogram0.xml" "$PKG_DIR/patch0.xml")
  RESET_CMD=()
else
  CMD=("edl-ng" --loader "${LOADER:-<prog_firehose_ufs.elf>}" --memory UFS rawprogram "$PKG_DIR/rawprogram0.xml" "$PKG_DIR/patch0.xml")
  RESET_CMD=()
fi

if [ "$YES" -ne 1 ] && [ "${FLASH_CONFIRM:-0}" != "1" ]; then
  echo "[flash-edl] DRY-RUN (pass --yes or FLASH_CONFIRM=1 to flash Q8B in 9008 EDL mode)"
  echo "  package : $PKG_DIR"
  echo "  loader  : ${LOADER:-MISSING}"
  echo "  tool    : ${EDL_BIN:-${QDL_BIN:-MISSING}}"
  echo "  command : ${CMD[*]}"
  if [ "$DO_RESET" -eq 1 ] && [ "${#RESET_CMD[@]}" -gt 0 ]; then
    echo "  reset   : ${RESET_CMD[*]}"
  fi
  exit 0
fi

[ -n "$LOADER" ] && [ -f "$LOADER" ] || { echo "ERROR: Firehose loader not found (use --loader FILE)" >&2; exit 1; }
[ -n "$EDL_BIN" ] || [ -n "$QDL_BIN" ] || { echo "ERROR: neither edl-ng nor qdl found" >&2; exit 1; }
(cd "$PKG_DIR" && "${CMD[@]}")
if [ "$DO_RESET" -eq 1 ] && [ "${#RESET_CMD[@]}" -gt 0 ]; then
  "${RESET_CMD[@]}"
fi
echo "[flash-edl] DONE"
'''

FLASH_FASTBOOT_SH = r'''#!/usr/bin/env bash
set -euo pipefail
PKG_DIR="$(cd "$(dirname "$0")" && pwd)"
YES=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --yes) YES=1; shift ;;
    --dry-run) YES=0; shift ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

FASTBOOT_BIN="${FASTBOOT_BIN:-$(command -v fastboot || true)}"
if [ "$YES" -ne 1 ] && [ "${FLASH_CONFIRM:-0}" != "1" ]; then
  echo "[flash-fastboot] DRY-RUN (pass --yes or FLASH_CONFIRM=1 to flash via Fastboot)"
  echo "  package : $PKG_DIR"
  echo "  tool    : ${FASTBOOT_BIN:-MISSING}"
  echo "  command : fastboot flash efi $PKG_DIR/esp.img && fastboot flash userdata $PKG_DIR/userdata-root.img && fastboot reboot"
  exit 0
fi

[ -n "$FASTBOOT_BIN" ] || { echo "ERROR: fastboot not found" >&2; exit 1; }
"$FASTBOOT_BIN" flash efi "$PKG_DIR/esp.img"
"$FASTBOOT_BIN" flash userdata "$PKG_DIR/userdata-root.img"
"$FASTBOOT_BIN" reboot
echo "[flash-fastboot] DONE"
'''


INSTALL_EDL_SH = r'''#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
exec "${QCOM_MACOS_PYTHON:-python3}" -B ./install-ufs.py "$@"
'''

INSTALL_FASTBOOT_SH = r'''#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")"
echo "Q8B GPT v3: EFI rescue only. Use the release matching the installed system and native APFS layout."
echo "Full installation via EDL: python3 -I -B @INSTALLER@ --install --dry-run"
case "$#:${1-}" in
  0:|1:--dry-run)
    echo "DRY-RUN: ANDROID_SERIAL=tcp:<host>:<port> ./flash-fastboot.sh --yes restores esp.img to efi."
    echo "USB Fastboot supports individual ESP files only."
    exit 0 ;;
  1:--yes) ;;
  *) echo "Usage: flash-fastboot.sh [--dry-run|--yes]" >&2; exit 2 ;;
esac

exec "${QCOM_MACOS_PYTHON:-python3}" -I -B - <<'PY'
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import subprocess
import tempfile

SIZES = @SIZES@
USB = "Q8B-MACOS-01"
serial = os.environ.get("ANDROID_SERIAL") or USB
client = [os.environ.get("FASTBOOT_BIN") or "fastboot", "-s", serial]


def probe(*args):
    result = subprocess.run([*client, *args], stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            text=True, timeout=15)
    if result.returncode:
        raise SystemExit(f"Fastboot {' '.join(args)} failed: {result.stdout.strip()}")
    return [line.strip().removeprefix("(bootloader)").strip() for line in result.stdout.splitlines()]


def check_target():
    tcp = re.fullmatch(r"tcp:([a-zA-Z0-9_.-]+):([0-9]{1,5})", serial)
    if serial != USB and not (tcp and 1 <= int(tcp[2]) <= 65535):
        raise SystemExit("Set ANDROID_SERIAL=tcp:<host>:<port> for Q8B UEFI Fastboot")
    variables = {}
    for line in probe("getvar", "all"):
        key, sep, value = line.partition(": ")
        if sep:
            if key in variables:
                raise SystemExit(f"Duplicate Fastboot variable: {key}")
            variables[key] = value.strip()

    def expect(name, value):
        if variables.get(name) != value:
            raise SystemExit(f"Incompatible Fastboot {name}: expected {value}")

    def size(name):
        value = variables.get(name, "")
        if not re.fullmatch(r"0[xX][0-9a-fA-F]{1,16}", value):
            raise SystemExit(f"Invalid Fastboot {name}")
        return int(value, 16)

    expect("product", "Q8B-SC8280XP")
    expect("serialno", USB)
    if variables.get("is-userspace") == "yes":
        status = probe("oem", "status")
        if (serial != USB or not any(line.startswith("transport=usb ") for line in status)
                or "esp=ok" not in status or "boot=standalone" not in status):
            raise SystemExit("USB file rescue requires a mounted standalone Q8B ESP. Check fastboot oem status.")
        expect("partition-type:darwinboot", "file")
        raise SystemExit('USB Fastboot supports individual ESP files only. For a verified matching driver use '
                         'fastboot -s Q8B-MACOS-01 flash darwinboot "$DRIVER"')
    expect("is-userspace", "no")
    if not tcp:
        raise SystemExit("EFI partition rescue requires ANDROID_SERIAL=tcp:<host>:<port>")
    if not SIZES["efi"] <= size("max-download-size") <= 0x24000000:
        raise SystemExit("Incompatible max-download-size for a single raw EFI download")
    types = {"efi": "vfat", "macos-data": "apfs"}
    for label, expected in SIZES.items():
        expect("partition-type:" + label, types.get(label, "raw"))
        if size("partition-size:" + label) != expected:
            raise SystemExit(f"Incompatible GPT v3 partition-size:{label}")
    # getvar also lists protected GPT entries. Only a validated disk exposes lun0=ok.
    status = [line for line in probe("oem", "status") if line.startswith(("esp=", "transport="))]
    if len(status) != 1 or not re.fullmatch(r"esp=ok lun0=ok auto_boot=(yes|no) gpt_parts=4", status[0]):
        raise SystemExit("Q8B UEFI Fastboot did not confirm the GPT v3 LUN 0 target")


def stage_esp(destination):
    image = Path("esp.img")
    info = json.loads(Path("build-info.json").read_bytes())
    if (info["layout_version"] != 3 or info["layout"] != "standalone" or info["sector_size"] != 4096
            or type(info["lun"]) is not int or info["lun"] != 0
            or info["boot_mode"] != "auto" or info["boot_profile"] != "adreno-metal"):
        raise SystemExit("Expected a standalone Q8B GPT v3 release")
    metadata = image.lstat()
    if not stat.S_ISREG(metadata.st_mode) or metadata.st_size != SIZES["efi"]:
        raise SystemExit("Invalid esp.img file or size")
    expected = info["sha256"]["esp.img"]
    sums = Path("SHA256SUMS").read_text(encoding="ascii").splitlines()
    if [line for line in sums if line.endswith("  esp.img")] != [expected + "  esp.img"]:
        raise SystemExit("Invalid SHA256SUMS entry for esp.img")
    digest = hashlib.sha256()
    with image.open("rb") as source, destination.open("xb") as target:
        bpb = source.read(512)
        if int.from_bytes(bpb[:4], "little") == 0xED26FF3A:
            raise SystemExit("Android sparse images are unsupported by Q8B Fastboot")
        if (bpb[82:90] != b"FAT32   " or bpb[510:] != b"\x55\xaa" or bpb[11:13] != b"\x00\x02"
                or int.from_bytes(bpb[32:36], "little") * 512 != SIZES["efi"]):
            raise SystemExit("Invalid esp.img FAT32 geometry")
        source.seek(0)
        for chunk in iter(lambda: source.read(4 << 20), b""):
            digest.update(chunk)
            target.write(chunk)
    if destination.stat().st_size != SIZES["efi"] or digest.hexdigest() != expected:
        raise SystemExit("Invalid esp.img SHA-256 or length")


try:
    check_target()
    # The firmware writes every download at offset zero. Send one verified raw snapshot.
    with tempfile.TemporaryDirectory() as work:
        snapshot = Path(work) / "esp.img"
        stage_esp(snapshot)
        subprocess.run([*client, "-S", "0", "flash", "efi", snapshot], check=True)
    subprocess.run([*client, "reboot"], check=True)
except (OSError, ValueError, KeyError, TypeError, subprocess.SubprocessError) as error:
    raise SystemExit(f"Q8B EFI rescue failed: {error}")
PY
'''

PROJECT = Path(__file__).resolve().parents[2]
INSTALL_SCRIPTS = {
    "install-ufs.py": PROJECT / "scripts/40-deploy/install-ufs.py",
    "qcom_macos_edl.py": PROJECT / "scripts/lib/qcom_macos_edl.py",
    "ufs_layout.py": PROJECT / "scripts/lib/ufs_layout.py",
    "legacy_ufs.py": PROJECT / "scripts/lib/legacy_ufs.py",
    "ufs_sparse.py": PROJECT / "scripts/lib/ufs_sparse.py",
    "apfs_partition.py": PROJECT / "scripts/lib/apfs_partition.py",
}


def install_files():
    from legacy_ufs import FULL

    sizes = {p["label"]: p["sectors"] * BLOCK for p in FULL.partitions()}
    primary, backup = FULL.gpt()
    fastboot = INSTALL_FASTBOOT_SH.replace("@SIZES@", repr(sizes)).replace("@INSTALLER@", INSTALLER_ZIP)
    return {"gpt_main0.bin": primary, "gpt_backup0.bin": backup, "zero_4k.bin": bytes(BLOCK),
            "rawprogram0.xml": FULL.xml(first_install=False),
            "rawprogram-install.xml": FULL.xml(first_install=True), "patch0.xml": NO_PATCH,
            "flash-edl.sh": INSTALL_EDL_SH.encode(),
            "flash-fastboot.sh": fastboot.encode(),
            **{name: path.read_bytes() for name, path in INSTALL_SCRIPTS.items()}}


def write_install_files(directory, data_image):
    from apfs_partition import validate_image
    from legacy_ufs import FULL

    shutil.copyfile(data_image, directory / DATA_IMAGE)
    validate_image(directory / DATA_IMAGE, FULL.data_pages)
    files = install_files()
    for name, data in files.items():
        (directory / name).write_bytes(data)
        if name.endswith(".sh"):
            (directory / name).chmod(0o755)
    dl = Path(os.environ.get("QCOM_MACOS_DL_DIR") or PROJECT / "dl")
    for name, source in ((ARCHIVE, PROJECT / "docker/vendor" / ARCHIVE),
                         (LOADER, dl / "q8b-261015" / LOADER)):
        if not source.is_file() or sha256_file(source) != TOOL_PINS[name]:
            raise SystemExit(f"Missing or mismatched Q8B installer input: {name}")
        shutil.copyfile(source, directory / name)
    return [*files, DATA_IMAGE, *TOOL_PINS]


def unique_object(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError("JSON 清单存在重复字段")
    return obj


def validate_native_storage(data, *, nvme=False, release=False):
    """Check the exact storage schema for this consumer and return whether the ESP is portable."""
    if not isinstance(data, dict) or (nvme and release):
        raise ValueError("Expected storage metadata for the selected installation medium")
    auto = data.get("transport") == "auto"
    if release or not (auto or nvme):
        from legacy_ufs import FULL
        expected = FULL.store()
    else:
        expected = {"data_mode": "native-apfs"}
    if auto or nvme:
        expected["transport"] = "auto" if auto else "nvme"
    digests = {"kernel_sha256", "os_sha256"} if release else {"kernel_sha256"}
    if (data.keys() != expected.keys() | digests
            or any(type(data[k]) is not type(v) or data[k] != v for k, v in expected.items())
            or any(not isinstance(data[k], str) or not re.fullmatch("[0-9a-f]{64}", data[k]) for k in digests)):
        raise ValueError("Inconsistent native APFS storage metadata or transport")
    return auto


def validate_esp_receipt(image, meta, *, size, usb_fastboot, nvme=False):
    """Validate the producer's unmodified ESP receipt and return whether it selects storage at boot."""
    expected = dict(image=image.name, layout_version=LAYOUT_VERSION, usb_fastboot=usb_fastboot,
                    bytes=size, mib=size >> 20, sectors_4k=size // BLOCK, fat_bps=512,
                    boot_mode="auto", flag_file="AUTO_BOOT.FLAG", has_data_ramdisk=False)
    if (image.stat().st_size != size or not isinstance(meta, dict)
            or meta.keys() != expected.keys() | {"sha256", "storage", "native_graphics"}
            or not isinstance(meta["native_graphics"], dict)
            or any(type(meta[k]) is not type(v) or meta[k] != v for k, v in expected.items())):
        raise ValueError("Expected a matching native APFS ESP receipt")
    auto = validate_native_storage(meta["storage"], nvme=nvme)
    if auto and not usb_fastboot:
        raise ValueError("Automatic storage requires USB Fastboot rescue files")
    if meta["sha256"] != sha256_file(image):
        raise ValueError("ESP image or receipt mismatch")
    return auto


def read_efi_file(image, name):
    return run_mtools(["mcopy", "-i", str(image), f"::/EFI/{name}", "-"], binary=True)


def read_efi_app(image, name, marker):
    data = read_efi_file(image, name)
    # Match the PE32+ AArch64 check in build-uefi-apps.sh.
    pe = int.from_bytes(data[60:64], "little")
    if (not data.startswith(b"MZ") or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\xaa"
            or data[pe + 24:pe + 26] != b"\x0b\x02" or marker not in data):
        raise ValueError(f"ESP {name} 的 AArch64 引导镜像或标识不符")
    return data


def read_start(image, transport):
    start = read_efi_app(image, "Q8B/Q8BStart.efi", "[Q8BStart]".encode("utf-16le"))
    if read_efi_file(image, "BOOT/BOOTAA64.EFI") != start:
        raise ValueError("BOOTAA64.EFI 与 Q8BStart.efi 不匹配")
    if transport == "auto" and AUTO_STORAGE_MARKER not in start:
        raise ValueError("ESP 引导器缺少 storage=auto 支持")
    if transport == "nvme" and b"[Q8BStart] NVMe nsid=" not in start:
        raise ValueError("ESP 引导器缺少 NVMe 启动路径")
    if transport in ("auto", "nvme") and read_efi_file(image, "Q8B/NVME-LICENSE.TXT") != NVME_LICENSE.read_bytes():
        raise ValueError("NVMe 控制器许可声明不完整")
    return start


def validate_adreno_esp(image, meta, *, usb_host, dpu_mode=0, video=False, nvme=False, release=False):
    size = image.stat().st_size
    with image.open("rb") as stream:
        bpb = stream.read(512)
    geometry = dict(bytes=size, sectors_4k=size // BLOCK, mib=size >> 20)
    if (size % BLOCK or len(bpb) != 512 or struct.unpack_from("<H", bpb, 11)[0] != 512
            or any(type(meta.get(k)) is not int or meta[k] != v for k, v in geometry.items())):
        raise SystemExit("M5 ESP size or FAT sector size mismatch")
    versioned = "layout_version" in meta
    if (release or versioned) and (bpb[82:90] != b"FAT32   " or bpb[510:512] != b"\x55\xaa"
                                   or struct.unpack_from("<I", bpb, 32)[0] * 512 != size):
        raise ValueError("esp.img FAT32 容量或签名不符")
    data = meta["storage"]
    graphics = meta["native_graphics"]
    if not isinstance(data, dict) or not isinstance(graphics, dict):
        raise SystemExit("Expected Adreno graphics and storage metadata")
    legacy = (not nvme and not versioned and "transport" not in data
              and data.get("log_reserve_mib") == 1024)
    try:
        auto = not legacy and validate_native_storage(data, nvme=nvme, release=release and versioned)
    except ValueError as error:
        raise SystemExit(str(error)) from None
    staged = read_adreno_esp(image, usb_fastboot=meta["usb_fastboot"])
    actual = adreno_metadata(staged, graphics["original_trustcache_sha256"], data.get("data_volume_uuid"),
                             usb_host=usb_host, dpu_mode=dpu_mode, video=video, legacy=legacy,
                             auto=auto, nvme=nvme and not auto)
    if (actual != graphics or any(type(graphics[k]) is not type(v) for k, v in actual.items())
            or (legacy and data["data_sha256"] != hashlib.sha256(staged["scratch-data.img"]).hexdigest())
            or data["kernel_sha256"] != hashlib.sha256(staged["kernel.macho"]).hexdigest()):
        raise SystemExit("M5 ESP contents do not match the graphics or Data metadata")
    return staged


def release_target(cfg, *, usb_host, usb_fastboot, dpu_mode, video=False):
    target = cfg["QCOM_MACOS_TARGET_NAME"]
    if target == board_config.RESIDENT_NAME:
        return target
    if usb_host:
        target += "-host"
    if usb_fastboot:
        target += "-usb"
    if dpu_mode:
        target += f"-dpu{dpu_mode}"
    if video:
        target += "-vpu"
    return target


def retired_data_files(output):
    """Retire only a known v2 initialization request during a v3 publication."""
    marker = output / "init-data-v2.bin"
    if not os.path.lexists(marker):
        return ()
    if (marker.is_symlink() or not marker.is_file() or marker.stat().st_size != BLOCK
            or marker.read_bytes() != b"Q8BINIT2".ljust(BLOCK, b"\0")):
        raise ValueError(f"Unexpected file at retired Data marker: {marker}")
    return (marker.name,)


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("--config", type=Path, required=True)
    ap.add_argument("--esp-image", type=Path, required=True)
    ap.add_argument("--userdata-image", type=Path, required=True)
    ap.add_argument("--data-image", type=Path, help="Sparse APFS partition for first installation")
    ap.add_argument("--out-dir", type=Path, required=True)
    ap.add_argument("--usb-fastboot", action="store_true")
    ap.add_argument("--usb-host", action="store_true")
    ap.add_argument("--copy-userdata", action="store_true", help="Copy userdata-root.img instead of creating a portable relative symlink")
    args = resident_package_policy.parse_standalone_args(ap)

    obsolete = retired_data_files(args.out_dir) if args.data_image else ()
    with publication(args.out_dir, commit_last=("SHA256SUMS", "build-info.json"), optional=obsolete) as staged:
        summary = build_bundle(args, staged)
    print(f"[edl-bundle] PASS: {args.out_dir} ({summary})")
    return 0


def build_bundle(args, staged):
    from legacy_ufs import FULL

    cfg = board_config.ufs_config(image_config(args.config, args.dpu))
    layout = cfg["QCOM_MACOS_FLASH_LAYOUT"]
    profile = cfg["QCOM_MACOS_BOOT_PROFILE"]
    resident = profile in resident_package_policy.RESIDENT_PROFILES
    native = profile == "adreno-metal"
    if args.video and not native:
        raise SystemExit("--video requires adreno-metal")
    if layout != "standalone":
        raise SystemExit(f"edl-bundle requires QCOM_MACOS_FLASH_LAYOUT=standalone (got {layout}); dualboot preserves Ubuntu on sda2")

    sector = int(cfg["QCOM_MACOS_SECTOR_SIZE"])
    total_sectors = int(cfg["QCOM_MACOS_LUN0_TOTAL_SECTORS"])
    efi_first = int(cfg["QCOM_MACOS_EFI_FIRST_LBA"])
    efi_last = int(cfg["QCOM_MACOS_EFI_LAST_LBA"])
    ud_first = int(cfg["QCOM_MACOS_USERDATA_FIRST_LBA"])
    ud_last = int(cfg["QCOM_MACOS_USERDATA_LAST_LBA"])
    bootlog_blocks = int(cfg["QCOM_MACOS_BOOTLOG_BLOCKS"])
    earlylog_lba = int(cfg["QCOM_MACOS_EARLYLOG_START_LBA"])

    if not args.esp_image.is_file():
        raise SystemExit(f"missing esp image: {args.esp_image}")
    if not args.userdata_image.is_file():
        raise SystemExit(f"missing userdata image: {args.userdata_image}")

    if bool(args.data_image) != native:
        raise ValueError("Only the native APFS release requires --data-image")
    persistent = native or cfg.get("QCOM_MACOS_WANT_DATA_RAMDISK") == "1"
    inputs = [args.esp_image, args.userdata_image]
    receipt = args.esp_image.with_suffix(".json")
    if args.usb_fastboot or persistent:
        inputs.append(receipt)
    if native:
        if any(not stat.S_ISREG(path.lstat().st_mode) for path in (args.esp_image, receipt)):
            raise ValueError("Expected a regular ESP image and receipt")
        inputs.append(args.data_image)
    before = {path: file_revision(path) for path in inputs}
    esp_bytes = args.esp_image.stat().st_size
    ud_bytes = args.userdata_image.stat().st_size
    if esp_bytes % sector != 0 or ud_bytes % sector != 0:
        raise SystemExit("esp.img and userdata-root.img must be exact multiples of 4096 bytes")
    esp_sectors = esp_bytes // sector
    ud_img_sectors = ud_bytes // sector
    if esp_sectors != (efi_last - efi_first + 1):
        raise SystemExit(f"esp.img sector count {esp_sectors} != GPT efi partition {efi_last - efi_first + 1}")
    if native and ud_img_sectors != FULL.root_blocks:
        raise SystemExit("SHNGROOT size differs from the dedicated GPT system slot")
    if not native and ud_img_sectors > (ud_last - ud_first + 1 - 1024 - bootlog_blocks - 65536):
        raise SystemExit("userdata-root.img exceeds safe userdata capacity (must keep guard + export + BootLog)")

    if args.usb_host and not resident:
        raise SystemExit("USB host requires a standalone graphics image")
    if resident and (not persistent or cfg["QCOM_MACOS_BOOT_MODE"] != "auto" or sector != 4096):
        raise SystemExit("Resident graphics require auto boot, persistent Data and 4096-byte UFS sectors")
    esp_sha = None
    if args.usb_fastboot or persistent:
        meta = json.loads(receipt.read_bytes(), object_pairs_hook=unique_object)
        if not isinstance(meta, dict):
            raise ValueError("Expected an ESP receipt object")
        esp_sha = meta.get("sha256")
        if not native and (meta.get("usb_fastboot") is not args.usb_fastboot or esp_sha != sha256_file(args.esp_image)):
            raise SystemExit("Rebuild the matching ESP before bundling")
    if native:
        auto = validate_esp_receipt(args.esp_image, meta, size=esp_bytes, usb_fastboot=args.usb_fastboot)
        if auto != (cfg["QCOM_MACOS_TARGET_NAME"] == board_config.RESIDENT_NAME):
            raise SystemExit("ESP storage transport does not match the selected Adreno target")
        validate_adreno_esp(args.esp_image, meta, usb_host=args.usb_host, dpu_mode=args.dpu, video=args.video)
        if auto:
            read_start(args.esp_image, "auto")
        with args.userdata_image.open("rb") as image:
            root = image.read(BLOCK)
        if root[:8] != b"SHNGROOT" or root[24:56] != b"OS".ljust(32, b"\0"):
            raise SystemExit("Expected the first SHNGROOT window to hold the macOS image")
        data = dict(meta["storage"], os_sha256=root[80:112].hex(), **FULL.store())
    elif persistent:
        if (profile == "cpu-metal") != ("cpu_graphics" in meta) or "native_graphics" in meta:
            raise SystemExit("Rebuild the ESP for the selected Data and graphics profile")
        if resident:
            if (meta.get("boot_mode") != "auto" or meta.get("flag_file") != "AUTO_BOOT.FLAG"
                    or meta.get("fat_bps") != 512 or meta.get("has_data_ramdisk") is not True):
                raise SystemExit("Resident EFI boot mode, FAT geometry or Data backend mismatch")
            resident_package_policy.validate_boot_args(meta["cpu_graphics"]["boot_args"], usb_host=args.usb_host)
        data = meta.get("storage", {})
        if data.get("data_pages") != 2621440 or data.get("log_reserve_mib") != 1024:
            raise SystemExit("Rebuild the M3b ESP with the fixed Data layout")
        pages = data["data_pages"]
        first = ud_last + 1 - data["log_reserve_mib"] * 256 - pages - (pages + 32767) // 32768 - 1
        if first != 28362415 or ud_first + ud_img_sectors + 1024 > first:
            raise SystemExit("M3b persistent Data window moved or overlaps the root image")
        data = dict(data, store_first_lba=first)
    if native:
        args.copy_userdata = True
        plan_files = write_install_files(staged, args.data_image)
    else:
        gpt_main, gpt_backup = build_gpt_4k(total_sectors, efi_first, efi_last, ud_first, ud_last)
        (staged / "gpt_main0.bin").write_bytes(gpt_main)
        (staged / "gpt_backup0.bin").write_bytes(gpt_backup)
        (staged / "zero_4k.bin").write_bytes(bytes(sector))
        write_rawprogram_and_patch(staged, sector, total_sectors, efi_first, esp_sectors,
                                   ud_first, ud_img_sectors, bootlog_blocks, earlylog_lba)
        for fname, content in (("flash-edl.sh", FLASH_EDL_SH), ("flash-fastboot.sh", FLASH_FASTBOOT_SH)):
            fp = staged / fname
            fp.write_text(content, encoding="utf-8")
            fp.chmod(0o755)
        plan_files = ("gpt_main0.bin", "gpt_backup0.bin", "zero_4k.bin", "rawprogram0.xml", "patch0.xml",
                      "flash-edl.sh", "flash-fastboot.sh")

    esp_dst = staged / "esp.img"
    shutil.copyfile(args.esp_image, esp_dst)
    esp_digest = sha256_file(esp_dst)
    if esp_dst.stat().st_size != esp_bytes or (esp_sha is not None and esp_digest != esp_sha):
        raise SystemExit("ESP changed during packaging")
    shutil.copyfile(PROJECT / "third_party/lz4/lib/LICENSE", staged / "LICENSE.lz4")

    ud_dst = staged / "userdata-root.img"
    if args.copy_userdata:
        if sys.platform == "darwin":
            # On APFS a copy-on-write clone is a standalone file even
            # when there is less than one system image of free space.
            subprocess.run(["cp", "-c", args.userdata_image.resolve(), ud_dst], check=True)
        else:
            shutil.copyfile(args.userdata_image, ud_dst)
        userdata = ud_dst
    else:
        # Only the final directory gives this portable link its correct depth.
        userdata = args.userdata_image.resolve(strict=True)
        relative = os.path.relpath(userdata, args.out_dir.resolve())
        if relative == ud_dst.name:
            raise ValueError("The userdata link would point to itself")
        ud_dst.symlink_to(relative)
    if userdata.stat().st_size != ud_bytes:
        raise SystemExit("Userdata image changed during packaging")

    hashes = {"LICENSE.lz4": sha256_file(staged / "LICENSE.lz4"), "esp.img": esp_digest}
    for fname in plan_files:
        hashes[fname] = sha256_file(staged / fname)
    if native and any(hashes[name] != pin for name, pin in TOOL_PINS.items()):
        raise SystemExit("Installer inputs changed during packaging")
    hashes["userdata-root.img"] = sha256_file(userdata)

    sums_lines = [f"{hashes[k]}  {k}" for k in sorted(hashes)]
    write_receipt(staged / "SHA256SUMS", "\n".join(sums_lines) + "\n")

    info = {
        "target": release_target(cfg, usb_host=args.usb_host, usb_fastboot=args.usb_fastboot,
                                 dpu_mode=args.dpu, video=args.video),
        "usb_fastboot": args.usb_fastboot,
        "layout": layout,
        "boot_mode": cfg["QCOM_MACOS_BOOT_MODE"],
        "boot_profile": cfg["QCOM_MACOS_BOOT_PROFILE"],
        "lun": 0,
        "sector_size": sector,
        "total_sectors": total_sectors,
        "partitions": [
            {"label": "efi", "first_lba": efi_first, "last_lba": efi_last, "sectors": esp_sectors},
            {"label": "userdata", "first_lba": ud_first, "last_lba": ud_last, "image_sectors": ud_img_sectors},
        ],
        "userdata_linked": not args.copy_userdata,
        "sha256": hashes,
    }
    if persistent:
        info["storage"] = data
    if native:
        info.update(layout_version=LAYOUT_VERSION, partitions=FULL.partitions(), native_graphics=meta["native_graphics"])
    elif resident:
        info["cpu_graphics"] = meta["cpu_graphics"]
    write_receipt(staged / "build-info.json", json.dumps(info, indent=2) + "\n")
    if native and args.usb_host and args.usb_fastboot and args.dpu == 3 and args.video:
        # The production verifier has a fixed profile. Other EDL variants have
        # their own geometry and may intentionally use a relative userdata link.
        sys.path.insert(0, str(PROJECT / "scripts/50-verify"))
        importlib.import_module("verify-resident-release").verify_release(staged)
    for path, revision in before.items():
        current = file_revision(path)
        if revision != current:
            fields = ("device", "inode", "size", "mtime", "ctime")
            changed = ", ".join(key for key, old, new in zip(fields, revision, current) if old != new)
            raise SystemExit(f"Input changed during packaging: {path} ({changed})")
    return f"lun=0, sector=4096, efi={efi_first}..{efi_last}, userdata={ud_first}..{ud_last}"


if __name__ == "__main__":
    raise SystemExit(main())
