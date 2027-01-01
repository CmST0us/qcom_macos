#!/usr/bin/env python3
"""在临时稀疏文件中演练独立包安装、回读与 EFI 启动载荷恢复。"""
import argparse
from contextlib import contextmanager
import hashlib
import importlib
from io import BytesIO
import os
from pathlib import Path
import re
import shutil
import stat
import struct
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

TOP = Path(__file__).resolve().parents[2]
BUILD = TOP / "build"
sys.path[:0] = [str(TOP / "scripts/lib"), str(TOP / "scripts/40-deploy")]
from apfs_partition import validate_superblock  # noqa: E402
from mk_edl_bundle import build_gpt_4k, crc32, write_rawprogram_and_patch  # noqa: E402
from mk_esp_image import run_mtools  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import DATA_IMAGE, LAYOUT_VERSION, NO_PATCH  # noqa: E402

flash = importlib.import_module("install-ufs")

# Standalone 26C5035r, LUN 0. Only the tests substitute a smaller layout.
BLOCK = 4096
TOTAL = 31_246_336
EFI_FIRST = 256
USER_FIRST = 131_328
ROOT_BLOCKS = 4_297_728
EARLY_LOG = 16
BOOT_LOG_BLOCKS = 8192
LOADER = "::/EFI/BOOT/BOOTAA64.EFI"


def esp_bytes():
    return (USER_FIRST - EFI_FIRST) * BLOCK


def log_heads():
    return EARLY_LOG, TOTAL - 256 - BOOT_LOG_BLOCKS


@contextmanager
def release_file(path, size=None):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError(f"Expected regular release file: {path.name}")
    if size is not None and info.st_size != size:
        raise ValueError(f"Unexpected size for {path.name}")
    with open(path, "rb", opener=lambda name, flags: os.open(name, flags | os.O_NOFOLLOW)) as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError(f"Release input changed: {path.name}")
        yield stream


def image_hashes(release):
    with release_file(release / "SHA256SUMS") as stream:
        data = stream.read(16385)
    if len(data) > 16384:
        raise ValueError("Oversized SHA256SUMS")
    hashes = {}
    for line in data.decode("ascii").splitlines():
        digest, _, name = line.partition("  ")
        if not name or name in hashes or not re.fullmatch("[0-9a-f]{64}", digest):
            raise ValueError("Invalid SHA256SUMS")
        hashes[name] = digest
    if not {"esp.img", "userdata-root.img"} <= hashes.keys():
        raise ValueError("Missing image hashes")
    return hashes


def checked_plan(release, work, *, full=False):
    if full:
        for name, expected in (("rawprogram0.xml", FULL.xml(first_install=False)),
                               ("rawprogram-install.xml", FULL.xml(first_install=True)), ("patch0.xml", NO_PATCH)):
            with release_file(release / name, len(expected)) as stream:
                if stream.read() != expected:
                    raise ValueError(f"Unexpected production plan in {name}")
        return [node.attrib for node in ET.fromstring(FULL.xml(first_install=True))], []

    # The packager is the allowlist for all six programs and fifteen patches,
    # including order, LUN, filenames, offsets and the exact CRC expressions.
    write_rawprogram_and_patch(work, BLOCK, TOTAL, EFI_FIRST, USER_FIRST - EFI_FIRST,
                               USER_FIRST, ROOT_BLOCKS, BOOT_LOG_BLOCKS, EARLY_LOG)
    plans = []
    for name, count in (("rawprogram0.xml", 6), ("patch0.xml", 15)):
        expected = (work / name).read_bytes()
        with release_file(release / name, len(expected)) as stream:
            xml = stream.read(len(expected) + 1)
        if xml != expected:
            raise ValueError(f"Unexpected standalone plan in {name}")
        operations = [node.attrib for node in ET.fromstring(xml)]
        if len(operations) != count or any(op.get("physical_partition_number") != "0"
                                           or op.get("SECTOR_SIZE_IN_BYTES") != str(BLOCK) for op in operations):
            raise ValueError(f"Expected {count} LUN 0 operations in {name}")
        plans.append(operations)
    return plans


def read_exact(stream, size):
    data = stream.read(size)
    if len(data) != size:
        raise ValueError(f"Short read at byte {stream.tell() - len(data)}")
    return data


def chunks(stream, offset, size):
    stream.seek(offset)
    while size:
        chunk = read_exact(stream, min(size, 4 << 20))
        yield chunk
        size -= len(chunk)


def copy_region(source, offset, size, target, start):
    target.seek(start)
    for chunk in chunks(source, offset, size):
        target.write(chunk)
    target.flush()


def sha256(stream, offset, size):
    digest = hashlib.sha256()
    for chunk in chunks(stream, offset, size):
        digest.update(chunk)
    return digest.hexdigest()


def sector(value):
    if value.startswith("NUM_DISK_SECTORS-"):
        return TOTAL - int(value.removeprefix("NUM_DISK_SECTORS-").removesuffix("."))
    return int(value)


def apply_patch(stream, patch):
    expression = patch["value"]
    crc = re.fullmatch(r"CRC32\(([^,]+),([0-9]+)\)", expression)
    if crc:
        stream.seek(sector(crc[1]) * BLOCK)
        value = crc32(read_exact(stream, int(crc[2])))
    else:
        value = sector(expression)
    stream.seek(sector(patch["start_sector"]) * BLOCK + int(patch["byte_offset"]))
    stream.write(value.to_bytes(int(patch["size_in_bytes"]), "little"))


def install(disk, release, programs, patches, *, data=None):
    info = os.fstat(disk.fileno())
    if not stat.S_ISREG(info.st_mode) or info.st_size != 0 or info.st_nlink != 1:
        raise ValueError("Expected a new, unshared regular file")
    if data is None and any(program["filename"] == DATA_IMAGE for program in programs):
        data = flash.DataImage(release / DATA_IMAGE, FULL.data_pages, image_hashes(release)[DATA_IMAGE])
    if data is not None:
        data.check_source()
    # Probe sparseness before extending to the full LUN size on this filesystem.
    disk.truncate(1 << 20)
    if os.fstat(disk.fileno()).st_blocks * 512 >= (1 << 20):
        raise ValueError("The build filesystem must support sparse files")
    disk.truncate(TOTAL * BLOCK)
    # A hole would pass a zero check even if the clear were missing.
    for lba in log_heads():
        disk.seek(lba * BLOCK)
        disk.write(b"\xa5" * BLOCK)
    if data is not None:
        # Simulate a used disk. Only RAW extents may replace these marks.
        for block in (0, 1, FULL.data_pages // 2, FULL.data_pages - 1):
            disk.seek((FULL.store_first + block) * BLOCK)
            disk.write(hashlib.sha256(struct.pack("<Q", block)).digest() * (BLOCK // 32))
    for program in programs:
        name = program["filename"]
        start = sector(program["start_sector"]) * BLOCK
        size = int(program["num_partition_sectors"]) * BLOCK
        if name == DATA_IMAGE:
            if data.blocks != FULL.data_pages or (start, size) != (FULL.store_first * BLOCK, FULL.data_bytes):
                raise ValueError("Invalid APFS installation range")
            for first, payload in data.writes():
                offset = start + first * BLOCK
                disk.seek(offset)
                disk.write(payload)
                disk.flush()
                disk.seek(offset)
                if read_exact(disk, len(payload)) != payload:
                    raise ValueError(f"APFS Data readback failed at block {first}")
            continue
        with release_file(release / name, size) as source:
            if name in ("gpt_main0.bin", "gpt_backup0.bin"):
                # File-relative patches precede programming. Never patch the release.
                source = BytesIO(read_exact(source, size))
                for patch in patches:
                    if patch["filename"] == name:
                        apply_patch(source, patch)
            copy_region(source, 0, size, disk, start)
    for patch in patches:
        if patch["filename"] == "DISK":
            apply_patch(disk, patch)


def verify_gpt(disk, *, full=False):
    if full:
        primary, backup = FULL.gpt()
    else:
        primary, backup = build_gpt_4k(TOTAL, EFI_FIRST, USER_FIRST - 1, USER_FIRST, TOTAL - 257)
    for label, start, expected, header_lba, table_lba in (
            ("PrimaryGPT", 0, primary, 1, 2), ("BackupGPT", TOTAL - 5, backup, 4, 0)):
        disk.seek(start * BLOCK)
        actual = read_exact(disk, len(expected))
        header = actual[header_lba * BLOCK:header_lba * BLOCK + 92]
        table = actual[table_lba * BLOCK:(table_lba + 4) * BLOCK]
        if crc32(header[:16] + bytes(4) + header[20:]) != struct.unpack_from("<I", header, 16)[0]:
            raise ValueError(f"{label} header CRC32 mismatch")
        if crc32(table) != struct.unpack_from("<I", header, 88)[0]:
            raise ValueError(f"{label} entries CRC32 mismatch")
        # Also bind the protective MBR, reciprocal LBAs, GUIDs, names and all unused entries.
        if actual != expected:
            raise ValueError(f"{label} partition layout mismatch")


def fat_read(disk, name):
    image = f"{disk.name}@@{EFI_FIRST * BLOCK}"
    return run_mtools(["mcopy", "-i", image, name, "-"], binary=True)


def boot_payload(disk):
    start = EFI_FIRST * BLOCK
    disk.seek(start)
    bpb = read_exact(disk, 512)
    bps, cluster_sectors, reserved, fats = struct.unpack_from("<HBHB", bpb, 11)
    sectors16, = struct.unpack_from("<H", bpb, 19)
    sectors32, fat_sectors = struct.unpack_from("<II", bpb, 32)
    if (bps != 512 or (sectors16 or sectors32) * bps != esp_bytes()
            or bpb[82:90] != b"FAT32   " or bpb[510:512] != b"\x55\xaa"
            or not cluster_sectors or not fat_sectors):
        raise ValueError("Unexpected FAT32 ESP geometry")
    loader = fat_read(disk, LOADER)
    if (not loader.startswith(b"MZ") or loader != fat_read(disk, "::/EFI/Q8B/Q8BStart.efi")
            or fat_read(disk, "::/EFI/Q8B/AUTO_BOOT.FLAG") != b"1"):
        raise ValueError("Invalid standalone EFI loader or auto boot flag")
    # Locate the first data byte, even if the rest of the loader is fragmented.
    chain = run_mtools(["mshowfat", "-i", f"{disk.name}@@{start}", LOADER])
    match = re.search(r"<(\d+)(?:-|>)", chain)
    if not match or int(match[1]) < 2:
        raise ValueError("Missing BOOTAA64.EFI first cluster")
    offset = (reserved + fats * fat_sectors + (int(match[1]) - 2) * cluster_sectors) * bps
    if offset + bps > esp_bytes():
        raise ValueError("BOOTAA64.EFI cluster outside ESP")
    disk.seek(start + offset)
    if read_exact(disk, min(bps, len(loader))) != loader[:bps]:
        raise ValueError("BOOTAA64.EFI first cluster mismatch")
    return start + offset, loader


def verify_system(disk, hashes):
    disk.flush()
    os.fsync(disk.fileno())
    info = os.fstat(disk.fileno())
    if info.st_size != TOTAL * BLOCK or info.st_blocks * 512 >= info.st_size:
        raise ValueError("Expected sparse LUN 0 geometry")
    full = "rawprogram-install.xml" in hashes
    verify_gpt(disk, full=full)
    nxsb = None
    if full:
        disk.seek(FULL.store_first * BLOCK)
        nxsb = read_exact(disk, BLOCK)
        validate_superblock(nxsb, FULL.data_pages)
    disk.seek(USER_FIRST * BLOCK)
    header = read_exact(disk, BLOCK)
    magic, version, count, size = struct.unpack_from("<8sIIQ", header)
    if (magic != b"SHNGROOT" or version != 2 or not 1 <= count <= 8 or size != ROOT_BLOCKS * BLOCK
            or hashlib.sha256(header[:-32]).digest() != header[-32:]):
        raise ValueError("Invalid SHNGROOT v2 manifest")
    if sha256(disk, USER_FIRST * BLOCK, size) != hashes["userdata-root.img"]:
        raise ValueError("userdata-root.img readback SHA-256 mismatch")
    return nxsb


def verify_install(disk, hashes, *, first_install=True, expected_nxsb=None):
    nxsb = verify_system(disk, hashes)
    if expected_nxsb is not None and nxsb != expected_nxsb:
        raise ValueError("APFS Data NXSB readback mismatch")
    if first_install:
        for lba in log_heads():
            disk.seek(lba * BLOCK)
            if read_exact(disk, BLOCK) != bytes(BLOCK):
                raise ValueError(f"Log head not cleared at LBA {lba}")
    if sha256(disk, EFI_FIRST * BLOCK, esp_bytes()) != hashes["esp.img"]:
        raise ValueError("esp.img readback SHA-256 mismatch")
    return boot_payload(disk)


def verify_backup(backup, digest):
    if backup.seek(0, os.SEEK_END) != esp_bytes() or sha256(backup, 0, esp_bytes()) != digest:
        raise ValueError("ESP recovery backup SHA-256 mismatch")


def recover(disk, backup, hashes):
    start = time.monotonic()
    verify_backup(backup, hashes["esp.img"])
    nxsb = verify_system(disk, hashes)
    copy_region(backup, 0, esp_bytes(), disk, EFI_FIRST * BLOCK)
    verify_install(disk, hashes, first_install=False, expected_nxsb=nxsb)
    return time.monotonic() - start


def upgrade_window(old, new):
    if old["sha256"]["esp.img"] == new["sha256"]["esp.img"]:
        raise ValueError("Expected two different ESP versions")
    for release in (old, new):
        if (release.get("layout_version") != LAYOUT_VERSION or release["partitions"] != FULL.partitions()
                or any(release["storage"].get(key) != value for key, value in FULL.store().items())):
            raise ValueError("ESP-only transition requires GPT v3 and native APFS Data geometry")
    if old["sha256"]["userdata-root.img"] != new["sha256"]["userdata-root.img"]:
        raise ValueError("ESP-only transition requires the same system image")
    return FULL.store_first * BLOCK, FULL.data_bytes


def exercise_upgrade(disk, backup, candidate, old, new):
    first, size = upgrade_window(old, new)
    verify_system(disk, old["sha256"])
    expected = sha256(disk, first, size)

    def check_data(stage):
        if sha256(disk, first, size) != expected:
            raise ValueError(f"Data changed during {stage}")
        print(f"[Rehearsal] {stage} Data bytes={size} sha256={expected}")

    old_hashes, new_hashes = old["sha256"], new["sha256"]
    with release_file(candidate / "esp.img", esp_bytes()) as update:
        verify_backup(update, new_hashes["esp.img"])
        # Stop after the first changed extent. Require a genuinely mixed disk,
        # including when the tail of the FAT volume is identical in both builds.
        origin = EFI_FIRST * BLOCK
        for chunk in chunks(update, 0, esp_bytes()):
            offset = update.tell() - len(chunk)
            backup.seek(offset)
            prior = read_exact(backup, len(chunk))
            if chunk != prior:
                end = next(i for i in range(BLOCK, len(chunk) + 1, BLOCK)
                           if chunk[i - BLOCK:i] != prior[i - BLOCK:i])
                copy_region(update, 0, offset + end, disk, origin)
                break
        disk.flush()
        os.fsync(disk.fileno())
        partial = sha256(disk, origin, esp_bytes())
        if partial in (old_hashes["esp.img"], new_hashes["esp.img"]):
            raise ValueError("Could not produce an interrupted ESP transition")
        check_data("interrupted A -> B")
        recover(disk, backup, old_hashes)
        check_data("restored A")
        recover(disk, update, new_hashes)
        check_data("installed B")
        recover(disk, backup, old_hashes)
        check_data("rolled back A")
    print("[Rehearsal] PASS interrupted write recovery and A -> B -> A on a private sparse disk")


def rehearse(release, baseline=None):
    if baseline is not None:
        verify = importlib.import_module("verify-resident-release").verify_release
        old, _ = verify(baseline)
        new, _ = verify(release)
        upgrade_window(old, new)
        candidate, release = release, baseline
    if not stat.S_ISDIR(release.lstat().st_mode):
        raise ValueError("Expected a release directory")
    hashes = image_hashes(release)
    if baseline is not None and hashes != old["sha256"]:
        raise ValueError("Baseline changed after verification")
    BUILD.mkdir(exist_ok=True)
    if not stat.S_ISDIR(BUILD.lstat().st_mode):
        raise ValueError("Expected a local build directory")
    with tempfile.TemporaryDirectory(prefix="rehearse-install-", dir=BUILD) as temp:
        work = Path(temp)
        full = "rawprogram-install.xml" in hashes
        if full != (DATA_IMAGE in hashes):
            raise ValueError("Production installation requires a native APFS sparse image")
        programs, patches = checked_plan(release, work, full=full)
        data = flash.DataImage(release / DATA_IMAGE, FULL.data_pages, hashes[DATA_IMAGE]) if full else None
        # DONT_CARE occupies no space on the rehearsal disk.
        programmed = sum(int(p["num_partition_sectors"]) for p in programs if p["filename"] != DATA_IMAGE)
        if data is not None:
            programmed += sum(count for _, count, _ in data.raw)
        required = programmed * BLOCK + esp_bytes() + (64 << 20)
        if shutil.disk_usage(work).free < required:
            raise ValueError(f"Insufficient build space, need {required} bytes")
        for tool in ("mcopy", "mshowfat"):
            if not shutil.which(tool):
                raise ValueError(f"Missing mtools program: {tool}")
        with (work / "lun0.img").open("x+b") as disk, (work / "esp.backup").open("x+b") as backup:
            install(disk, release, programs, patches, data=data)
            offset, loader = verify_install(disk, hashes, expected_nxsb=data.nxsb if data else None)
            print(f"[rehearse-install] sparse LUN 0 {TOTAL} x {BLOCK}, {len(programs)} programs, "
                  f"{len(patches)} patches, both GPT CRCs and partition maps verified")
            print(f"[rehearse-install] log heads {log_heads()} cleared, FAT32 ESP and SHNGROOT SHA-256 verified")
            if data:
                print(f"[rehearse-install] native APFS Data {FULL.data_bytes} bytes, RAW extents and NXSB verified")
            copy_region(disk, EFI_FIRST * BLOCK, esp_bytes(), backup, 0)
            os.fsync(backup.fileno())
            verify_backup(backup, hashes["esp.img"])
            disk.seek(offset)
            damage = bytes([loader[0] ^ 1])
            disk.write(damage)
            disk.flush()
            if (fat_read(disk, LOADER) != damage + loader[1:]
                    or sha256(disk, EFI_FIRST * BLOCK, esp_bytes()) == hashes["esp.img"]):
                raise ValueError("Failed to detect a single-bit BOOTAA64.EFI fault")
            print(f"[rehearse-install] BOOTAA64.EFI fault detected at byte {offset}, ESP SHA-256 changed")
            elapsed = recover(disk, backup, hashes)
            if baseline is not None:
                exercise_upgrade(disk, backup, candidate, old, new)
    print(f"[rehearse-install] PASS restored verified ESP backup and rechecked disk in {elapsed:.3f}s")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--release", type=Path, required=True, metavar="DIR")
    parser.add_argument("--baseline", type=Path, metavar="DIR", help="在同一虚拟盘演练 ESP 升级、中断与回退")
    args = parser.parse_args(argv)
    try:
        rehearse(args.release, args.baseline)
    except (ValueError, RuntimeError, OSError, KeyError, TypeError, SystemExit) as exc:
        print(f"[rehearse-install] FAIL  {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
