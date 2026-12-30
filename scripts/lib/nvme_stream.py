"""Q8B UEFI NVMe v1 安装计划。仅按已核验的本地文件版本提供写入片段。"""
from __future__ import annotations

from dataclasses import dataclass, field
from functools import lru_cache
import hashlib
from pathlib import Path
from struct import Struct
from types import MappingProxyType
from typing import Mapping

from apfs_partition import validate_superblock
from nvme_install import _check_inputs, _data_runs, _digest, _open_input, _revision
from nvme_layout import NvmeLayout
from shngroot import IMAGE_SHA256
from ufs_layout import ALIGN, BLOCK, EARLY_LOG


HEADER = Struct("<8sIIIIQ32s")
ENTRY = Struct("<QII32s")
CHUNK = 8 << 20
MAX_RECORDS = 8192
CHECK, WRITE, ZERO = 2, 3, 4


@dataclass(frozen=True)
class Record:
    lba: int
    size: int
    op: int
    digest: bytes
    # Only GPT copies are kept inline. File offsets refer to the compact source.
    source: Path | bytes | None = field(default=None, repr=False)
    offset: int = 0


@dataclass(frozen=True)
class Plan:
    manifest: bytes
    commit: int
    records: tuple[Record, ...]
    _inputs: Mapping[Path, tuple] = field(repr=False)

    def check_inputs(self) -> None:
        _check_inputs(self._inputs)

    def payload(self, index: int) -> bytes:
        """Reopen each requested WRITE independently, including on retry."""
        if type(index) is not int or not 0 <= index < len(self.records):
            raise ValueError("Invalid NVMe plan index")
        record = self.records[index]
        if record.op != WRITE:
            raise ValueError("Only WRITE records have a payload")
        self.check_inputs()
        if isinstance(record.source, bytes):
            payload = record.source
        else:
            with _open_input(record.source, self._inputs[record.source]) as source:
                source.seek(record.offset)
                payload = source.read(record.size)
        if len(payload) != record.size or hashlib.sha256(payload).digest() != record.digest:
            raise ValueError(f"NVMe payload differs from plan at index {index}")
        self.check_inputs()
        return payload


@lru_cache(maxsize=16)
def _zero_digest(size):
    return hashlib.sha256(bytes(size)).digest()


@dataclass
class _Index:
    layout: NvmeLayout
    records: list[Record] = field(default_factory=list)

    def add(self, record):
        if len(self.records) >= MAX_RECORDS:
            raise ValueError("Too many NVMe plan records")
        sectors, remainder = divmod(record.size, self.layout.sector_size)
        if (not 0 < record.size <= CHUNK or remainder or record.lba < 0
                or record.lba + sectors > self.layout.sector_count):
            raise ValueError(f"Invalid NVMe plan range at LBA {record.lba}")
        self.records.append(record)

    def image(self, path, source, first, size, *, offset=0, check=False, aggregate=None):
        """Index one contiguous image range. first is in layout blocks, offset in file bytes."""
        source.seek(offset)
        for pos in range(0, size, CHUNK):
            length = min(CHUNK, size - pos)
            digest = bytes.fromhex(_digest(source, length, aggregate=aggregate))
            op = CHECK if check else WRITE
            if not check and digest == _zero_digest(length):
                op = ZERO
            lba = (first * BLOCK + pos) // self.layout.sector_size
            self.add(Record(lba, length, op, digest, path, offset + pos))

    def data(self, path, revision, runs):
        layout = self.layout
        scale = BLOCK // layout.sector_size
        for first in (EARLY_LOG, layout.log_first, layout.store_first):
            self.add(Record(first * scale, BLOCK, ZERO, _zero_digest(BLOCK)))
        with _open_input(path, revision) as source:
            nx_offset = runs[0][2]
            source.seek(nx_offset)
            nxsb = source.read(BLOCK)
            validate_superblock(nxsb, layout.data_pages)
            for first, count, offset in runs:
                # Block zero may share its RAW run with the following pages.
                skip = 1 if first == 0 else 0
                self.image(path, source, layout.store_first + first + skip,
                           (count - skip) * BLOCK, offset=offset + skip * BLOCK)
            self.add(Record(layout.store_first * scale, BLOCK, WRITE,
                            hashlib.sha256(nxsb).digest(), path, nx_offset))


def build_plan(layout: NvmeLayout, identity: bytes, system: Path, esp: Path, data: Path | None,
               *, update: bool, verified_inputs: dict) -> Plan:
    """Bind the caller's verified system, EFI and receipts to a native-LBA plan.

    A freshly generated Data image may be absent from verified_inputs. Pin its
    revision before validating the sparse container and unconfigured template.
    """
    if not isinstance(layout, NvmeLayout) or type(update) is not bool:
        raise ValueError("Expected an NVMe layout and a boolean update mode")
    if not isinstance(identity, bytes) or len(identity) != 32 or not any(identity):
        raise ValueError("Expected a nonzero 32-byte NVMe fingerprint")
    if update != (data is None) or (data is not None and not isinstance(data, Path)):
        raise ValueError("APFS Data must be supplied only for installation")
    if (not isinstance(verified_inputs, dict) or not all(isinstance(p, Path) for p in verified_inputs)
            or system not in verified_inputs or esp not in verified_inputs):
        raise ValueError("Missing verified NVMe system or EFI input")
    inputs = dict(verified_inputs)
    if data is not None:
        inputs.setdefault(data, _revision(data))
    _check_inputs(inputs)
    system_size = layout.root_blocks * BLOCK
    esp_size = layout.efi_blocks * BLOCK
    if inputs[system][2] != system_size or inputs[esp][2] != esp_size:
        raise ValueError("Invalid NVMe system or EFI size")
    if data is not None:
        runs = _data_runs(data, layout.data_pages, inputs[data][2])
        if len(runs) == 1 and runs[0][1] == 1:
            raise ValueError("Missing APFS RAW blocks after the NXSB")
        _check_inputs(inputs)

    sector = layout.sector_size
    index = _Index(layout)
    primary, backup = layout.gpt()
    tail = layout.sector_count - len(backup) // sector
    gpt_op = CHECK if update else WRITE
    main = Record(0, len(primary), gpt_op, hashlib.sha256(primary).digest(), primary)
    mirror = Record(tail, len(backup), gpt_op, hashlib.sha256(backup).digest(), backup)
    if update:
        index.add(main)
        index.add(mirror)
    whole = hashlib.sha256()
    with _open_input(system, inputs[system]) as source:
        index.image(system, source, layout.system_first, system_size, check=update, aggregate=whole)
    if whole.hexdigest() != IMAGE_SHA256:
        raise ValueError("Invalid SHNGROOT system SHA-256")
    if data is not None:
        index.data(data, inputs[data], runs)

    commit = len(index.records)
    with _open_input(esp, inputs[esp]) as source:
        index.image(esp, source, ALIGN, esp_size)
    if len(index.records) - commit != 64:
        raise ValueError("Expected 64 NVMe EFI records")
    if not update:
        index.add(mirror)
        index.add(main)
    _check_inputs(inputs)
    records = tuple(index.records)
    header = HEADER.pack(b"Q8BNVI01", 2 if update else 1, len(records), commit,
                         sector, layout.sector_count, identity)
    body = b"".join(ENTRY.pack(r.lba, r.size, r.op, r.digest) for r in records)
    return Plan(header + body, commit, records, MappingProxyType(inputs))
