#!/usr/bin/env python3
"""离线只读核验 Q8B 双系统 LUN0 的五段完整备份及采集前基线。"""
import argparse
from contextlib import ExitStack, contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
from uuid import UUID
import zlib


BLOCK = 4096
TOTAL = 31_246_336
# 固定为原双系统分区。清单只提供核对值，不能指定要打开的路径或读取范围。
IMAGES = (
    ("first.img", 0, 256),
    ("efi.img", 256, 65_536),
    ("ubuntu.img", 65_792, 23_592_960),
    ("userdata.img", 23_658_752, 7_587_328),
    ("last.img", 31_246_080, 256),
)
STORE = 28_362_415
PAGES = 2_621_440
BUFFER = 4 << 20
EFI = UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
LINUX = UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4").bytes_le
PARTITIONS = (("efi", EFI), ("rootfs", LINUX), ("userdata", LINUX))


def require(condition, message):
    if not condition:
        raise ValueError(message)


def snapshot(info):
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


@contextmanager
def directory(path):
    # 逐级打开，避免父目录软链和检查后换链。保留 .. 的真实路径语义。
    flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW
    fd = os.open(path.anchor or ".", flags)
    try:
        components = path.parts[1:] if path.anchor else path.parts
        for component in components:
            info = os.stat(component, dir_fd=fd, follow_symlinks=False)
            require(stat.S_ISDIR(info.st_mode), "备份路径必须逐级为目录，禁止符号链接")
            child = os.open(component, flags, dir_fd=fd)
            os.close(fd)
            fd = child
        yield fd
    finally:
        os.close(fd)


@contextmanager
def inputs(path, meta_blocks):
    sizes = {"before.json": None, "lun0.json": None, "primary.bin": 6 * BLOCK,
             "secondary.bin": 5 * BLOCK, "store-meta.bin": meta_blocks * BLOCK}
    sizes.update({name: count * BLOCK for name, _, count in IMAGES})
    with directory(path) as parent, ExitStack() as stack:
        files = {}
        original = {}
        for name, expected in sizes.items():
            try:
                info = os.stat(name, dir_fd=parent, follow_symlinks=False)
                require(stat.S_ISREG(info.st_mode), f"{name} 必须是普通文件，禁止符号链接")
                if expected is not None:
                    require(info.st_size == expected, f"{name} 长度与备份范围不符")
                fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | os.O_NOCTTY, dir_fd=parent)
                stack.callback(os.close, fd)
                original[name] = snapshot(info)
                require(snapshot(os.fstat(fd)) == original[name], f"{name} 打开期间发生变化")
                files[name] = fd
            except OSError as error:
                raise ValueError(f"{name} 缺失或无法安全打开") from error
        yield files
        # 持有原文件描述符直至全盘校验结束，同时检查目录内文件被换名替换的情形。
        with directory(path) as current:
            require(os.path.samestat(os.fstat(parent), os.fstat(current)), "核验期间备份目录被替换")
            for name, fd in files.items():
                info = os.stat(name, dir_fd=current, follow_symlinks=False)
                require(original[name] == snapshot(os.fstat(fd)) == snapshot(info), f"{name} 核验期间发生变化")


def read_exact(fd, offset, size):
    data = os.pread(fd, size, offset)
    require(len(data) == size, "备份文件短读")
    return data


def unique_fields(pairs):
    result = dict(pairs)
    require(len(result) == len(pairs), "JSON 含重复字段")
    return result


def manifest(files, name):
    fd = files[name]
    size = os.fstat(fd).st_size
    require(0 < size <= 64 << 20, f"{name} 清单长度异常")
    raw = read_exact(fd, 0, size)
    try:
        record = json.loads(raw.decode("utf-8"), object_pairs_hook=unique_fields)
    except (ValueError, RecursionError) as error:
        raise ValueError(f"{name} JSON 无效或含重复字段") from error
    require(isinstance(record, dict), f"{name} 必须为对象")
    return record


def check_fields(record, label, **expected):
    require(isinstance(record, dict), f"{label} 记录无效")
    for key, value in expected.items():
        require(type(record.get(key)) is type(value) and record[key] == value, f"{label} 的 {key} 不符")


def digest(record, key="sha256"):
    value = record.get(key)
    require(isinstance(value, str) and re.fullmatch("[0-9a-fA-F]{64}", value), f"{key} 摘要格式无效")
    return value.lower()


def check_plan(before, disk):
    check_fields(before, "before.json", lun=0, sector=BLOCK, blocks=TOTAL, model="Radxa Dragon Q8B")
    check_fields(disk, "lun0.json", lun=0, block_size=BLOCK, total_blocks=TOTAL)
    digest(disk)
    digest(before, "store_sha256")
    hashes = before.get("sha256")
    require(isinstance(hashes, dict), "before.json 缺少基线摘要")
    for name in ("primary.bin", "secondary.bin", "store-meta.bin", "efi.img"):
        digest(hashes, name)
    images = disk.get("images")
    require(isinstance(images, list) and len(images) == len(IMAGES), "必须完整列出五段镜像")
    position = 0
    for image, (name, first, count) in zip(images, IMAGES):
        check_fields(image, name, name=name, first=first, count=count)
        require(first == position, "LUN0 分段不连续")
        position += count
        digest(image)
        if "chunks" in image:
            chunks = image["chunks"]
            require(isinstance(chunks, list) and chunks, f"{name} 的 chunks 为空或无效")
            lba = first
            for chunk in chunks:
                check_fields(chunk, f"{name} 分块", lba=lba)
                length = chunk.get("count")
                require(type(length) is int and 0 < length <= position - lba, f"{name} 分块范围无效")
                digest(chunk)
                lba += length
            require(lba == position, f"{name} 分块未完整覆盖")
    require(position == TOTAL, "LUN0 总长度不符")
    require(digest(images[1]) == digest(hashes, "efi.img"), "efi.img 与采集前摘要不符")


def check_gpt(primary, secondary, layout):
    require(primary[510:512] == b"\x55\xaa" and primary[450] == 0xEE
            and struct.unpack_from("<II", primary, 454) == (1, TOTAL - 1)
            and not any(primary[462:510]), "保护 MBR 无效")
    require(isinstance(layout, str), "before.json 缺少 diskLayout")
    ids = re.findall(r"(?m)^Disk identifier \(GUID\):\s*([0-9a-fA-F-]{36})\s*$", layout)
    require(len(ids) == 1, "diskLayout 缺少唯一的磁盘 GUID")
    disk_id = primary[BLOCK + 56:BLOCK + 72]
    require(any(disk_id) and str(UUID(bytes_le=disk_id)) == ids[0].lower(), "GPT 磁盘 GUID 与基线不符")
    entries = primary[2 * BLOCK:]
    for label, header, table, current, other, table_lba in (
            ("主", primary[BLOCK:BLOCK + 92], entries, 1, TOTAL - 1, 2),
            ("备", secondary[4 * BLOCK:4 * BLOCK + 92], secondary[:4 * BLOCK], TOTAL - 1, 1, TOTAL - 5)):
        signature, revision, size, crc, reserved = struct.unpack_from("<8s4I", header)
        require((signature, revision, size, reserved) == (b"EFI PART", 0x10000, 92, 0), f"{label} GPT 头无效")
        require(crc == zlib.crc32(header[:16] + bytes(4) + header[20:]), f"{label} GPT 头 CRC32 不符")
        require(struct.unpack_from("<4Q16sQII", header, 24)
                == (current, other, 6, TOTAL - 6, disk_id, table_lba, 128, 128),
                f"{label} GPT 位置、容量或身份不符")
        require(struct.unpack_from("<I", header, 88)[0] == zlib.crc32(table), f"{label} GPT 条目 CRC32 不符")
    require(entries == secondary[:4 * BLOCK], "主备 GPT 分区表不一致")
    guids = {bytes(16), disk_id}
    for index, (label, kind) in enumerate(PARTITIONS):
        _, first, count = IMAGES[index + 1]
        actual, guid, start, end, _, name = struct.unpack_from("<16s16sQQQ72s", entries, index * 128)
        require(actual == kind and guid not in guids and (start, end) == (first, first + count - 1)
                and name == label.encode("utf-16le").ljust(72, b"\0"), f"GPT {label} 分区与备份范围或身份不符")
        guids.add(guid)
    require(not any(entries[len(PARTITIONS) * 128:]), "GPT 存在额外分区")


def check_esp(fd):
    boot = read_exact(fd, 0, 512)
    bps, cluster, reserved, fats, root_entries, small = struct.unpack_from("<HBHBHH", boot, 11)
    large, fat_size, flags, version, root = struct.unpack_from("<IIHHI", boot, 32)
    # 小型 FAT32 夹具可能使用 BPB_TotSec16，原盘 ESP 容量只能用 TotSec32 表示。
    sectors = small or large
    require(boot[510:] == b"\x55\xaa" and boot[82:90] == b"FAT32   " and bps == 512
            and sectors * bps == IMAGES[1][2] * BLOCK and not (small and large) and not (root_entries or version)
            and boot[22:24] == bytes(2), "ESP FAT32 签名、容量或扇区格式不符")
    require(cluster in (1, 2, 4, 8, 16, 32, 64, 128) and reserved and fats in (1, 2), "ESP FAT32 BPB 无效")
    clusters = (sectors - reserved - fats * fat_size) // cluster
    require(2 <= root < clusters + 2 <= fat_size * bps // 4, "ESP FAT32 根目录或 FAT 容量无效")
    active = flags & 0xF if flags & 0x80 else 0
    require(active < fats, "ESP FAT32 活动表索引无效")
    entry = (reserved + active * fat_size) * bps + root * 4
    link = int.from_bytes(read_exact(fd, entry, 4), "little") & 0x0FFFFFFF
    require(link >= 0x0FFFFFF8 or (2 <= link < clusters + 2 and link != root), "ESP FAT32 根目录簇未分配或损坏")


def crc32c(data):
    # ext4 超级块采用初值全 1 的 CRC32C，存储时直接保留累加值。
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc


def check_ext4(fd):
    primary = read_exact(fd, 1024, 1024)
    compat, incompat, readonly = struct.unpack_from("<III", primary, 0x5C)
    blocks = struct.unpack_from("<I", primary, 4)[0]
    if incompat & 0x80:
        blocks += struct.unpack_from("<I", primary, 0x150)[0] << 32
    first, log_size = struct.unpack_from("<II", primary, 0x14)
    per_group = struct.unpack_from("<I", primary, 0x20)[0]
    require(first == 0 and log_size == 2 and 0 < per_group < blocks <= IMAGES[2][2] and per_group <= BLOCK * 8,
            "Ubuntu ext4 容量或块组无效")
    identity = primary[0x68:0x78]
    require(any(identity) and incompat & 0x40 and not incompat & 0x8, "Ubuntu ext4 身份或特性无效")
    require(struct.unpack_from("<H", primary, 0x3A)[0] == 1 and not incompat & 4,
            "Ubuntu ext4 未干净卸载、有错误或需要日志恢复")
    # 常规及 sparse_super 都在组 1 保留副本。sparse_super2 显式指定副本组。
    groups = (blocks + per_group - 1) // per_group
    backups = struct.unpack_from("<II", primary, 0x24C) if compat & 0x200 else (1,)
    copies = [0] + [group for group in backups if group not in (0, 0xFFFFFFFF)]
    require(all(group < groups for group in copies), "Ubuntu ext4 备用超级块超出文件系统")
    for group in copies:
        data = primary if group == 0 else read_exact(fd, group * per_group * BLOCK, 1024)
        require(data[0x38:0x3A] == b"\x53\xef" and data[0x68:0x78] == identity
                and struct.unpack_from("<H", data, 0x5A)[0] == group and data[0x18:0x1C] == primary[0x18:0x1C],
                "Ubuntu ext4 超级块签名、组号或 UUID 不符")
        if readonly & 0x400:
            require(data[0x175] == 1 and crc32c(data[:0x3FC]) == struct.unpack_from("<I", data, 0x3FC)[0],
                    "Ubuntu ext4 超级块 CRC32C 不符")


def check_baseline(files, before, meta_blocks):
    def compare(name, source, offset, count):
        data = read_exact(files[name], 0, count * BLOCK)
        require(hashlib.sha256(data).hexdigest() == digest(before["sha256"], name), f"{name} 基线摘要不符")
        require(data == read_exact(files[source], offset * BLOCK, len(data)), f"{source} 与 {name} 不一致")
        return data

    primary = compare("primary.bin", "first.img", 0, 6)
    secondary = compare("secondary.bin", "last.img", IMAGES[-1][2] - 5, 5)
    check_gpt(primary, secondary, before.get("diskLayout"))
    check_esp(files["efi.img"])
    check_ext4(files["ubuntu.img"])
    meta = compare("store-meta.bin", "userdata.img", STORE - IMAGES[3][1], meta_blocks)
    magic, version, size, pages, seed, generation, crc = struct.unpack_from("<8sIIQ32sII", meta)
    require((magic, version, size, pages) == (b"SHNGDATA", 1, 64, PAGES) and any(seed) and generation
            and crc == zlib.crc32(meta[:60]) and any(meta[BLOCK:]), "SHNGDATA 头、位图或 CRC32 无效")


def hash_images(files, disk, data_end):
    # 每个镜像顺序读取一遍。分块边界和 Data 窗口都按全盘绝对 LBA 计算。
    whole = hashlib.sha256()
    store = hashlib.sha256()
    for image in disk["images"]:
        name = image["name"]
        segment = hashlib.sha256()
        offset = 0
        for chunk in image.get("chunks", [image]):
            remaining = chunk["count"] * BLOCK
            partial = hashlib.sha256() if "chunks" in image else None
            while remaining:
                buf = read_exact(files[name], offset, min(remaining, BUFFER))
                whole.update(buf)
                segment.update(buf)
                if partial is not None:
                    partial.update(buf)
                start = image["first"] * BLOCK + offset
                left = max(0, STORE * BLOCK - start)
                right = min(len(buf), data_end * BLOCK - start)
                if left < right:
                    store.update(memoryview(buf)[left:right])
                offset += len(buf)
                remaining -= len(buf)
            if partial is not None:
                require(partial.hexdigest() == digest(chunk), f"{name} 分块 SHA-256 不符，LBA {chunk['lba']}")
        require(segment.hexdigest() == digest(image), f"{name} SHA-256 不符")
        print(f"{name}  LBA {image['first']} + {image['count']}  SHA-256 {segment.hexdigest()}", flush=True)
    require(whole.hexdigest() == digest(disk), "LUN0 拼接全盘 SHA-256 不符")
    return whole.hexdigest(), store.hexdigest()


def verify_backup(path):
    meta_blocks = 1 + (PAGES + 8 * BLOCK - 1) // (8 * BLOCK)
    data_end = STORE + meta_blocks + PAGES
    require(IMAGES[3][1] <= STORE < data_end <= IMAGES[4][1], "SHNGDATA 超出 userdata")
    with inputs(Path(path), meta_blocks) as files:
        before = manifest(files, "before.json")
        disk = manifest(files, "lun0.json")
        check_plan(before, disk)
        check_baseline(files, before, meta_blocks)
        whole, store = hash_images(files, disk, data_end)
        require(store == digest(before, "store_sha256"), "SHNGDATA 全区 SHA-256 与采集前不符")
    return whole, store


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--backup", required=True, type=Path, metavar="DIR")
    args = parser.parse_args(argv)
    try:
        whole, store = verify_backup(args.backup)
    except (OSError, ValueError, struct.error) as error:
        message = str(error) if isinstance(error, ValueError) else "备份目录或文件读取失败"
        print(f"[Dualboot Backup] FAIL  {message}", file=sys.stderr)
        return 1
    print(f"[Dualboot Backup] PASS  LUN0 {TOTAL} × {BLOCK} B  五段完整，主备 GPT、FAT32、ext4、SHNGDATA 通过")
    print(f"LUN0 SHA-256      {whole}")
    print(f"SHNGDATA SHA-256  {store}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
