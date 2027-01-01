"""Q8B GPT v3 的实盘几何。按设备原生扇区定位备用 GPT。"""
from dataclasses import dataclass, field
import struct
import zlib

from ufs_layout import ALIGN, BLOCK, EFI_BLOCKS, LOG_BLOCKS, ROOT_BLOCKS, Layout


class NativeGeometry:
    """分区以 4 KiB 计，GPT 使用探测得到的原生扇区。"""

    def _check_geometry(self):
        if type(self.sector_size) is not int or self.sector_size not in (512, BLOCK):
            raise ValueError(f"{self.medium} sector size must be 512 or 4096 bytes")
        max_sectors = ((1 << 64) - 1) // self.sector_size
        if type(self.sector_count) is not int or not 0 < self.sector_count <= max_sectors:
            raise ValueError(f"Invalid {self.medium} sector count or 64-bit byte capacity overflow")
        # RootLayout.h checks the aligned 4 KiB end before reading either GPT.
        if self.aligned_end_4k > 1 << 32:
            raise ValueError(f"{self.medium} aligned capacity exceeds the XNU 16 TiB limit")
        if self.log_first <= self.store_first:
            raise ValueError(f"{self.medium} too small for the Q8B partitions")

    @property
    def aligned_end_4k(self) -> int:
        sectors_per_mib = ALIGN * BLOCK // self.sector_size
        return self.sector_count // sectors_per_mib * ALIGN

    @property
    def log_first(self) -> int:
        return self.aligned_end_4k - ALIGN - self.log_blocks

    @property
    def backup_header_native_lba(self) -> int:
        return self.sector_count - 1

    def validate_gpt(self, primary: bytes, backup: bytes) -> None:
        """按探测到的设备几何复算两份 GPT，拒绝混版、错误身份和陈旧盘尾。"""
        main, mirror = self.gpt()
        sector = self.sector_size
        table_bytes = len(mirror) - sector
        # Derive offsets from the target geometry, never from the readback.
        for name, image, expected, header_at, table_at in (
                ("primary", primary, main, sector, 2 * sector),
                ("backup", backup, mirror, table_bytes, 0)):
            if not isinstance(image, (bytes, bytearray, memoryview)) or memoryview(image).nbytes != len(expected):
                raise ValueError(f"Invalid {name} GPT readback length")
            actual = bytes(image)
            header = actual[header_at:header_at + 92]
            table = actual[table_at:table_at + table_bytes]
            header_crc = zlib.crc32(header[:16] + bytes(4) + header[20:])
            if header_crc != struct.unpack_from("<I", header, 16)[0]:
                raise ValueError(f"{self.medium} {name} GPT header CRC32 mismatch")
            if zlib.crc32(table) != struct.unpack_from("<I", header, 88)[0]:
                raise ValueError(f"{self.medium} {name} GPT entries CRC32 mismatch")
            # Bind the MBR, reciprocal LBAs, disk GUID, every slot and reserved byte.
            if actual != expected:
                raise ValueError(f"{self.medium} {name} GPT geometry or identity mismatch")


@dataclass(frozen=True)
class _ProbedUfsLayout(NativeGeometry, Layout):
    """沿用发布版的 UFS GPT、programs 和 XML 编码，只有实测总块数可变。"""

    medium = "UFS"
    sector_size = BLOCK
    efi_blocks: int = field(init=False, default=EFI_BLOCKS)
    root_blocks: int = field(init=False, default=ROOT_BLOCKS)
    log_blocks: int = field(init=False, default=LOG_BLOCKS)

    @property
    def sector_count(self) -> int:
        return self.total

    def __post_init__(self):
        self._check_geometry()
        # UFS READ(10) and edl-ng must also reach the unrounded backup header.
        if self.backup_header_native_lba > 0xffffffff:
            raise ValueError("UFS backup GPT exceeds the 32-bit LBA range")

    def _entries(self, sector):
        # Only the fixed QEMU fixture may override the LUN's native sector size.
        if type(sector) is not int or sector != BLOCK:
            raise ValueError("Probed UFS GPT requires 4096-byte sectors")
        return super()._entries(sector)


def ufs_layout_from_probe(*, mem_type: str, lun: int, block_size: int, total_blocks: int) -> _ProbedUfsLayout:
    """用已确认唯一目标的只读探测结果预演布局。调用方负责控制器、身份及写入授权。

    total_blocks 是 LUN 0 的实际块数。原始 READ CAPACITY 末 LBA 及其饱和值不能直接作为块数。
    """
    if (type(mem_type) is not str or mem_type.lower() != "ufs" or type(lun) is not int or lun != 0
            or type(block_size) is not int or block_size != BLOCK):
        raise ValueError("Expected a UFS LUN 0 probe with 4096-byte blocks")
    return _ProbedUfsLayout(total=total_blocks)


def native_layout(storage, sector_size, sector_count):
    if storage == "ufs":
        return ufs_layout_from_probe(mem_type=storage, lun=0, block_size=sector_size, total_blocks=sector_count)
    if storage == "nvme":
        from nvme_layout import NvmeLayout
        return NvmeLayout(sector_size, sector_count)
    raise ValueError("Choose ufs or nvme")


def describe(storage, disk):
    """Report native LBAs, including the actual non-rounded end of the disk."""
    import re

    if not disk:
        return dict(storage=storage, geometry="probe", efi_bytes=EFI_BLOCKS * BLOCK,
                    system_bytes=ROOT_BLOCKS * BLOCK, data_bytes="remaining", log_bytes=LOG_BLOCKS * BLOCK,
                    hint="--disk SIZE:COUNT")
    match = re.fullmatch(r"(512|4096):([1-9][0-9]{0,19})(?::[0-9a-fA-F]{64})?", disk)
    if not match:
        raise ValueError("Use --disk SIZE:COUNT with the native sector size and count")
    layout = native_layout(storage, int(match[1]), int(match[2]))
    scale = BLOCK // layout.sector_size
    parts = []
    for part in layout.partitions():
        first = scale * part["first_lba"]
        sectors = scale * part["sectors"]
        parts.append(dict(label=part["label"], first_lba=first, last_lba=first + sectors - 1, sectors=sectors))
    return dict(storage=storage, sector_size=layout.sector_size, total_sectors=layout.sector_count,
                backup_header_lba=layout.backup_header_native_lba, data_bytes=layout.data_bytes, partitions=parts)


if __name__ == "__main__":
    import argparse
    import json

    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("storage", choices=("ufs", "nvme"))
    parser.add_argument("--disk")
    args = parser.parse_args()
    try:
        print(json.dumps(describe(args.storage, args.disk), indent=2))
    except ValueError as error:
        parser.error(str(error))
