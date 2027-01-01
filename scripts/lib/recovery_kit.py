"""Portable Q8B J3 installer and same-build EFI updater. Python standard library only."""
from __future__ import annotations

import argparse
import hashlib
import json
from pathlib import Path
import sys

from apfs_partition import validate_image
from nvme_install import _check_inputs, _digest, _open_input, _revision
from nvme_layout import NvmeLayout
import nvme_stream
import nvme_tcp
from shngroot import IMAGE, IMAGE_SHA256
from ufs_layout import BLOCK, DATA_IMAGE, LAYOUT_VERSION


ARCHIVE = "Q8B-Recovery.zip"
MANIFEST = "recovery.json"
SUMS = "SHA256SUMS"
RECOVERY = "Q8BRecovery.efi"
ESP = "esp.img"
PAYLOADS = (RECOVERY, DATA_IMAGE, ESP, IMAGE)
BUILD = "26C5035r"
SN530 = NvmeLayout(512, 1_000_215_216)


def manifest(layout, files):
    """Only public release fields. The ZIP embeds the same geometry and payload pins."""
    release = dict(format="q8b-recovery-kit-v1", board="Radxa Dragon Q8B", system_build=BUILD,
                   layout_version=LAYOUT_VERSION, storage="nvme", slot="J3", transport="uefi-tcp4",
                   sector_size=layout.sector_size, sector_count=layout.sector_count,
                   data_bytes=layout.data_bytes, files=files)
    return (json.dumps(release, indent=2, sort_keys=True) + "\n").encode("ascii")


def _hash(path, revision):
    with _open_input(path, revision) as stream:
        return _digest(stream, revision[2])


def checksums(archive, revision, metadata, files):
    hashes = {name: files[name]["sha256"] for name in PAYLOADS}
    hashes[MANIFEST] = hashlib.sha256(metadata).hexdigest()
    hashes[ARCHIVE] = _hash(archive, revision)
    return "".join(f"{hashes[name]}  {name}\n" for name in sorted(hashes)).encode("ascii")


def _check_receipt(path, revision, expected):
    with _open_input(path, revision) as stream:
        if stream.read(len(expected) + 1) != expected:
            raise ValueError(f"{path.name} differs from this {ARCHIVE} release")


def _verify(directory, layout, files, action):
    # Never take names, sizes or digests from an editable sidecar. Pin receipts
    # and the application itself through the final commit handshake as well.
    inputs = {directory / name: _revision(directory / name) for name in (ARCHIVE, MANIFEST, SUMS)}
    metadata = manifest(layout, files)
    _check_receipt(directory / MANIFEST, inputs[directory / MANIFEST], metadata)
    archive = directory / ARCHIVE
    sums = checksums(archive, inputs[archive], metadata, files)
    _check_receipt(directory / SUMS, inputs[directory / SUMS], sums)
    if files[IMAGE] != dict(bytes=layout.root_blocks * BLOCK, sha256=IMAGE_SHA256):
        raise ValueError(f"Expected the complete {BUILD} SHNGROOT image")
    for name in PAYLOADS:
        path = directory / name
        inputs[path] = _revision(path, files[name]["bytes"])
    for name in PAYLOADS:
        # build_plan hashes every system byte in both modes, and validates
        # the sparse template during installation. Avoid a second full pass.
        if name == IMAGE and action != "verify":
            continue
        path = directory / name
        if _hash(path, inputs[path]) != files[name]["sha256"]:
            raise ValueError(f"{name} SHA-256 mismatch for {BUILD}")
    if action != "install":
        validate_image(directory / DATA_IMAGE, layout.data_pages)
    _check_inputs(inputs)
    return inputs


def _progress(message):
    # nvme_tcp.transfer selects the actual route and NAT peer. Present its
    # approval fields in Recovery menu order instead of the legacy shell syntax.
    if message == "Run this command in the target board's UEFI Shell":
        return
    if message.startswith("Q8BNvmeInstall.efi "):
        _, mode, board, peer, digest = message.split()
        message = (f"Select Wired {mode} in Q8B Recovery. Enter these three values in order:\n"
                   f"  Board IPv4    {board}\n  Host IPv4     {peer}\n  Plan SHA-256  {digest}\n"
                   "Recheck the J3 disk and operation on the board before approving.")
    print(message, flush=True)


def _ready():
    if input(f"Press Enter when Recovery displays 'Q8B listening {nvme_tcp.PORT}', or type anything to cancel: "):
        raise RuntimeError("Cancelled before TCP connection")


def run(directory, layout, files, args):
    identity = None
    if args.tcp is not None:
        probed, identity = nvme_tcp.target(args.tcp, args.disk, args.peer_ip)
        if probed != layout:
            raise ValueError(f"J3 geometry mismatch: kit requires {layout.sector_size}:{layout.sector_count} "
                             f"(Data {layout.data_bytes} bytes), got {probed.sector_size}:{probed.sector_count}")
    _progress(f"Q8B J3 NVMe  {layout.sector_count} x {layout.sector_size} B  Data {layout.data_bytes} B  "
              f"GPT v{LAYOUT_VERSION}  macOS {BUILD}")
    _progress("Checking Recovery, ESP, blank APFS Data and complete raw SHNGROOT...")
    inputs = _verify(directory, layout, files, args.action)
    if args.action == "verify":
        _progress("PASS  Offline verification complete.")
        return

    update = args.action == "update"
    if identity is None:
        if args.yes:
            raise ValueError("A live transfer requires the complete --disk from Q8B Recovery")
        # Rehearse every record without printing a digest for use on the board.
        _progress("Rehearsing the packaged geometry with a simulated Disk ID.")
        identity = hashlib.sha256(b"Q8B offline rehearsal only").digest()
    plan = nvme_stream.build_plan(layout, identity, directory / IMAGE, directory / ESP,
                                  None if update else directory / DATA_IMAGE,
                                  update=update, verified_inputs=inputs)
    _progress(f"Verified {len(plan.records)} records, EFI begins at record {plan.commit + 1}.")
    if update:
        _progress("UPDATE: verify both GPTs, System and the APFS Data header. Replace EFI only. "
                  "Accounts and files are preserved.")
    else:
        _progress("INSTALL: erase J3. Replacing GPT, System, Data and EFI destroys all accounts and files.")
    if not args.yes:
        _progress("PASS  Dry run. No network connection or disk writes.")
        return

    _progress(f"Board {args.tcp}  J3 Disk ID {identity.hex()}")
    confirmation = "UPDATE EFI" if update else "ERASE J3"
    if input(f"Match the board and Disk ID. Type {confirmation} to continue: ") != confirmation:
        raise RuntimeError("Cancelled before connecting")
    plan.check_inputs()
    result = nvme_tcp.transfer(args.tcp, plan, _progress, peer_ip=args.peer_ip, ready=_ready)
    _progress("PASS  UEFI verified {records} records, {written} bytes written, {matched} matched, "
              "{sent} sent in {elapsed} s. Remove Recovery media and cold boot.".format(**result))


def main(sector_size, sector_count, files):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False,
                                     epilog="Copy Q8BRecovery.efi to EFI/BOOT/BOOTAA64.EFI on the external "
                                            "FAT volume. Obtain a fresh --disk from its J3 probe before each write.")
    parser.add_argument("action", choices=("verify", "install", "update"),
                        help="verify offline, install a blank system, or update only EFI on the same OS build")
    parser.add_argument("--tcp", metavar="BOARD_IP", help="UEFI TCP4 board address")
    parser.add_argument("--peer-ip", help="source IPv4 observed by the board when using NAT")
    parser.add_argument("--disk", metavar="SIZE:COUNT:FINGERPRINT",
                        help=f"copy the Recovery probe value for this kit ({sector_size}:{sector_count}:<Disk ID>)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="validate and rehearse offline (default)")
    mode.add_argument("--yes", action="store_true", help="prompt for confirmation and connect to Recovery")
    args = parser.parse_args()
    endpoint = args.tcp is not None or args.disk is not None or args.peer_ip is not None
    if args.action == "verify" and (args.yes or endpoint):
        parser.error("verify is offline and takes no connection or write options")
    if (args.tcp is None) != (args.disk is None) or (args.tcp is None and (args.yes or args.peer_ip is not None)):
        parser.error("Use --tcp BOARD_IP and --disk together. Both are required for --yes or --peer-ip.")
    try:
        archive = Path(sys.argv[0])
        if archive.name != ARCHIVE or archive.is_symlink():
            raise ValueError(f"Run the original {ARCHIVE} next to its payloads")
        run(archive.resolve().parent, NvmeLayout(sector_size, sector_count), files, args)
    except (EOFError, KeyboardInterrupt):
        parser.exit(1, "[Recovery] Interrupted. Check the board before retrying.\n")
    except (OSError, ValueError, RuntimeError) as error:
        message = str(error).replace("Q8BNvmeInstall.efi", RECOVERY)
        parser.exit(1, f"[Recovery] {message}\n")
