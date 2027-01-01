"""Q8B 独立 NVMe 系统盘的离线布局，使用 Python 3.9+ 标准库。

sector_size 为命名空间的逻辑扇区字节数（512 或 4096），sector_count 为实际扇区总数。
data_bytes 以字节计。system_first、store_first、log_first、efi_blocks、
root_blocks、data_pages 和 partitions() 中的 LBA 与长度均使用
4 KiB 单位，分区末 LBA 包含在范围中。root_blocks 仅计系统镜像。

四个分区共用 GPT v3 的类型和 GUID。按 XNU 的 4 KiB 对齐块数上限检查容量。
固定的整盘 GUID 仅标识本布局，调用方须另行核对父盘设备路径、NVMe 命名空间与通道寻址能力。

格式依据为 UEFI 2.11 §5.2.3、§5.3，编码复用 ./ufs_layout.py。
https://uefi.org/specs/UEFI/2.11/05_GUID_Partition_Table_Format.html
"""
from dataclasses import dataclass
from uuid import UUID

from storage_geometry import NativeGeometry
from ufs_layout import EFI_BLOCKS, LOG_BLOCKS, ROOT_BLOCKS, PartitionLayout


DISK_ID = UUID("0e84a0e9-934e-4fd8-bc73-96b7c08338ac")


@dataclass(frozen=True)
class NvmeLayout(NativeGeometry, PartitionLayout):
    """按真实扇区数规划整盘，保留至少一个完整 MiB 的 Data 空间。"""

    sector_size: int
    sector_count: int

    medium = "NVMe"
    efi_blocks = EFI_BLOCKS
    root_blocks = ROOT_BLOCKS
    log_blocks = LOG_BLOCKS

    def __post_init__(self):
        self._check_geometry()

    def gpt(self) -> tuple[bytes, bytes]:
        """返回从 LBA 0 开始的主表（含保护 MBR）和以物理末 LBA 结束的备表。

        按原生扇区寻址。先写备表至 sector_count - len(backup) // sector_size，
        再发布主表。读回时各取原长度的字节。
        """
        return self._gpt(self.sector_size, self.sector_count * self.sector_size, DISK_ID)
