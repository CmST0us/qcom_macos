"""Q8B GPT v3 的实盘几何。原版 ufs_layout.py 是已发布安装包逐字节核验的文件。"""
from dataclasses import dataclass, field
import struct
import zlib

from ufs_layout import ALIGN, BLOCK, FULL, Layout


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
    efi_blocks: int = field(init=False, default=FULL.efi_blocks)
    root_blocks: int = field(init=False, default=FULL.root_blocks)
    log_blocks: int = field(init=False, default=FULL.log_blocks)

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
