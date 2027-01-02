"""Q8B UFS / NVMe 共用的原生 LBA 安装计划，兼容原版 J3 预制 Data 安装包。"""
from __future__ import annotations

from dataclasses import dataclass, field
from functools import lru_cache
import hashlib
from pathlib import Path
from struct import Struct
from types import MappingProxyType
from typing import TYPE_CHECKING, Mapping

from apfs_partition import validate_superblock
from nvme_install import _check_inputs, _data_runs, _digest, _open_input, _revision
from nvme_layout import NvmeLayout
from shngroot import IMAGE_SHA256
from storage_geometry import NativeGeometry
from ufs_layout import ALIGN, BLOCK, EARLY_LOG, LAYOUT_VERSION

if TYPE_CHECKING:
    from recovery_content import SystemReader


HEADER = Struct("<8sIIIIQ32s")
STORAGE_HEADER = Struct("<8sIIIIQII32s")
LEGACY_MAGIC = b"Q8BNVI01"
STORAGE_MAGIC = b"Q8BINS02"
ACTIONS = ("install", "update", "repair", "reset")  # V2 wire values 1..4. V1 accepts only 1..2.
MEDIA = ("ufs", "nvme")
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
    # GPT copies are inline. V2 System offsets address the shared reader.
    source: Path | bytes | None = field(default=None, repr=False)
    offset: int = 0


@dataclass(frozen=True)
class Plan:
    manifest: bytes
    commit: int
    records: tuple[Record, ...]
    _inputs: Mapping[Path, tuple] = field(repr=False)
    _system: SystemReader | None = field(default=None, repr=False, compare=False)

    @property
    def legacy(self) -> bool:
        return self.manifest.startswith(LEGACY_MAGIC)

    @property
    def _header(self) -> tuple:
        if self.legacy:
            return HEADER.unpack_from(self.manifest)
        if self.manifest.startswith(STORAGE_MAGIC):
            return STORAGE_HEADER.unpack_from(self.manifest)
        raise ValueError("Unknown installation plan format")

    @property
    def action(self) -> str:
        mode = self._header[1]
        if not 1 <= mode <= (2 if self.legacy else len(ACTIONS)):
            raise ValueError("Invalid installation mode")
        return ACTIONS[mode - 1]

    @property
    def storage(self) -> str:
        if self.legacy:
            return "nvme"
        medium, version = self._header[6:8]
        if version != LAYOUT_VERSION or not 1 <= medium <= len(MEDIA):
            raise ValueError("Invalid storage medium or layout version")
        return MEDIA[medium - 1]

    @property
    def fingerprint(self) -> bytes:
        return self._header[-1]

    def check_inputs(self) -> None:
        _check_inputs(self._inputs)

    def payload(self, index: int) -> bytes:
        """Read only the requested WRITE, reusing the reader's decoded frame on retry."""
        if type(index) is not int or not 0 <= index < len(self.records):
            raise ValueError("Invalid installation plan index")
        record = self.records[index]
        if record.op != WRITE:
            raise ValueError("Only WRITE records have a payload")
        self.check_inputs()
        if record.source is None:
            if self._system is None:
                raise ValueError("Missing System reader for WRITE")
            # read() checks both the exact length and the pinned range digest.
            payload = self._system.read(record.offset, record.size, digest=record.digest)
            self.check_inputs()
            return payload
        if isinstance(record.source, bytes):
            payload = record.source
        else:
            with _open_input(record.source, self._inputs[record.source]) as source:
                source.seek(record.offset)
                payload = source.read(record.size)
        if len(payload) != record.size or hashlib.sha256(payload).digest() != record.digest:
            raise ValueError(f"Installation payload differs from plan at index {index}")
        self.check_inputs()
        return payload


@lru_cache(maxsize=16)
def _zero_digest(size):
    return hashlib.sha256(bytes(size)).digest()


@dataclass
class _Index:
    layout: NativeGeometry
    records: list[Record] = field(default_factory=list)

    def add(self, record):
        if len(self.records) >= MAX_RECORDS:
            raise ValueError(f"Too many {self.layout.medium} plan records")
        sectors, remainder = divmod(record.size, self.layout.sector_size)
        if (not 0 < record.size <= CHUNK or remainder or record.lba < 0
                or record.lba + sectors > self.layout.sector_count):
            raise ValueError(f"Invalid {self.layout.medium} plan range at LBA {record.lba}")
        self.records.append(record)

    def gpt(self, op):
        primary, backup = self.layout.gpt()
        tail = self.layout.sector_count - len(backup) // self.layout.sector_size
        main = Record(0, len(primary), op, hashlib.sha256(primary).digest(), primary)
        mirror = Record(tail, len(backup), op, hashlib.sha256(backup).digest(), backup)
        return main, mirror

    def chunk(self, first, pos, length, digest, *, check, path=None, offset=0):
        op = CHECK if check else WRITE
        if not check and digest == _zero_digest(length):
            op = ZERO
        lba = (first * BLOCK + pos) // self.layout.sector_size
        self.add(Record(lba, length, op, digest, path, offset + pos))

    def image(self, path, source, first, size, *, offset=0, check=False, aggregate=None):
        """Index one contiguous image range. first is in layout blocks, offset in file bytes."""
        source.seek(offset)
        for pos in range(0, size, CHUNK):
            length = min(CHUNK, size - pos)
            digest = bytes.fromhex(_digest(source, length, aggregate=aggregate))
            self.chunk(first, pos, length, digest, check=check, path=path, offset=offset)

    def plan(self, header, commit, inputs, system=None):
        body = b"".join(ENTRY.pack(r.lba, r.size, r.op, r.digest) for r in self.records)
        return Plan(header + body, commit, tuple(self.records), MappingProxyType(inputs), system)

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
    main, mirror = index.gpt(CHECK if update else WRITE)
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
    header = HEADER.pack(LEGACY_MAGIC, 2 if update else 1, len(index.records), commit,
                         sector, layout.sector_count, identity)
    return index.plan(header, commit, inputs)


def build_storage_plan(layout: NativeGeometry, identity: bytes, *, action: str, esp: Path,
                       system: SystemReader | None, digests: bytes) -> Plan:
    """从发布版 SYSTEM.IDX 生成 TCP4 和 EDL 共用的部署计划。

    首装按需读取 System。仅 EDL 可在首装时传入 None，核对盘上 System 后清事务页。
    更新、修复和重置传入 None，只核对 GPT 和同版 System，写入 EFI。调用方仅在
    首装或重置时提供带 CABLE.RDY 的 EFI，由板端下次启动时制卷。
    """
    # The original standalone Recovery ZIP ships only the V1 dependencies.
    from recovery_usb import SYSTEM_INDEX

    if not isinstance(layout, NativeGeometry):
        raise ValueError("Expected a probed UFS LUN 0 or J3 NVMe layout")
    if not isinstance(identity, bytes) or len(identity) != 32 or not any(identity):
        raise ValueError("Expected a nonzero 32-byte storage fingerprint")
    if action not in ACTIONS or not isinstance(esp, Path):
        raise ValueError("Expected install, update, repair or reset and an EFI image path")
    install = action == "install"

    system_size = layout.root_blocks * BLOCK
    offsets = range(0, system_size, CHUNK)
    if (not isinstance(digests, bytes) or len(digests) != len(offsets) * 32
            or hashlib.sha256(digests).hexdigest() != SYSTEM_INDEX):
        raise ValueError("SYSTEM.IDX differs from the pinned System release")
    esp_size = layout.efi_blocks * BLOCK
    inputs = {esp: _revision(esp, esp_size)}
    if system is not None:
        from recovery_content import SystemReader

        if not install or not isinstance(system, SystemReader):
            raise ValueError("Supply a SystemReader only for installation")
        if (system.size != system_size or system.sha256 != IMAGE_SHA256
                or (system.digests is not None and system.digests != digests)):
            raise ValueError("System reader differs from the pinned release")
        inputs.update(system._revision)
    _check_inputs(inputs)

    index = _Index(layout)
    main, mirror = index.gpt(WRITE if install else CHECK)
    if not install:
        index.add(main)
        index.add(mirror)
    for number, pos in enumerate(offsets):
        digest = digests[number * 32:(number + 1) * 32]
        index.chunk(layout.system_first, pos, min(CHUNK, system_size - pos), digest, check=system is None)
    if install:
        transaction = (layout.store_first - 1) * (BLOCK // layout.sector_size)
        index.add(Record(transaction, BLOCK, ZERO, _zero_digest(BLOCK)))

    commit = len(index.records)
    with _open_input(esp, inputs[esp]) as source:
        index.image(esp, source, ALIGN, esp_size)
    if len(index.records) - commit != 64:
        raise ValueError("Expected 64 EFI records")
    if install:
        index.add(mirror)
        index.add(main)
    _check_inputs(inputs)
    mode = ACTIONS.index(action) + 1
    medium = MEDIA.index(layout.medium.lower()) + 1
    header = STORAGE_HEADER.pack(STORAGE_MAGIC, mode, len(index.records), commit, layout.sector_size,
                                 layout.sector_count, medium, LAYOUT_VERSION, identity)
    return index.plan(header, commit, inputs, system)
