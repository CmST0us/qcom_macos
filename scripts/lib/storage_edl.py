"""按 V2 计划部署 Q8B UFS LUN 0 或 J3 NVMe。调用方提供已准备好的工具和 EFI。"""
from __future__ import annotations

from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
from pathlib import Path
import struct
import tempfile
from typing import TYPE_CHECKING

from apfs_partition import validate_superblock
from nvme_install import CHUNK as TRANSFER_BYTES, _Target, _digest, _revision
from storage_firehose import deployment_session
from storage_plan import ACTIONS, CHECK, WRITE, ZERO, Plan, build_storage_plan
from ufs_layout import ALIGN, BLOCK

if TYPE_CHECKING:
    from recovery_content import SystemReader


@dataclass(frozen=True)
class _Batch:
    indices: range
    lba: int
    size: int


def _image_batches(plan, indices, sector, first_block, blocks, *, check):
    """合并连续的原生 LBA。每次传输都限制在同一个镜像和 _Target 的暂存上限内。"""
    allowed = (CHECK,) if check else (WRITE, ZERO)
    offset = first_block * BLOCK
    first = indices.start
    length = 0
    batches = []
    for index in indices:
        record = plan.records[index]
        if (record.op not in allowed or record.lba * sector != offset
                or not 0 < record.size <= TRANSFER_BYTES or record.size % sector):
            raise ValueError(f"Unexpected EDL operation or image range at record {index}")
        if length + record.size > TRANSFER_BYTES:
            batches.append(_Batch(range(first, index), plan.records[first].lba, length))
            first = index
            length = 0
        length += record.size
        offset += record.size
    if not length or offset != (first_block + blocks) * BLOCK:
        raise ValueError("EDL plan does not cover the complete image")
    batches.append(_Batch(range(first, indices.stop), plan.records[first].lba, length))
    return batches


def _mismatch(target, plan, batch):
    """一次 Firehose 读回，逐条核对 SYSTEM.IDX 或 EFI 摘要。"""
    with target.read(batch.lba, batch.size) as stream:
        for index in batch.indices:
            record = plan.records[index]
            if _digest(stream, record.size) != record.digest.hex():
                return record.lba
    return None


def _program(target, plan, batch):
    with target.payload.open("xb") as output:
        for index in batch.indices:
            record = plan.records[index]
            output.write(bytes(record.size) if record.op == ZERO else plan.payload(index))
    plan.check_inputs()
    target._write(batch.lba, batch.size)
    mismatch = _mismatch(target, plan, batch)
    if mismatch is not None:
        raise ValueError(f"EDL readback failed at LBA {mismatch}")


def _metadata(record, op, lba, expected):
    if ((record.op, record.lba, record.size) != (op, lba, len(expected))
            or record.digest != hashlib.sha256(expected).digest()):
        raise ValueError(f"Invalid EDL metadata operation at LBA {lba}")


def _require_single_slot(target):
    """只读原盘 FAT32 的 EFI/Q8B 目录。发布新 ESP 后，板端已看不到原来的槽位标志。"""
    sector = target.layout.sector_size
    capacity = target.layout.efi_blocks * BLOCK

    def read(offset, size):
        if not 0 <= offset <= capacity - size:
            raise ValueError("Directory outside the installed ESP")
        first, skip = divmod(offset, sector)
        count = (skip + size + sector - 1) // sector
        return target.fetch(ALIGN * target.scale + first, count * sector)[skip:skip + size]

    boot = read(0, 512)
    bps, per_cluster, reserved, copies = struct.unpack_from("<HBHB", boot, 11)
    total, fat_sectors, flags, version, root = struct.unpack_from("<IIHHI", boot, 32)
    active = flags & 15 if flags & 0x80 else 0
    if (bps != 512 or not per_cluster or per_cluster & (per_cluster - 1) or not reserved
            or active >= copies or not fat_sectors or version or total * bps != capacity
            or boot[82:90] != b"FAT32   " or boot[510:] != b"\x55\xaa"):
        raise ValueError("Cannot verify the installed FAT32 ESP for reset")
    fat = (reserved + active * fat_sectors) * bps
    data = (reserved + copies * fat_sectors) * bps
    size = per_cluster * bps
    limit = min(2 + (capacity - data) // size, fat_sectors * bps // 4)

    def entries(cluster):
        seen = set()
        while True:
            if not 2 <= cluster < limit or cluster in seen or len(seen) * size >= 65536 * 32:
                raise ValueError("Invalid FAT32 directory chain in the installed ESP")
            seen.add(cluster)
            directory = read(data + (cluster - 2) * size, size)
            for name, attr, high, low in struct.iter_unpack("<11sB8xH4xH4x", directory):
                if not name[0]:
                    return
                if name[0] != 0xe5 and not attr & 8:  # Skip deleted entries, volume labels and VFAT names.
                    yield name.upper(), attr, high << 16 | low
            cluster = int.from_bytes(read(fat + cluster * 4, 4), "little") & 0x0fffffff
            if cluster >= 0x0ffffff8:
                return

    for component in (b"EFI        ", b"Q8B        "):
        matches = [first for name, attr, first in entries(root) if name == component and attr & 0x10]
        if len(matches) != 1:
            raise ValueError("Missing or ambiguous EFI/Q8B directory in the installed ESP")
        root = matches[0]
    markers = {b"STATE0  BIN", b"STATE1  BIN", b"SLOT0   BIN", b"SLOT1   BIN"}
    if any(name in markers for name, _, _ in entries(root)):
        raise ValueError("A/B boot area detected. Reset requires a single-slot installation.")


def _execute(target, plan: Plan, system, progress):
    layout = target.layout
    sector = layout.sector_size
    install = plan.action == "install"
    reset = plan.action == "reset"
    records = plan.records
    primary, backup = layout.gpt()
    tail = layout.sector_count - len(backup) // sector
    store = layout.store_first * target.scale
    transaction = store - target.scale
    # Bind each allowed write range to the live geometry before programming anything.
    main, mirror = (len(records) - 1, len(records) - 2) if install else (0, 1)
    _metadata(records[main], WRITE if install else CHECK, 0, primary)
    _metadata(records[mirror], WRITE if install else CHECK, tail, backup)
    if install:
        _metadata(records[plan.commit - 1], ZERO, transaction, bytes(BLOCK))
    system_indices = range(0, plan.commit - 1) if install else range(2, plan.commit)
    efi_indices = range(plan.commit, mirror if install else len(records))
    system_batches = _image_batches(plan, system_indices, sector, layout.system_first,
                                    layout.root_blocks, check=not install or system is None)
    efi_batches = _image_batches(plan, efi_indices, sector, ALIGN, layout.efi_blocks, check=False)

    def check_gpt():
        layout.validate_gpt(target.fetch(0, len(primary)), target.fetch(tail, len(backup)))

    def check_data():
        if reset:
            if target.fetch(transaction, 2 * BLOCK) != headers:
                raise ValueError("Recovery transaction or APFS Data NXSB changed during reset")
        elif target.fetch(store, BLOCK) != nxsb:
            raise ValueError("APFS Data NXSB changed during EDL deployment")

    plan.check_inputs()
    if install:
        # Confirm the programmer can actually reach the physical backup header.
        target.fetch(tail, len(backup))
    else:
        check_gpt()
        # The pending job needs its current EFI to finish. Read both adjacent pages in one request.
        headers = target.fetch(transaction, 2 * BLOCK)
        if headers.startswith(b"Q8BREC01"):
            raise ValueError("Recovery pending. Finish installation on the board before updating EFI.")
        if reset and any(headers[:BLOCK]):
            raise ValueError("Reset requires an empty Recovery transaction page")
        nxsb = headers[BLOCK:]
        validate_superblock(nxsb, layout.data_pages)
        if reset:
            _require_single_slot(target)

    for number, batch in enumerate(system_batches, 1):
        if progress:
            progress(f"[EDL] System {number}/{len(system_batches)}  LBA {batch.lba}")
        mismatch = _mismatch(target, plan, batch)
        if mismatch is None:
            continue
        if not install:
            raise ValueError(f"Installed System differs at LBA {mismatch}. EFI {plan.action} requires the same build.")
        if system is None:
            raise ValueError(f"Installed System differs at LBA {mismatch}. "
                             "Supply the matching System XZ image to install.")
        _program(target, plan, batch)

    plan.check_inputs()
    if install:
        target.put("Recovery transaction", transaction, bytes(BLOCK))
    elif reset:
        check_data()
    if progress:
        progress("[EDL] Writing and verifying EFI")
    for batch in efi_batches:
        _program(target, plan, batch)
    if install:
        plan.check_inputs()
        target.put("backup GPT", tail, plan.payload(mirror))
        target.put("primary GPT", 0, plan.payload(main))
    check_gpt()
    if not install:
        check_data()
    plan.check_inputs()
    return dict(storage=plan.storage, action=plan.action, records=len(records),
                sector_size=sector, sector_count=layout.sector_count,
                read_bytes=target.read_bytes, written_bytes=target.written_bytes,
                matched_bytes=sum(record.size for record in records) - target.written_bytes)


@contextmanager
def _target(storage, inputs, edl, loader, location, work, progress):
    with tempfile.TemporaryDirectory(prefix="storage-edl-", dir=work) as folder:
        scratch = Path(folder)
        with deployment_session(storage, edl, loader, location, scratch) as session:
            layout = session.namespace.layout
            target = _Target(session, layout, scratch, inputs)
            if progress:
                progress(f"[EDL] {storage} {layout.sector_count} × {layout.sector_size} bytes")
            target.check_inputs()
            yield target


def deploy(storage: str, action: str, *, esp: Path, system: SystemReader | None, digests: bytes,
           edl: Path, loader: Path, location, work: Path, progress=print) -> dict:
    """按计划部署后复位。首装缺少 XZ 时，盘上 System 必须逐片匹配才能发布 EFI 和 GPT。"""
    if action not in ACTIONS:
        raise ValueError("Expected install, update, repair or reset")
    inputs = {esp: _revision(esp)}
    with _target(storage, inputs, edl, loader, location, work, progress) as target:
        fingerprint = target.namespace.fingerprint
        plan = build_storage_plan(target.layout, fingerprint, action=action, esp=esp,
                                  system=system, digests=digests)
        target.check_inputs()
        if (plan.storage, plan.action, plan.fingerprint) != (storage, action, fingerprint):
            raise ValueError("EDL plan differs from the selected target or operation")
        return _execute(target, plan, system, progress)


def bootstrap(storage: str, *, esp: Path, edl: Path, loader: Path, location, work: Path,
              progress=print) -> dict:
    """独立安装包的引导阶段。只发布事务页、调用方准备的 EFI 和双 GPT。"""
    import cable_edl

    inputs = {esp: cable_edl._esp_revision(esp)}
    with _target(storage, inputs, edl, loader, location, work, progress) as target:
        cable_edl._install(target, esp)
        return dict(storage=storage, sector_size=target.layout.sector_size,
                    sector_count=target.layout.sector_count, read_bytes=target.read_bytes,
                    written_bytes=target.written_bytes)
