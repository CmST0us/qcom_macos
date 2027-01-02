#!/usr/bin/env python3
"""Create an isolated Q8B first-install disk image with an APFS layout variation."""
import argparse
from contextlib import contextmanager, redirect_stdout
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import secrets
import stat
import struct
import subprocess
import sys
import tempfile
from types import SimpleNamespace
from typing import NamedTuple
import uuid

ROOT = Path(__file__).resolve().parents[2]
UNIXNU = ROOT / "third_party/UniXNU"
GROW = runpy.run_path(str(UNIXNU / "scripts/seed-data-grow.py"))
packed_ramdisk = GROW["packed_ramdisk"]
sys.path.insert(0, str(UNIXNU / "scripts"))
sys.path.insert(0, str(ROOT / "scripts/lib"))
from unixnu.runtime import seed_uuid  # noqa: E402
from unixnu.util import Error  # noqa: E402


class Layout(NamedTuple):
    size: int
    container: str
    volume: str


def read_dbr(path):
    info = path.lstat()
    if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or
            path.resolve() != path or info.st_size > packed_ramdisk.MAX_INPUT):
        raise ValueError("Require a single-link regular DBR file")
    with open(path, "rb", opener=lambda name, flags: os.open(name, flags | os.O_NOFOLLOW)) as source:
        if not os.path.samestat(info, os.fstat(source.fileno())):
            raise ValueError("Seed changed while opening")
        return source.read()


def inspect_seed(data, original=None, *, retain_sibling=False, group_trial=False):
    size, extents = packed_ramdisk.regions(data)
    if size != 10 * 1024**3 or not extents or extents[0][0] != 0 or extents[0][1][32:36] != b"NXSB":
        raise ValueError("Require a 10 GiB Q8B APFS container")
    container = str(uuid.UUID(bytes=bytes(extents[0][1][72:88]))).upper()
    if original is None:
        volume = seed_uuid(UNIXNU, SimpleNamespace(read_bytes=lambda: data))
    else:
        from apfs_seed_layout import validate_container_seed
        if group_trial:
            volume = validate_container_seed(original, data, allow_group=True)
        else:
            volume = validate_container_seed(original, data, allow_sibling=retain_sibling)
    identity = packed_ramdisk.seed_identity(size, extents)
    return Layout(size, container, volume), extents, identity, hashlib.sha256(data).hexdigest()


def query(*args):
    return plistlib.loads(subprocess.check_output(list(args), timeout=30))


def unmounted(info):
    # Darwin can omit Mounted for -nomount media. Require an explicit empty mount point.
    return info.get("Mounted", False) is False and info.get("MountPoint") == ""


def check_image(raw, expected_store, *, for_write=True):
    images = query("hdiutil", "info", "-plist")["images"]
    matches = [entry for entry in images if entry.get("image-path") == str(raw)]
    if len(matches) != 1:
        raise ValueError("Temporary disk image binding missing or ambiguous")
    if any(entity.get("mount-point") for entity in matches[0]["system-entities"]):
        raise ValueError("Unexpected mounted image")
    store, _ = GROW["attached_devices"](matches[0])
    if expected_store is not None and store != expected_store:
        raise ValueError("Temporary disk image binding changed")
    media = query("diskutil", "info", "-plist", store)
    if (media["DeviceIdentifier"] != store or media["ParentWholeDisk"] != store or
            media["VirtualOrPhysical"] != "Virtual" or media["BusProtocol"] != "Disk Image" or
            not unmounted(media)):
        raise ValueError("Require the unmounted temporary disk image")
    if for_write is not None and (matches[0].get("writeable") is not for_write or
                                  media.get("Writable") is not for_write or
                                  media["Size"] != raw.stat().st_size or media["TotalSize"] != media["Size"]):
        raise ValueError("Unexpected image size or write access")
    return store


def checked_volumes(raw, store, reference, expected, roles, *, sibling=None, writable=True):
    listing = query("diskutil", "apfs", "list", "-plist", reference)
    container, = listing["Containers"]
    physical, = container["PhysicalStores"]
    volumes = container["Volumes"]
    volume, = [item for item in volumes if item["Name"] == "Data"]
    device = volume["DeviceIdentifier"]
    if (container["ContainerReference"] != reference or physical["DeviceIdentifier"] != store or
            container["APFSContainerUUID"].upper() != expected.container or
            not re.fullmatch(reference + r"s[1-9][0-9]*", device) or
            len(volumes) != (2 if sibling else 1) or volume["Roles"] != roles or volume.get("MountPoint") or
            volume.get("Encryption") or volume.get("Locked") or volume.get("CryptoMigrationOn") or
            volume["APFSVolumeUUID"].upper() != expected.volume):
        raise ValueError("Unexpected APFS container, Data volume or role")
    info = query("diskutil", "info", "-plist", device)
    if (info["DeviceIdentifier"] != device or info["ParentWholeDisk"] != reference or
            info["VolumeUUID"].upper() != expected.volume or info.get("Writable") is not writable or
            not unmounted(info)):
        raise ValueError("Require the unmounted Data volume")
    extra = None
    if sibling:
        peer, = [item for item in volumes if item["Name"] == sibling]
        extra = peer["DeviceIdentifier"]
        grouped = sibling in ("QcomMacosSystem", "Q8BSystem")
        locked = not grouped
        if (not re.fullmatch(reference + r"s[1-9][0-9]*", extra) or extra == device or
                peer["Roles"] != (["System"] if grouped else []) or peer.get("MountPoint") or
                peer.get("Encryption") is not locked or peer.get("Locked") is not locked or
                peer.get("CryptoMigrationOn") or peer["APFSVolumeUUID"].upper() == expected.volume):
            raise ValueError("Unexpected temporary APFS volume")
        info = query("diskutil", "info", "-plist", extra)
        if (info["DeviceIdentifier"] != extra or info["ParentWholeDisk"] != reference or
                not unmounted(info)):
            raise ValueError("Temporary APFS volume no longer belongs to the image")
        if grouped:
            if info["VolumeUUID"].upper() != peer["APFSVolumeUUID"].upper():
                raise ValueError("System device and volume UUID disagree")
            current, = query("diskutil", "apfs", "listVolumeGroups", "-plist", reference)["Containers"]
            group, = current["VolumeGroups"]
            members = sorted((m["Role"], m["DeviceIdentifier"], m["DiskUUID"].upper()) for m in group["Volumes"])
            if (current["ContainerReference"] != reference or current["APFSContainerUUID"].upper() != expected.container
                    or group["APFSVolumeGroupUUID"].upper() != expected.volume or
                    members != [("Data", device, expected.volume), ("System", extra, peer["APFSVolumeUUID"].upper())]):
                raise ValueError("Unexpected APFS volume group membership")
        extra = (extra, str(uuid.UUID(peer["APFSVolumeUUID"])))
    check_image(raw, store, for_write=writable)
    return device, extra


@contextmanager
def attach(raw, expected, *, writable=True):
    args = ["hdiutil", "attach", "-imagekey", "diskimage-class=CRawDiskImage", "-nomount", "-nobrowse", "-plist"]
    if not writable:
        args.append("-readonly")
    result = subprocess.check_output([*args, str(raw)])
    store = None
    try:
        attached = plistlib.loads(result)
        store, hint = GROW["attached_devices"](attached)
        if any(item.get("mount-point") for item in attached["system-entities"]):
            raise ValueError("Unexpected mounted attachment")
        check_image(raw, store, for_write=writable)
        with redirect_stdout(sys.stderr):
            reference = GROW["wait_for_container"](store, expected.container, reference=hint)
        if not re.fullmatch(r"disk[0-9]+", reference) or reference == store or (hint and reference != hint):
            raise ValueError("APFS container changed during attachment")
        yield store, reference
    finally:
        verified = check_image(raw, store, for_write=None)
        subprocess.check_output(["hdiutil", "detach", verified])


def initialize_container(raw, store, reference, expected, device, retain_sibling):
    # Ask the OS to initialize container storage on the private clone. The
    # empty sibling has no user data. Data itself is never reformatted.
    name = "QcomMacosTrial-" + secrets.token_hex(12)
    subprocess.check_output(["diskutil", "apfs", "addVolume", reference, "APFS", name,
                             "-stdinpassphrase", "-nomount"],
                            input=secrets.token_urlsafe(48).encode() + b"\n", timeout=60)
    current, sibling = checked_volumes(raw, store, reference, expected, [], sibling=name)
    if current != device or checked_volumes(raw, store, reference, expected, [], sibling=name) != (device, sibling):
        raise ValueError("Temporary APFS volume changed during initialization")
    if retain_sibling:
        return name, sibling[1]
    subprocess.check_output(["diskutil", "apfs", "deleteVolume", sibling[0]], timeout=60)
    return None, None


def write_image(path, layout, extents):
    with path.open("xb") as stream:
        stream.truncate(layout.size)
        for offset, data in extents:
            stream.seek(offset)
            stream.write(data)


def build(output, *, container_trial=False, retain_sibling=False, group_trial=False):
    if os.path.lexists(output):
        raise FileExistsError("Output path already exists")
    if group_trial and (container_trial or retain_sibling):
        raise ValueError("Select one APFS layout experiment")
    source = read_dbr(ROOT / "dl/q8b-data-seed/data.dbr")
    expected, extents, original, digest = inspect_seed(source)
    container_trial = container_trial or retain_sibling
    roles = [] if container_trial else ["Data"]
    sibling_name = sibling_uuid = None
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="apfs-role-", dir=output.parent.resolve()) as scratch:
        raw = Path(scratch) / "seed.raw"
        write_image(raw, expected, extents)
        del extents
        with attach(raw, expected) as (store, reference):
            device, _ = checked_volumes(raw, store, reference, expected, [])
            if container_trial:
                sibling_name, sibling_uuid = initialize_container(raw, store, reference, expected, device,
                                                                   retain_sibling)
            else:
                subprocess.check_output(["diskutil", "apfs", "changeVolumeRole", device, "D"])
                if group_trial:
                    current, _ = checked_volumes(raw, store, reference, expected, roles)
                    if current != device:
                        raise ValueError("Data device changed before group creation")
                    sibling_name = "QcomMacosSystem"
                    subprocess.check_output(["diskutil", "apfs", "addVolume", reference, "APFS", sibling_name,
                                             "-role", "S", "-groupWith", device, "-nomount"], timeout=60)
            current, peer = checked_volumes(raw, store, reference, expected, roles, sibling=sibling_name)
            if current != device or (retain_sibling and peer[1] != sibling_uuid):
                raise ValueError("APFS Data device changed")
            if group_trial:
                sibling_uuid = peer[1]
        candidate = Path(scratch) / "data.dbr"
        packed_ramdisk.pack(raw, candidate)
        verify_layout = container_trial or group_trial
        actual, packed, identity, encoded = inspect_seed(read_dbr(candidate), source if verify_layout else None,
                                                        retain_sibling=retain_sibling, group_trial=group_trial)
        if actual != expected or identity == original or encoded == digest:
            raise ValueError("Require matching APFS UUIDs and a distinct seed")
        if verify_layout:
            # Check the actual packed payload after a read-only round trip.
            if container_trial and not struct.unpack_from("<Q", packed[0][1], 1264)[0] & 4:  # NX_CRYPTO_SW
                raise ValueError("APFS container initialization was not retained")
            restored = Path(scratch) / "restored.raw"
            write_image(restored, expected, packed)
            with attach(restored, expected, writable=False) as (store, reference):
                data, peer = checked_volumes(restored, store, reference, expected, roles,
                                             sibling=sibling_name, writable=False)
                if sibling_name and (not peer or peer[1] != sibling_uuid):
                    raise ValueError("Restored APFS sibling changed")
                if retain_sibling:
                    # Check Data fully, then all container metadata including
                    # the locked volume without requesting its passphrase.
                    subprocess.check_output(["/sbin/fsck_apfs", "-n", "/dev/r" + data], timeout=120)
                    subprocess.check_output(["/sbin/fsck_apfs", "-n", "-M", "/dev/r" + store], timeout=120)
                else:
                    subprocess.check_output(["/sbin/fsck_apfs", "-n", "/dev/r" + store], timeout=120)
        candidate.chmod(0o600)
        # Atomic no-clobber publication, including racing symlinks and directories.
        os.link(candidate, output)
    report = dict(container_uuid=expected.container, volume_uuid=expected.volume, role="Data" if roles else "None",
                  seed_identity=original, ram_seed_identity=identity,
                  store_seed_sha256=digest, ram_seed_sha256=encoded)
    if retain_sibling:
        report["locked_sibling_uuid"] = sibling_uuid
    if group_trial:
        report.update(system_uuid=sibling_uuid, group_uuid=expected.volume)
    return report


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--output", required=True, type=Path)
    trial = parser.add_mutually_exclusive_group()
    trial.add_argument("--initialize-container", action="store_true",
                       help="Exercise APFS container initialization while retaining the original unassigned role")
    trial.add_argument("--retain-sibling", action="store_true",
                       help="Keep the empty locked sibling in the RAM-only first-install image")
    trial.add_argument("--pair-system", action="store_true",
                       help="Pair Data with an empty System volume in the RAM-only first-install image")
    args = parser.parse_args()
    try:
        print(json.dumps(build(args.output, container_trial=args.initialize_container,
                               retain_sibling=args.retain_sibling, group_trial=args.pair_system), indent=2))
    except (Error, OSError, ValueError, KeyError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
