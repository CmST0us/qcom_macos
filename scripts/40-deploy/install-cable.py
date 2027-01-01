"""Provision the selected Q8B via Firehose or RAM Fastboot, then stream System over USB."""
import argparse
import gzip
import hashlib
import mmap
import os
from pathlib import Path
import runpy
import secrets
import shutil
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from cable_edl import bootstrap
from cable_fastboot import COUNT, ESP_COUNT, publish_esp, start_ram, transfer
from mk_edl_bundle import read_efi_file
from mk_esp_image import run_mtools
from nvme_install import _check_inputs, _revision
from recovery_media import INDEX_BYTES, SYSTEM_INDEX_SHA256
from ram_boot import check_application


def prepare(esp, recovery, system, work, ram_efi=None):
    # The reset application already embeds the release's entire System index.
    # Extract it once instead of reading the 17.6 GB image before streaming.
    inputs = {recovery: _revision(recovery)}
    if ram_efi is not None:
        inputs[ram_efi] = _revision(ram_efi)
        check_application(ram_efi)
    with recovery.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as app:
        marker = b"Q8BCableIndexV01"
        start = app.find(marker)
        if start < 0 or app.find("CABLE.RDY".encode("utf-16le")) < 0:
            raise ValueError("Rebuild cable-release with cable Recovery support")
        start += len(marker)
        table = app[start:start + INDEX_BYTES]
        if hashlib.sha256(table).hexdigest() != SYSTEM_INDEX_SHA256:
            raise ValueError("Recovery has an incompatible System index")
    verify = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))["verify_media"]
    inputs.update(verify(system, esp, full_hash=False))
    if "CABLE.IDX".encode("utf-16le") not in read_efi_file(esp, "BOOT/BOOTAA64.EFI"):
        raise ValueError("Rebuild cable-release with cable Q8BStart support")
    if b"Q8B-CABLE-2" not in gzip.decompress(read_efi_file(esp, "Q8B/usb.cpio.gz")):
        raise ValueError("Rebuild cable-release with the USB System writer")
    index = work / "CABLE.IDX"
    index.write_bytes(table)
    session = secrets.token_hex(16)
    staged = work / "cable.img"
    shutil.copyfile(esp, staged)
    files = [(recovery, "CABLE.EFI"), (index, "CABLE.IDX")]
    if ram_efi is not None:
        files.append((ram_efi, "RAMFB.EFI"))
    for source, name in files:
        run_mtools(["mcopy", "-i", str(staged), str(source), f"::/EFI/Q8B/{name}"])
    run_mtools(["mcopy", "-i", str(staged), "-", "::/EFI/Q8B/CABLE.ID"], session.encode("ascii"))
    _check_inputs(inputs)
    return staged, index, session


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--storage", required=True, choices=("nvme", "ufs"))
    for name in ("esp", "recovery", "system"):
        parser.add_argument("--" + name, required=True, type=Path)
    entry = parser.add_mutually_exclusive_group(required=True)
    entry.add_argument("--loader", type=Path, help="Bootstrap via Firehose")
    entry.add_argument("--ram-efi", type=Path, help="Bootstrap via RAM Fastboot")
    parser.add_argument("--ram-manifest", type=Path)
    parser.add_argument("--location")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true")
    mode.add_argument("--yes", action="store_true", help="Erase the selected Q8B disk and install macOS")
    args = parser.parse_args()
    if args.ram_manifest and args.loader:
        parser.error("Select a RAM manifest or a Firehose loader")
    if args.yes and not shutil.which(os.environ.get("FASTBOOT_BIN") or "fastboot"):
        raise ValueError("Install Android platform-tools or set FASTBOOT_BIN")
    print(f"Q8B cable install will replace all partitions on {args.storage}.", flush=True)
    with tempfile.TemporaryDirectory(prefix="cable-", dir=ROOT / "build") as folder:
        work = Path(folder)
        staged, index, session = prepare(args.esp, args.recovery, args.system, work, args.ram_efi)
        if not args.loader:
            client = start_ram(args.ram_efi, args.ram_manifest, location=args.location, dry_run=not args.yes)
            if args.yes:
                publish_esp(client, args.storage, staged, work)
            else:
                print(f"[plan] RAM Fastboot: select {args.storage}, {ESP_COUNT} ESP chunks, backup/primary GPT, reboot")
        else:
            bootstrap(args.storage, staged, index, work, args.location, args.loader, dry_run=not args.yes)
        if not args.yes:
            print(f"[plan] USB Fastboot: {COUNT} System chunks, then on-board APFS and automatic Finish")
            return
        print("[Fastboot] Waiting for the Q8B on USB…", flush=True)
        transfer(args.system, index, storage=args.storage, session=session)
        print("System sent. Keep power connected while Recovery formats Data and restarts into Setup Assistant.")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError) as error:
        sys.exit(f"Cable install: {error}")
