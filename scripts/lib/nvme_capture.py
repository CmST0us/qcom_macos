"""Read one Q8B J3 boot through an already probed NVMe session.

Only the EFI counter and QBH1 survive verbatim. Check the GPT, NXSB, FAT
and SHLOG001 in private scratch space before reducing them to a receipt.
"""
from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import stat
import struct
import sys
import tempfile
import zlib

from apfs_partition import validate_superblock
from nvme_install import _Target
from nvme_layout import NvmeLayout
from ufs_layout import ALIGN, BLOCK, FULL


def _resident_reader():
    # The standalone verifier adds its own library and DarwinBoot paths.
    saved = sys.path.copy()
    try:
        script = Path(__file__).resolve().parents[1] / "50-verify/verify-resident-capture.py"
        return runpy.run_path(str(script))
    finally:
        sys.path[:] = saved


RESIDENT = _resident_reader()
BOOT = RESIDENT["BOOT_HEALTH"]
QBH1 = RESIDENT["HEALTH"]
RECEIPT = "capture.json"
RANGES = {
    "version": (1, 1),
    "nsid": (1, 0xfffffffe),
    "xid": (1, 0xffffffffffffffff),
    "boot_id": (1, 0xffffffffffffffff),
    "rounds": (3, 0xffffffff),
    "log_crc32": (0, 0xffffffff),
}


def _preboot(image, layout):
    if "@@" in str(image):
        raise ValueError("Invalid FAT image path")
    try:
        files = RESIDENT["read_esp"](image)
    except ValueError:
        raise ValueError("Invalid resident EFI counter, flags or handoff") from None
    if "scratch-data.img" in files:
        raise ValueError("Expected native NVMe boot arguments")

    length = len(files["BOOT_ARGS.TXT"].rstrip(b" \t\r\n\0"))
    lines = [line for line in files["XNU_PREBOOT.LOG"].decode("ascii").splitlines()
             if line.startswith("[Q8BStart] NVMe")]
    # report_nvme() in q8b_start.c prints the static length before q8b-boot.
    expected = (rf"\[Q8BStart\] NVMe nsid=([1-9][0-9]{{0,9}}) bps={layout.sector_size} "
                rf"last={layout.sector_count - 1} log4k={layout.log_first} args={length} "
                rf"stage=log status=0x0000000000000000 ack=([01])")
    match = re.fullmatch(expected, lines[0]) if len(lines) == 1 else None
    if not match or int(match[1]) >= 0xffffffff:
        raise ValueError("Q8BStart NVMe namespace, geometry or acknowledgement mismatch")
    nsid = int(match[1])
    # Check the generated namespace argument against the independently
    # recorded ESP parent. FULL supplies the native APFS and log policy.
    attempt, accepted, _ = RESIDENT["preboot"](files, FULL, nsid=nsid)
    if int(match[2]) != accepted:
        raise ValueError("NVMe boot acknowledgement mismatch")
    return files["BOOT_FAIL.CNT"], attempt, accepted, nsid


def _collect(session, layout, folder):
    disk = session.namespace
    if not isinstance(layout, NvmeLayout) or disk.layout != layout or disk.serial is None:
        raise ValueError("Expected a probed NVMe namespace with a stable identity")
    target = _Target(session, layout, folder, {})
    primary, backup = layout.gpt()
    tail = layout.sector_count - len(backup) // layout.sector_size
    layout.validate_gpt(target.fetch(0, len(primary)), target.fetch(tail, len(backup)))
    nxsb = target.fetch(layout.store_first * target.scale, BLOCK)
    validate_superblock(nxsb, layout.data_pages)
    with target.read(ALIGN * target.scale, layout.efi_blocks * BLOCK) as stream:
        counter, attempt, accepted, nsid = _preboot(Path(stream.name), layout)
    block = target.fetch(layout.log_first * target.scale, BLOCK)
    if session.namespace != disk:
        raise ValueError("NVMe namespace changed during capture")
    header, _, state, _, _ = RESIDENT["check_receipt"](block, attempt, layout)
    if state != 2:
        raise ValueError("QBH1 requires mounted native APFS Data")

    # Combine the serial and container UUID so neither identifier (including
    # a short numeric serial) has a standalone fingerprint in the receipt.
    identity = hashlib.sha256(nxsb[72:88] + json.dumps(disk.serial).encode("ascii"))
    return dict(version=1, sector_size=layout.sector_size, sector_count=layout.sector_count,
                nsid=nsid, identity=identity.hexdigest(), xid=struct.unpack_from("<Q", nxsb, 16)[0],
                previous_accepted=accepted, counter=counter.hex(), boot_id=header["boot_id"],
                rounds=header["rounds"], log_crc32=zlib.crc32(block[:256]), qbh1=block[256:256 + QBH1.size].hex())


def _encode(record):
    payload = json.dumps(record, sort_keys=True).encode("ascii")
    return (json.dumps(dict(record, sha256=hashlib.sha256(payload).hexdigest()),
                       sort_keys=True, indent=2) + "\n").encode("ascii")


def _read(directory):
    if not stat.S_ISDIR(directory.lstat().st_mode):
        raise ValueError("Expected a regular NVMe capture directory")
    path = directory / RECEIPT
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or not 0 < info.st_size <= BLOCK:
        raise ValueError("Invalid NVMe receipt type or size")
    with path.open("rb") as stream:
        if not os.path.samestat(info, os.fstat(stream.fileno())):
            raise ValueError("NVMe receipt changed while opening")
        raw = stream.read(BLOCK + 1)
    try:
        record = json.loads(raw)
        if isinstance(record, dict):
            record.pop("sha256", None)
            # Canonical encoding also rejects duplicate keys and trailing data.
            if len(raw) == info.st_size and raw == _encode(record):
                return record
    except (ValueError, RecursionError):
        pass
    raise ValueError("Damaged NVMe capture receipt")


def _summary(record):
    fields = {"sector_size", "sector_count", "identity", "previous_accepted", "counter", "qbh1"}
    if (record.keys() != fields | RANGES.keys()
            or type(record["previous_accepted"]) is not bool
            or not isinstance(record["identity"], str) or not re.fullmatch("[0-9a-f]{64}", record["identity"])):
        raise ValueError("Invalid NVMe capture fields")
    for name, (low, high) in RANGES.items():
        value = record[name]
        if type(value) is not int or not low <= value <= high:
            raise ValueError(f"Invalid NVMe capture {name}")
    layout = NvmeLayout(record["sector_size"], record["sector_count"])
    # Replay the original counter and QBH1 CRC. The CRC seed replaces the
    # 256-byte SHLOG001 prefix, which can include a private build tag.
    try:
        attempt = BOOT["read_attempt"](bytes.fromhex(record["counter"]), 1)
        receipt = bytes.fromhex(record["qbh1"])
        magic, required, current, ready, state, observed, crc = QBH1.unpack(receipt)
    except (TypeError, ValueError, struct.error):
        raise ValueError("Invalid NVMe counter or QBH1 encoding") from None
    if (magic != b"QBH1" or current != attempt or crc != zlib.crc32(receipt[:-4], record["log_crc32"])
            or required != BOOT["REQUIRED"] or observed != required or state != 2
            or not 3 <= ready <= record["rounds"]):
        raise ValueError("Invalid NVMe boot health receipt")
    return dict(attempt=f"0x{attempt:016x}", boot_id=f"0x{record['boot_id']:016x}", mode="resume",
                data_state=state, ready_round=ready, rounds=record["rounds"], required=required,
                observed=observed, previous_accepted=record["previous_accepted"], paired=False,
                sector_size=layout.sector_size, sector_count=layout.sector_count, nsid=record["nsid"],
                log_lba=layout.log_first, data_bytes=layout.data_bytes, xid=record["xid"])


def _compare(record, previous):
    current = _summary(record)
    if previous is None:
        return current
    prior = _summary(previous)
    if any(record[key] != previous[key] for key in ("sector_size", "sector_count", "nsid", "identity")):
        raise ValueError("NVMe namespace or APFS container changed between boots")
    if current["xid"] < prior["xid"]:
        raise ValueError("APFS transaction regressed between boots")
    next_id = (int(prior["attempt"], 16) + 1) & 0xffffffffffffffff or 1
    if (not current["previous_accepted"] or int(current["attempt"], 16) != next_id
            or current["boot_id"] == prior["boot_id"]):
        raise ValueError("Expected consecutive NVMe boots with distinct IDs and an accepted prior QBH1")
    return dict(current, paired=True, previous_attempt=prior["attempt"], previous_xid=prior["xid"])


def _previous(output, previous):
    if previous is None:
        return None
    first, second = previous.resolve(), output.resolve()
    if first.is_relative_to(second) or second.is_relative_to(first):
        raise ValueError("Use separate NVMe capture directories")
    return _read(previous)


def verify(output: Path, previous: Path | None = None) -> dict:
    """Check the retained receipts offline. Full media validation happens during capture."""
    return _compare(_read(output), _previous(output, previous))


def capture(session, layout: NvmeLayout, work: Path, output: Path, previous: Path | None = None) -> dict:
    """Use only session.read. Publish one private receipt in a new directory on success.

    work must exist and hold a temporary 512 MiB ESP. previous, when given,
    is the separate directory returned by the immediately preceding boot.
    """
    if os.path.lexists(output):
        raise ValueError("Expected an unused NVMe capture directory")
    if previous is not None and work.resolve().is_relative_to(previous.resolve()):
        raise ValueError("Keep temporary readbacks outside the previous NVMe capture")
    prior = _previous(output, previous)
    with tempfile.TemporaryDirectory(prefix="nvme-capture-", dir=work) as scratch:
        record = _collect(session, layout, Path(scratch))
    result = _compare(record, prior)
    if previous is not None and _read(previous) != prior:
        raise ValueError("Previous NVMe capture changed during readback")
    output.mkdir(mode=0o700, parents=True)
    try:
        with tempfile.NamedTemporaryFile(dir=output) as staged:
            staged.write(_encode(record))
            staged.flush()
            os.link(staged.name, output / RECEIPT)
    except BaseException:
        output.rmdir()
        raise
    return result
