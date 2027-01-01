#!/usr/bin/env python3
"""从正式离线盘的写时复制副本冷启，验证 J3 安装、重启发布和整分区 EFI 修复。

TMPDIR 需支持与发布盘同卷的文件克隆，并能容纳一块完整的虚拟 NVMe。
由宿主在 RAM 交接和下一次冷启之间写入已验证的空白 APFS 和 READY 回执。
"""
import argparse
from contextlib import chdir
import ctypes
from dataclasses import replace
from hashlib import sha256
import importlib
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import tempfile

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "lib")]
provision = importlib.import_module("verify-qemu-provision")
recovery = provision.recovery
from apfs_partition import HEADER as SPARSE_HEADER, validate_superblock
from mk_esp_image import run_mtools
from nvme_install import _data_runs, _digest, _open_input, _revision
from nvme_layout import NvmeLayout
from recovery_media import BOOT_BYTES, CHUNK, HEADER, INDEX_BYTES, LOADER, RUNTIME_ENTRY, RUNTIME_FILES, SYSTEM_BYTES
from recovery_usb import open_release
from ufs_layout import ALIGN, BLOCK, EARLY_LOG, FULL

EFI = provision.EFI_START
SYSTEM = FULL.system_first * BLOCK
DATA = FULL.store_first * BLOCK
TXN = DATA - BLOCK
ZERO = bytes(CHUNK)
ZERO_HASH = sha256(ZERO).digest()


def progress(message):
    print(f"[qemu-release] {message}", flush=True)


def clone_image(source, image):
    """Require copy-on-write. A byte copy would consume the space for J3."""
    if sys.platform == "darwin":
        clone = ctypes.CDLL(None, use_errno=True).clonefile
        clone.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32)
        if clone(os.fsencode(source), os.fsencode(image), 0):
            error = ctypes.get_errno()
            raise OSError(error, f"clonefile: {os.strerror(error)}. Set TMPDIR on the release APFS volume")
    else:
        subprocess.run(["cp", "--reflink=always", source, image], check=True)
    if image.samefile(source) or image.stat().st_size != source.stat().st_size:
        raise ValueError("Invalid Recovery clone")
    image.chmod(0o600)


def mock_driver(work, runtime):
    clang, linker = subprocess.check_output(
        ["bash", "-ec", 'source "$1"\ndetect_llvm_clang\ndetect_lld_link',
         "bash", HERE.parent / "lib/common.sh"], text=True).splitlines()
    source = HERE.parents[1] / "firmware/recovery/test_release_driver.c"
    sizes = ",".join(str(runtime[name]["bytes"]) for name in RUNTIME_FILES[1:])
    subprocess.run([clang, "--target=aarch64-unknown-windows", "-ffreestanding", "-fno-stack-protector",
                    "-fno-builtin", "-fshort-wchar", "-O2", "-Wall", "-Wextra", "-Werror",
                    f"-DQ8B_RELEASE_SIZES={sizes}", "-c", source, "-o", "driver.obj"], cwd=work, check=True)
    subprocess.run([linker, "/subsystem:efi_boot_service_driver", "/entry:efi_main", "/nodefaultlib",
                    "/opt:ref", "/timestamp:0", "/out:DARWIN.EFI", "driver.obj"], cwd=work, check=True)
    return (work / "DARWIN.EFI").read_bytes()


def test_media(work, loader, release):
    metadata = release.metadata
    if metadata["kind"] != "install" or metadata["data_mode"] != "on-board":
        raise ValueError("Expected an on-board APFS install release")
    image = work / "install.img"
    clone_image(Path(release.image.name), image)
    release.check()
    driver = mock_driver(work, metadata["runtime"]["files"])
    offsets = metadata["offsets"]
    fd = release.image.fileno()
    index = bytearray(os.pread(fd, RUNTIME_ENTRY.size * len(RUNTIME_FILES), offsets["RUNTIME/FILES.IDX"]))
    RUNTIME_ENTRY.pack_into(index, 0, len(driver), sha256(driver).digest())
    header = HEADER.unpack(os.pread(fd, HEADER.size, offsets["Q8B/MEDIA.BIN"]))
    prefix = HEADER.pack(*header[:-1], sha256(index).digest())
    slot_pin = bytes.fromhex(metadata["pins"]["Q8B/SLOTS.IDX"]) if header[0] == b"Q8BMED02" else b""
    # The emulation loader can outgrow the production FAT chain. Let mtools
    # resize the two EFI files and follow the directory for every readback.
    device = f"{image}@@{metadata['esp_offset']}"
    patches = {"RUNTIME/DARWIN.EFI": driver, LOADER: loader, "RUNTIME/FILES.IDX": index,
               "Q8B/MEDIA.BIN": prefix + sha256(prefix + slot_pin).digest()}
    for name, payload in patches.items():
        run_mtools(["mcopy", "-o", "-i", device, "-", "::/" + name], payload)
    for name, payload in patches.items():
        if run_mtools(["mcopy", "-i", device, "::/" + name, "-"], binary=True) != payload:
            raise ValueError(f"Recovery clone readback failed: {name}")
    image.chmod(0o400)
    return image


def target_layout(data, revision):
    with _open_input(data, revision) as source:
        raw = source.read(SPARSE_HEADER.size)
    if len(raw) != SPARSE_HEADER.size:
        raise ValueError("Truncated APFS sparse header")
    pages = SPARSE_HEADER.unpack(raw)[6]
    if not pages or pages % ALIGN:
        raise ValueError("Data must fill a whole number of MiB")
    blocks = FULL.store_first + pages + FULL.log_blocks + ALIGN
    layout = NvmeLayout(512, blocks * (BLOCK // 512))
    runs = _data_runs(data, layout.data_pages, revision[2])
    return layout, runs


def check_digest(disk, start, length, expected, name):
    disk.seek(start)
    if _digest(disk, length) != expected:
        raise ValueError(f"{name} SHA-256 mismatch at {start} ({length} bytes)")


def simulate_ram(path, prepared, data, revision, runs):
    """Expand only RAW extents, accounting for every skipped zero in the host hash."""
    layout = prepared.layout
    digest = sha256()
    with path.open("r+b") as disk, _open_input(data, revision) as source:
        cursor = 0
        # A final empty extent includes the trailing sparse hole in the digest.
        for first, count, offset in [*runs, (layout.data_pages, 0, 0)]:
            start = first * BLOCK
            for pos in range(cursor, start, CHUNK):
                digest.update(ZERO[:min(CHUNK, start - pos)])
            source.seek(offset)
            disk.seek(DATA + start)
            _digest(source, count * BLOCK, output=disk, aggregate=digest)
            cursor = start + count * BLOCK
        disk.flush()
        os.fsync(disk.fileno())
        check_digest(disk, DATA, layout.data_bytes, digest.hexdigest(), "APFS Data")
        nxsb = os.pread(disk.fileno(), BLOCK, DATA)
        validate_superblock(nxsb, layout.data_pages)
    ready = replace(prepared, phase=2, nxsb=sha256(nxsb).digest())
    with path.open("r+b") as disk:
        disk.seek(TXN)
        disk.write(ready.page())
        disk.flush()
        os.fsync(disk.fileno())
    provision.readback(path, TXN, ready.page())
    progress(f"READY attempt={ready.attempt} Data={layout.data_bytes} SHA-256={digest.hexdigest()}")
    return digest.hexdigest()


def check_disk(path, layout, metadata, *, prepared=None, data_sha=None):
    primary, backup = layout.gpt()
    end = layout.sector_count * layout.sector_size
    with path.open("rb") as disk:
        fd = disk.fileno()
        if os.fstat(fd).st_size != end:
            raise ValueError("NVMe size changed")
        if prepared:
            provision.readback(path, 0, prepared.primary)
            provision.readback(path, end - len(backup), prepared.backup)
            provision.readback(path, TXN, prepared.page())
            recovery.check_zero(disk, EFI, SYSTEM)
            recovery.check_zero(disk, DATA, layout.log_first * BLOCK)
        else:
            layout.validate_gpt(os.pread(fd, len(primary), 0), os.pread(fd, len(backup), end - len(backup)))
            provision.readback(path, TXN, bytes(BLOCK))
            check_digest(disk, EFI, BOOT_BYTES, metadata["boot_sha256"], "EFI")
            check_digest(disk, DATA, layout.data_bytes, data_sha, "APFS Data")
        check_digest(disk, SYSTEM, SYSTEM_BYTES, metadata["system_sha256"], "System")
        # Both log heads, the guard and all other unused bytes must be zero.
        recovery.check_zero(disk, len(primary), EFI)
        recovery.check_zero(disk, SYSTEM + SYSTEM_BYTES, TXN)
        recovery.check_zero(disk, layout.log_first * BLOCK, end - len(backup))


def verify(work, bios, loader, release, data, revision, layout, runs):
    image = test_media(work, loader, release)
    path = work / "ssd.img"
    target = [(path, layout)]
    end = layout.sector_size * layout.sector_count
    metadata = release.metadata
    offsets = metadata["offsets"]
    fd = release.image.fileno()
    system_index = os.pread(fd, INDEX_BYTES, offsets["Q8B/SYSTEM.IDX"])
    boot_index = os.pread(fd, BOOT_BYTES // CHUNK * 32, offsets["Q8B/BOOT.IDX"])
    if len(system_index) != INDEX_BYTES or len(boot_index) != BOOT_BYTES // CHUNK * 32:
        raise ValueError("Truncated release indexes")
    boot_writes = sum(CHUNK for i in range(0, len(boot_index), 32) if boot_index[i:i + 32] != ZERO_HASH)
    if not boot_writes:
        raise ValueError("Empty EFI image")
    primary, backup = layout.gpt()
    old_primary, old_backup = b"P" * len(primary), b"Q" * len(backup)
    recovery.sparse(path, end)
    provision.write(path, 0, old_primary)
    provision.write(path, end - len(backup), old_backup)
    # write_checked skips identical ranges. Dirty every all-zero System chunk
    # so a loader built with the zero-fixture shortcut cannot pass this test.
    with path.open("r+b") as disk:
        for i, pos in enumerate(range(0, SYSTEM_BYTES, CHUNK)):
            length = min(CHUNK, SYSTEM_BYTES - pos)
            empty = ZERO_HASH if length == CHUNK else sha256(ZERO[:length]).digest()
            if system_index[i * 32:i * 32 + 32] == empty:
                disk.seek(SYSTEM + pos)
                disk.write(b"!")
        for pos in (EFI, EARLY_LOG * BLOCK, TXN, layout.log_first * BLOCK,
                    *range(DATA, DATA + layout.data_bytes, CHUNK)):
            disk.seek(pos)
            disk.write(b"!")

    writes = SYSTEM_BYTES + layout.data_bytes + 4 * BLOCK
    progress(f"Install {INDEX_BYTES // 32} System chunks, {layout.data_bytes} Data bytes")
    with recovery.boot(work, bios, image, target) as ui:
        screen = ui.menu(recovery.BLANK_DISK, "Offline FAT (on-board APFS)")
        if f"{layout.sector_count} sectors x {layout.sector_size} B" not in screen:
            raise ValueError("Wrong J3 geometry")
        ui.install()
        ui.expect("Recovery: installing System", timeout=7200)
        progress("Source verified, writing System")
        attempt = provision.handoff(ui, lab=False, writes=writes)
    prepared = provision.Receipt(layout, attempt, old_primary, old_backup,
                                 sha256(system_index).digest(), sha256(boot_index).digest())
    check_disk(path, layout, metadata, prepared=prepared)
    progress(f"PREPARED attempt={attempt} writes={writes} System SHA-256={metadata['system_sha256']}")
    data_sha = simulate_ram(path, prepared, data, revision, runs)

    writes = boot_writes + len(primary) + len(backup) + BLOCK
    with recovery.boot(work, bios, image, target) as ui:
        ui.menu(provision.PENDING, "Data ready")
        provision.confirm(ui, 8, "FINISH")
        ui.result(writes=writes)
    check_disk(path, layout, metadata, data_sha=data_sha)
    progress(f"FINISH writes={writes} GPTs verified, receipt cleared, EFI SHA-256={metadata['boot_sha256']}")

    with path.open("r+b") as disk:
        disk.seek(EFI)
        for _ in range(0, BOOT_BYTES, CHUNK):
            disk.write(ZERO)
        disk.flush()
        recovery.check_zero(disk, EFI, SYSTEM)
    progress(f"Erased all {BOOT_BYTES} EFI bytes, starting repair")
    with recovery.boot(work, bios, image, target) as ui:
        ui.menu(provision.INSTALLED, "Q8B installation detected")
        ui.repair()
        ui.result(writes=boot_writes)
    check_disk(path, layout, metadata, data_sha=data_sha)
    release.check()
    progress(f"PASS repair writes={boot_writes}, full EFI restored, System and APFS Data retained")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("recovery", type=Path, help="Q8BRecoveryTest.efi built with Q8B_RECOVERY_FULL_TEST=1")
    parser.add_argument("release", type=Path, help="Directory containing Q8B-Recovery.img and both receipts")
    parser.add_argument("data", type=Path, help="Validated blank macos-data.simg (e.g. 513 MiB expanded)")
    args = parser.parse_args()
    loader_revision = _revision(args.recovery)
    if not 0 < loader_revision[2] <= CHUNK:
        parser.error("Expected a Recovery test application")
    with _open_input(args.recovery, loader_revision) as stream:
        loader = stream.read()
    if ZERO_HASH in loader:
        parser.error("Q8B_RECOVERY_ZERO_FIXTURE detected. Rebuild with Q8B_RECOVERY_FULL_TEST=1")
    data = args.data.resolve(strict=True)
    revision = _revision(data)
    layout, runs = target_layout(data, revision)
    bios = importlib.import_module("verify-qemu-boot-health").detect_edk2()
    bios = str(Path(bios).resolve(strict=True))
    directory = args.release.resolve(strict=True)
    # Keep the shared harness's QMP socket name short even with a long TMPDIR.
    with tempfile.TemporaryDirectory(prefix="q8b-release-") as folder, chdir(folder):
        os.environ["TMPDIR"] = folder
        os.environ["Q8B_RECOVERY_FULL_TEST"] = "1"
        required = layout.sector_count * layout.sector_size + (64 << 20)
        if shutil.disk_usage(folder).free < required:
            raise OSError(f"Need {required} free bytes for J3 and QEMU variables")
        progress("Checking release receipts, GPT, FAT and all payloads")
        with open_release(directory) as release:
            verify(Path("."), bios, loader, release, data, revision, layout, runs)


if __name__ == "__main__":
    signal.signal(signal.SIGTERM, signal.default_int_handler)
    main()
