"""QcomMacos Recovery 单 ESP 安装介质。布局按声明长度规划，文件内容只消费一遍。"""
from __future__ import annotations

from contextlib import closing
from dataclasses import dataclass
from itertools import chain
import os
from pathlib import Path
import re
import stat
import struct
import tempfile
from typing import Callable, Iterable
from uuid import uuid5

from ufs_layout import ALIGN, BLOCK, DISK_ID, EFI_TYPE, PartitionLayout


SECTOR = 512
MIB = ALIGN * BLOCK
ZERO_MIB = bytes(MIB)
RESERVED = 32 * SECTOR
LABEL = b"Q8B INSTALL"
RECOVERY_ID = uuid5(DISK_ID, "recovery")
EOC = 0x0fffffff
SHORT_CHAR = r"[A-Z0-9!#$%&'()@^_`{}~-]"
SHORT_NAME = re.compile(SHORT_CHAR + r"{1,8}(?:\." + SHORT_CHAR + r"{1,3})?")


@dataclass(frozen=True)
class StreamFile:
    """按 files 的插入顺序调用 chunks 一次，并迭代至结束以触发源端最终校验。"""

    size: int
    chunks: Callable[[], Iterable[bytes]]


def _ceil(size, unit):
    return (size + unit - 1) // unit


@dataclass(frozen=True)
class _Volume(PartitionLayout):
    """复用板端 GPT 编码器。安装介质只有 ESP，末尾的日志保留区长度为零。"""

    efi_blocks: int
    fat_blocks: int
    clusters: int
    log_blocks = 0

    @classmethod
    def plan(cls, used, minimum_bytes):
        if type(minimum_bytes) is not int or minimum_bytes < 0:
            raise ValueError("Invalid minimum image size")
        # 每簇一块。两张 FAT 各有两个保留表项，整盘首尾各留 1 MiB 给 GPT。
        entries = BLOCK // 4
        reserved = RESERVED // BLOCK
        needed = reserved + used + 2 * _ceil(used + 2, entries)
        size = max(512 * MIB, minimum_bytes - 2 * MIB, needed * BLOCK)
        blocks = _ceil(size, MIB) * ALIGN
        # 取满足 fat * entries >= (blocks - reserved - 2 * fat) + 2 的最小整数。
        fat = _ceil(blocks - reserved + 2, entries + 2)
        clusters = blocks - reserved - 2 * fat
        if not used <= clusters <= 0x0fffffee:
            raise ValueError("Image exceeds the FAT32 cluster range")
        return cls(blocks, fat, clusters)

    @property
    def log_first(self):
        return ALIGN + self.efi_blocks

    @property
    def size(self):
        return 2 * MIB + self.efi_blocks * BLOCK

    def partitions(self):
        return [dict(label="Q8B Recovery", first_lba=ALIGN, last_lba=self.log_first - 1,
                     type_guid=str(EFI_TYPE), guid=str(uuid5(RECOVERY_ID, "esp")))]

    def offset(self, cluster):
        return MIB + RESERVED + (2 * self.fat_blocks + cluster - 2) * BLOCK

    def boot(self, used):
        # BPB、FSInfo 和第三个引导扇区在相对 LBA 6..8 有完整副本。
        boot = bytearray(3 * SECTOR)
        boot[:11] = b"\xeb\x58\x90MSWIN4.1"
        struct.pack_into("<HBHBHHBHHHII", boot, 11, SECTOR, BLOCK // SECTOR, RESERVED // SECTOR,
                         2, 0, 0, 0xf8, 0, 63, 255, MIB // SECTOR, self.efi_blocks * BLOCK // SECTOR)
        struct.pack_into("<IHHIHH", boot, 36, self.fat_blocks * BLOCK // SECTOR, 0, 0, 2, 1, 6)
        struct.pack_into("<BxBI11s8s", boot, 64, 0x80, 0x29, RECOVERY_ID.time_low, LABEL, b"FAT32   ")
        free = self.clusters - used
        struct.pack_into("<I", boot, SECTOR, 0x41615252)
        struct.pack_into("<III", boot, SECTOR + 484, 0x61417272, free, used + 2 if free else 0xffffffff)
        for end in range(SECTOR, len(boot) + 1, SECTOR):
            boot[end - 2:end] = b"\x55\xaa"
        return boot


def _directories(files):
    children = {"": []}
    for name in files:
        if not isinstance(name, str) or not all(SHORT_NAME.fullmatch(part) for part in name.split("/")):
            raise ValueError(f"Expected an uppercase FAT 8.3 path: {name!r}")
        parent = ""
        for part in name.split("/")[:-1]:
            path = f"{parent}/{part}" if parent else part
            if path in files:
                raise ValueError(f"File used as directory: {path}")
            if path not in children:
                children[parent].append(path)
                children[path] = []
            parent = path
        children[parent].append(name)
    return children


def _allocate(directories, sizes):
    # 先分配全部目录，再按输入顺序为每个文件分配一段连续簇。
    counts = {}
    for name, children in directories.items():
        entries = len(children) + (2 if name else 1)  # . 和 .. 或根目录卷标
        if entries > 65536:
            raise ValueError(f"Too many FAT directory entries: {name}")
        counts[name] = _ceil(entries * 32, BLOCK)
    for name, size in sizes.items():
        counts[name] = _ceil(size, BLOCK)
    first = {}
    cursor = 2
    for name, count in counts.items():
        first[name] = cursor
        cursor += count
    return first, counts, cursor - 2


def _entry(short, attr, cluster=0, size=0):
    # 使用固定的 FAT 起始日期 1980-01-01，保持可复现。
    return struct.pack("<11sB4xHHH2xHHI", short, attr, 0x21, 0x21, cluster >> 16,
                       0x21, cluster & 0xffff, size)


def _directory(name, children, first, sizes):
    if name:
        parent = name.rpartition("/")[0]
        entries = [_entry(b".          ", 0x10, first[name]),
                   _entry(b"..         ", 0x10, first[parent] if parent else 0)]
    else:
        entries = [_entry(LABEL, 0x08)]
    for child in children:
        base, _, ext = child.rpartition("/")[2].partition(".")
        short = f"{base:8}{ext:3}".encode("ascii")
        size = sizes.get(child)
        if size is None:
            entries.append(_entry(short, 0x10, first[child]))
        else:
            entries.append(_entry(short, 0x20, first[child] if size else 0, size))
    return b"".join(entries)


def _fat(first, counts):
    yield struct.pack("<II", 0x0ffffff8, EOC)
    for name, count in counts.items():
        start = first[name]
        stop = start + count
        # 每批最多 64 KiB 表项，避免把整个系统的簇号展开为 Python 整数列表。
        for pos in range(start, stop, 16384):
            end = min(pos + 16384, stop)
            yield struct.pack(f"<{end - pos}I", *range(pos + 1, end), EOC if end == stop else end)


def _metadata(volume, directories, sizes, first, counts, used):
    primary, backup = volume._gpt(SECTOR, volume.size, RECOVERY_ID)
    yield 0, primary
    yield volume.size - len(backup), backup
    boot = volume.boot(used)
    yield MIB, boot
    yield MIB + 6 * SECTOR, boot
    offset = MIB + RESERVED
    for data in _fat(first, counts):
        yield offset, data
        yield offset + volume.fat_blocks * BLOCK, data
        offset += len(data)
    for name, children in directories.items():
        yield volume.offset(first[name]), _directory(name, children, first, sizes)


def _revision(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError(f"Expected a regular file: {path}")
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


def _destination(output):
    if os.name == "nt":
        reserved = os.path.isreserved(output) if hasattr(os.path, "isreserved") else output.is_reserved()
        if reserved or output.drive.startswith(("\\\\.\\", "\\\\?\\GLOBALROOT")):
            raise ValueError("Reserved image path")
    try:
        return _revision(output)
    except FileNotFoundError:
        return None


def _sources(files, target):
    sizes, revisions = {}, {}
    for name, source in files.items():
        if isinstance(source, Path):
            revision = _revision(source)
            if target and revision[:2] == target[:2]:
                raise ValueError(f"Image would replace input: {source}")
            revisions[source] = revision
            size = revision[2]
        elif isinstance(source, bytes):
            size = len(source)
        elif isinstance(source, StreamFile) and callable(source.chunks):
            size = source.size
        else:
            raise ValueError(f"Invalid recovery source: {name}")
        if type(size) is not int or not 0 <= size <= 1 << 30:
            raise ValueError(f"Invalid recovery file size: {name}")
        sizes[name] = size
    return sizes, revisions


def _chunks(source):
    if isinstance(source, Path):
        with source.open("rb") as stream:
            yield from iter(lambda: stream.read(8 * MIB), b"")
    elif isinstance(source, StreamFile):
        yield from source.chunks()
    else:
        yield source


def _write(image, data):
    # 只写独占新建且已扩到最终长度的文件。按 MiB 比较，避免复制整段或逐字节扫描。
    if len(data) >= MIB:
        blocks, tail = divmod(len(data), MIB)
        if (all(data.startswith(ZERO_MIB, i * MIB) for i in range(blocks))
                and data.count(0, blocks * MIB) == tail):
            image.seek(len(data), os.SEEK_CUR)
            return
    if image.write(data) != len(data):
        raise OSError("Short recovery image write")


def _copy(image, offset, name, source, size):
    # 回读首尾各 64 KiB，覆盖完整的 SYSTEM.IDX 和小型回执。
    image.seek(offset)
    head, tail = bytearray(), bytearray()
    head_end = min(size, 64 << 10)
    tail_start = max(head_end, size - (64 << 10))
    pos = 0
    with closing(_chunks(source)) as chunks:
        for data in chunks:
            if not isinstance(data, bytes) or len(data) > size - pos:
                raise ValueError(f"Invalid or oversized recovery chunk: {name}")
            if pos < head_end:
                head.extend(data[:head_end - pos])
            if pos + len(data) > tail_start:
                tail.extend(data[max(0, tail_start - pos):])
            _write(image, data)
            pos += len(data)
    if pos != size:
        raise ValueError(f"Short recovery source: {name}")
    return [(offset, head), (offset + tail_start, tail)]


def write_image(output: Path, files: dict[str, Path | bytes | StreamFile], *, minimum_bytes: int = 0) -> dict:
    """原子发布普通镜像文件。minimum_bytes 是整盘下限，offsets 从镜像第 0 字节起算。"""
    files = dict(files)
    target = _destination(output)
    directories = _directories(files)
    sizes, revisions = _sources(files, target)
    first, counts, used = _allocate(directories, sizes)
    volume = _Volume.plan(used, minimum_bytes)
    offsets = {name: volume.offset(first[name]) for name in files}
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".recovery-") as folder:
        staged = Path(folder) / "image"
        with staged.open("x+b") as image:
            image.truncate(volume.size)
            for offset, data in _metadata(volume, directories, sizes, first, counts, used):
                image.seek(offset)
                _write(image, data)
            checks = []
            for name, source in files.items():
                checks.extend(_copy(image, offsets[name], name, source, sizes[name]))
            image.flush()
            os.fsync(image.fileno())
            if os.fstat(image.fileno()).st_size != volume.size:
                raise OSError("Recovery image size changed")
            metadata = _metadata(volume, directories, sizes, first, counts, used)
            for offset, data in chain(metadata, checks):
                image.seek(offset)
                if image.read(len(data)) != data:
                    raise OSError(f"Recovery image readback failed at {offset}")
        if any(_revision(path) != revision for path, revision in revisions.items()):
            raise ValueError("Recovery input changed during generation")
        if _destination(output) != target:
            raise ValueError("Recovery output changed during generation")
        staged.replace(output)
    return dict(bytes=volume.size, esp_offset=MIB, esp_bytes=volume.efi_blocks * BLOCK, offsets=offsets)
