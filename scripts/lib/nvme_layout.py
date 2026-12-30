"""Q8B 独立 NVMe 系统盘的离线布局，使用 Python 3.9+ 标准库。

sector_size 为命名空间的逻辑扇区字节数（512 或 4096），sector_count 为实际扇区总数。
data_bytes 以字节计。system_first、store_first、log_first、efi_blocks、
root_blocks、data_pages 和 partitions() 中的 LBA 与长度均沿用 FULL 的
4 KiB 单位，分区末 LBA 包含在范围中。root_blocks 仅计系统镜像。

四个分区沿用 FULL 的类型和 GUID。调用方须另行核对父盘设备路径和
NVMe 命名空间，固定的整盘 GUID 仅标识本布局。

格式依据为 UEFI 2.11 §5.2.3、§5.3，编码复用 ./ufs_layout.py。
https://uefi.org/specs/UEFI/2.11/05_GUID_Partition_Table_Format.html
"""
from dataclasses import dataclass
import struct
from uuid import UUID
import zlib

from ufs_layout import ALIGN, BLOCK, FULL, PartitionLayout


DISK_ID = UUID("0e84a0e9-934e-4fd8-bc73-96b7c08338ac")


@dataclass(frozen=True)
class NvmeLayout(PartitionLayout):
    """按真实扇区数规划整盘，保留至少一个完整 MiB 的 Data 空间。"""

    sector_size: int
    sector_count: int

    efi_blocks = FULL.efi_blocks
    root_blocks = FULL.root_blocks
    log_blocks = FULL.log_blocks

    def __post_init__(self):
        if type(self.sector_size) is not int or self.sector_size not in (512, BLOCK):
            raise ValueError("NVMe sector size must be 512 or 4096 bytes")
        max_sectors = ((1 << 64) - 1) // self.sector_size
        if type(self.sector_count) is not int or not 0 < self.sector_count <= max_sectors:
            raise ValueError("Invalid NVMe sector count or 64-bit byte capacity overflow")
        if self.data_pages <= 0:
            raise ValueError("NVMe namespace too small for the Q8B partitions")

    @property
    def log_first(self) -> int:
        """日志前为 Data，日志后保留 1 MiB 加盘尾不足 1 MiB 的余量。"""
        whole_mib = self.sector_count * self.sector_size // (ALIGN * BLOCK)
        return (whole_mib - 1) * ALIGN - self.log_blocks

    def gpt(self) -> tuple[bytes, bytes]:
        """返回从 LBA 0 开始的主表（含保护 MBR）和以物理末 LBA 结束的备表。

        按原生扇区寻址。先写备表至 sector_count - len(backup) // sector_size，
        再发布主表。读回时各取原长度的字节。
        """
        return self._gpt(self.sector_size, self.sector_count * self.sector_size, DISK_ID)

    def validate_gpt(self, primary: bytes, backup: bytes) -> None:
        """校验两份完整读回。成功返回 None，长度、CRC、几何或身份不符抛出 ValueError。"""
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
                raise ValueError(f"NVMe {name} GPT header CRC32 mismatch")
            if zlib.crc32(table) != struct.unpack_from("<I", header, 88)[0]:
                raise ValueError(f"NVMe {name} GPT entries CRC32 mismatch")
            # Bind the MBR, reciprocal LBAs, disk GUID, every slot and reserved byte.
            if actual != expected:
                raise ValueError(f"NVMe {name} GPT geometry or identity mismatch")
