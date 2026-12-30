#!/usr/bin/env python3
"""Probe, install or update a single Radxa Dragon Q8B J3 namespace."""
import argparse
import json
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from apfs_partition import HEADER, MAX_IMAGE, validate_image, validate_superblock  # noqa: E402
from mk_esp_image import sha256_file  # noqa: E402
from nvme_edl import NvmeFirehose  # noqa: E402
from nvme_install import _Target, _check_inputs, _open_input, _revision, deploy  # noqa: E402
from shngroot import IMAGE_SHA256  # noqa: E402
from ufs_layout import ALIGN, BLOCK, DATA_IMAGE, FULL, LAYOUT_VERSION  # noqa: E402
from ufs_sparse import CHUNK  # noqa: E402


def verify_media(system, esp, *, full_hash):
    """Reopen the FAT contents and bind the production kernel to the signed system windows."""
    verifier = runpy.run_path(str(ROOT / "scripts/50-verify/verify-resident-release.py"))
    from extract_raw_windows import inputs
    import shngroot

    receipt = esp.with_suffix(".json")
    size = FULL.efi_blocks * BLOCK
    before = {system: _revision(system, FULL.root_blocks * BLOCK), esp: _revision(esp, size),
              receipt: _revision(receipt)}
    with _open_input(receipt, before[receipt]) as stream:
        info = json.load(stream, object_pairs_hook=verifier["unique_object"])
    if (not isinstance(info, dict) or "cpu_graphics" in info
            or not isinstance(info.get("native_graphics"), dict) or not isinstance(info.get("storage"), dict)):
        raise ValueError("Expected an NVMe native graphics receipt")
    # verify_boot derives FAT geometry from the image. Check the producer's own
    # fields before that normalization can hide a contradictory receipt.
    check = verifier["check_fields"]
    check(info, "NVMe EFI ", image=esp.name, layout_version=LAYOUT_VERSION, usb_fastboot=True,
          bytes=size, mib=size >> 20, sectors_4k=FULL.efi_blocks, fat_bps=512,
          boot_mode="auto", flag_file="AUTO_BOOT.FLAG", has_data_ramdisk=False)
    check(info["storage"], "storage.", transport="nvme", data_mode="native-apfs")
    if info.get("sha256") != sha256_file(esp):
        raise ValueError("NVMe EFI image or receipt mismatch")
    _, windows, policies = inputs()
    expected, _ = shngroot.layout(windows)
    if verifier["verify_root"](system) != expected or (full_hash and sha256_file(system) != IMAGE_SHA256):
        raise ValueError("NVMe system does not match the release")
    if not verifier["verify_boot"](esp, info, size >> 20, root_policies=(windows, policies), nvme=True):
        raise ValueError("Missing NVMe boot health protocol")
    _check_inputs(before)
    return before


def verify_data(path):
    """Obtain the proposed capacity from a fully validated, unconfigured sparse volume."""
    revision = _revision(path)
    if not HEADER.size < revision[2] <= MAX_IMAGE:
        raise ValueError("Expected a regular APFS sparse image")
    with _open_input(path, revision) as stream:
        raw = stream.read(HEADER.size)
    if len(raw) != HEADER.size:
        raise ValueError("Truncated APFS sparse header")
    pages = HEADER.unpack(raw)[6]
    if not pages or pages % ALIGN:
        raise ValueError("Data must fill a whole number of MiB on J3")
    validate_image(path, pages)
    _check_inputs({path: revision})
    return pages


def progress(message):
    print(f"[NVMe] {message}", flush=True)


def describe(session, work):
    namespace = session.probe(work)
    layout = namespace.layout
    sector = layout.sector_size
    count = layout.sector_count
    print(f"[NVMe] J3  {count} × {sector} B  {count * sector} bytes  "
          f"Data {layout.data_bytes} bytes  log at {layout.log_first * BLOCK} bytes", flush=True)
    if count > 1 << 32:
        raise ValueError("edl-ng 1.6.0 cannot address the backup GPT on this SSD")
    primary, mirror = layout.gpt()
    target = _Target(session, layout, work, {})
    main = target.fetch(0, len(primary))
    backup = target.fetch(count - len(mirror) // sector, len(mirror))
    if not any(main) and not any(backup):
        status = "zeroed GPT areas"
    elif main == primary and backup == mirror:
        layout.validate_gpt(main, backup)
        status = "Q8B NVMe GPT verified"
        nxsb = target.fetch(layout.store_first * target.scale, BLOCK)
        try:
            validate_superblock(nxsb, layout.data_pages)
        except ValueError:
            status += ", APFS Data missing or invalid"
        else:
            status += ", APFS Data header and size verified"
    else:
        status = "existing or unrecognized partition metadata"
    print(f"[NVMe] {status}  stable identity={namespace.serial is not None}", flush=True)
    return namespace


def data_for(args, layout, work, pages):
    if args.action == "update":
        return None
    if args.data_image is not None:
        if layout.data_pages != pages:
            raise ValueError("Supplied APFS Data does not fit this namespace")
        return args.data_image
    data = work / DATA_IMAGE
    subprocess.run([sys.executable, "-I", "-B", ROOT / "scripts/30-storage/build-apfs-data.py",
                    "--data-bytes", str(layout.data_bytes), "--output", data], check=True)
    return data


def wait_for_listener():
    progress("Wait for 'Q8B listening 54572' in the UEFI Shell, then press Enter here.")
    if not sys.stdin.readline():
        raise RuntimeError("Terminal closed before the UEFI listener was ready")


def run_tcp(args, before, pages):
    from nvme_stream import build_plan
    from nvme_tcp import target, transfer

    layout, fingerprint = target(args.tcp, args.disk, args.peer_ip)
    progress(f"J3 {layout.sector_count} × {layout.sector_size} B, Data {layout.data_bytes} bytes")
    if not args.yes and args.action == "install" and args.data_image is None:
        progress("Local EFI and system verified. A new APFS Data image will be built at installation.")
        return
    with tempfile.TemporaryDirectory(prefix="q8b-j3-") as folder:
        data = data_for(args, layout, Path(folder), pages)
        plan = build_plan(layout, fingerprint, args.system, args.esp, data,
                          update=args.action == "update", verified_inputs=before)
        progress(f"Verified {len(plan.records)} records, EFI starts at record {plan.commit + 1}")
        if not args.yes:
            progress("Dry run. No connection opened.")
            return
        if data:
            progress("Installing a fresh system and replacing the entire Data volume")
        result = transfer(args.tcp, plan, progress, peer_ip=args.peer_ip,
                          ready=wait_for_listener if sys.stdin.isatty() else None)
        progress("Verified {records} records, {written} bytes written, {matched} matched, "
                 "{sent} bytes transmitted in {elapsed} s".format(**result))
    progress("GPT, APFS Data header, EFI and complete system verified. Ready for cold boot.")


def run(args):
    network = getattr(args, "tcp", None) is not None
    if args.yes and not args.location and not network:
        raise ValueError("Specify the USB port with --location for NVMe writes")
    if args.action in ("install", "update"):
        before = {}
        pages = None
        if args.data_image is not None:
            before[args.data_image] = _revision(args.data_image)
            pages = verify_data(args.data_image)
            progress(f"Local APFS Data verified, {pages * BLOCK} bytes. Target geometry checked on connection.")
        local_only = not args.yes and (not network or (args.action == "install" and pages is None))
        before.update(verify_media(args.system, args.esp, full_hash=local_only))
        _check_inputs(before)
        if network:
            return run_tcp(args, before, pages)
        if not args.yes:
            progress("Local EFI and complete system verified. Dry run.")
            return
    location = int(args.location, 0) if args.location and sys.platform == "darwin" else args.location
    installer = runpy.run_path(str(Path(__file__).with_name("install-ufs.py")))
    with tempfile.TemporaryDirectory(prefix="q8b-j3-") as folder:
        work = Path(folder)
        edl, loader = installer["tools"](ROOT / "docker/vendor", work, loader=args.loader)
        with NvmeFirehose(edl, loader, location=location) as session:
            if args.action == "capture":
                from nvme_capture import capture

                layout = session.probe(work).layout
                result = capture(session, layout, work, args.output, previous=args.previous)
                progress(json.dumps(result, sort_keys=True))
                return
            namespace = describe(session, work)
            if args.action == "probe":
                return
            if namespace.serial is None:
                raise ValueError("The programmer did not return a stable NVMe identity")
            if shutil.disk_usage(work).free < 2 * CHUNK + (128 << 20):
                raise OSError("Insufficient space to verify staged NVMe transfers")
            layout = namespace.layout
            data = data_for(args, layout, work, pages)
            report = deploy(session, layout, args.system, args.esp, data, work, update=args.action == "update",
                            verified_inputs=before, progress=progress)
            print(f"[NVMe] {report['system_written_segments']} system segments written, "
                  f"{report['system_reused_segments']} reused, {report['read_bytes']} bytes read, "
                  f"{report['written_bytes']} bytes written and verified", flush=True)
    print("[NVMe] GPT, APFS Data, EFI and complete system verified. Ready for cold boot.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("action", choices=("probe", "capture", "install", "update"))
    for name in ("esp", "system", "loader"):
        parser.add_argument("--" + name, type=Path, required=True)
    parser.add_argument("--location")
    parser.add_argument("--tcp", metavar="BOARD_IP")
    parser.add_argument("--peer-ip", help="IPv4 address of the sender as observed by UEFI when using NAT")
    parser.add_argument("--disk", metavar="SIZE:COUNT:FINGERPRINT")
    parser.add_argument("--output", type=Path)
    parser.add_argument("--previous", type=Path)
    parser.add_argument("--data-image", type=Path)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true")
    mode.add_argument("--yes", action="store_true")
    args = parser.parse_args()
    if args.peer_ip is not None and args.tcp is None:
        parser.error("--peer-ip requires --tcp")
    if (args.tcp is None) != (args.disk is None) or (args.tcp is not None and
            (args.location is not None or args.action not in ("install", "update"))):
        parser.error("Use --tcp BOARD_IP and --disk together for install/update, or --location for EDL")
    if args.action in ("probe", "capture") and (args.yes or args.dry_run):
        parser.error("Probe and capture are read-only device operations")
    if args.action == "capture" and not args.output:
        parser.error("Capture requires --output DIR")
    if args.action != "capture" and (args.output or args.previous):
        parser.error("--output and --previous only apply to capture")
    if args.data_image and args.action != "install":
        parser.error("--data-image only applies to installation")
    os.umask(0o077)
    try:
        run(args)
    except (OSError, ValueError, RuntimeError, TypeError, KeyError,
            subprocess.SubprocessError, zipfile.BadZipFile) as error:
        parser.exit(1, f"[NVMe] {error}\n")


if __name__ == "__main__":
    main()
