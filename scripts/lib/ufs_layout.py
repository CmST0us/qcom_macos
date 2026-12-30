"""Q8B shared partition map and production UFS LUN 0. Layout LBAs use 4 KiB."""
from dataclasses import dataclass
import struct
from uuid import UUID, uuid5
from xml.etree import ElementTree as ET
import zlib

BLOCK = 4096
LAYOUT_VERSION = 3
DATA_IMAGE = "macos-data.simg"
OVERLAY_FIELDS = frozenset(("seed_identity", "data_volume_uuid", "data_uuid", "data_sha256"))
APFS_TYPE = UUID("7C3457EF-0000-11AA-AA11-00306543ECAC")
DISK_ID = UUID("8A4E5138-4200-4D41-834F-533237323032")
EFI_TYPE = UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
EFI_ID = UUID("B8A21CC3-FF53-4AF4-ADB3-672415B8DBDA")
ALIGN = (1 << 20) // BLOCK
EARLY_LOG = 16
ROOT_GUARD = 4 * ALIGN
ARCHIVE = "edl-ng-dist-v1.6.0.zip"
LOADER = "prog_firehose_ddr.elf"
TOOL_PINS = {
    ARCHIVE: "dc062b6c70839ee97d1fa69a93af4df0fd4ceefe2c33d789bb9cda264d7b4571",
    LOADER: "d2397217420d13fc400252e4158726447b2ce75ae87d2a506dd272003b19e8d5",
}
PACKAGE_FILES = ("LICENSE.lz4", "gpt_main0.bin", "gpt_backup0.bin", "zero_4k.bin", "rawprogram0.xml",
                 "patch0.xml", "flash-edl.sh", "flash-fastboot.sh", "esp.img", "userdata-root.img",
                 "rawprogram-install.xml", DATA_IMAGE, "install-ufs.py", "q8b_edl.py", "ufs_layout.py",
                 "ufs_sparse.py", "apfs_partition.py", *TOOL_PINS)


class PartitionLayout:
    """Shared Q8B slots in 4 KiB blocks. Each medium supplies its own log start and disk geometry."""

    @property
    def system_first(self):
        return ALIGN + self.efi_blocks

    @property
    def store_first(self):
        return self.system_first + self.root_blocks + ROOT_GUARD

    @property
    def log_reserve_mib(self):
        return self.log_blocks // ALIGN

    @property
    def data_pages(self):
        return self.log_first - self.store_first

    @property
    def data_bytes(self):
        return self.data_pages * BLOCK

    @property
    def metadata_blocks(self):
        return 0

    @property
    def page_first(self):
        return self.store_first

    def partitions(self):
        """Return four ordered slots with inclusive bounds and the original UFS GUID namespace."""
        parts = []
        for label, first, end in (("efi", ALIGN, self.system_first),
                                  ("macos-system", self.system_first, self.store_first),
                                  ("macos-data", self.store_first, self.log_first),
                                  ("q8b-log", self.log_first, self.log_first + self.log_blocks)):
            role = label.split("-")[-1]
            kind = EFI_TYPE if label == "efi" else uuid5(DISK_ID, "type-" + role)
            if label == "macos-data":
                kind = APFS_TYPE
            ident = EFI_ID if label == "efi" else uuid5(DISK_ID, "part-" + role)
            part = dict(label=label, first_lba=first, last_lba=end - 1, sectors=end - first,
                        type_guid=str(kind).upper(), guid=str(ident).upper())
            if label == "macos-system":
                part.update(image_sectors=self.root_blocks, guard_sectors=ROOT_GUARD)
            parts.append(part)
        return parts

    def store(self):
        return dict(data_mode="native-apfs", store_first_lba=self.store_first, metadata_blocks=self.metadata_blocks,
                    page_first_lba=self.page_first, data_pages=self.data_pages,
                    data_bytes=self.data_bytes, log_reserve_mib=self.log_reserve_mib)

    def _entries(self, sector):
        if sector not in (512, BLOCK):
            raise ValueError("Unsupported GPT sector size")
        scale = BLOCK // sector
        entries = bytearray(128 * 128)
        for index, part in enumerate(self.partitions()):
            struct.pack_into("<16s16sQQQ72s", entries, 128 * index, UUID(part["type_guid"]).bytes_le,
                             UUID(part["guid"]).bytes_le, part["first_lba"] * scale,
                             (part["last_lba"] + 1) * scale - 1, 0, part["label"].encode("utf-16le"))
        return bytes(entries)

    def _gpt(self, sector, capacity_bytes, disk_id, *, legacy_chs=False):
        table = self._entries(sector)
        scale = BLOCK // sector
        last = capacity_bytes // sector - 1
        mirror = last - len(table) // sector
        last_usable = (self.log_first + self.log_blocks) * scale - 1

        def header(current, alternate, entries):
            block = bytearray(sector)
            struct.pack_into("<8sIIIIQQQQ16sQIII", block, 0, b"EFI PART", 0x10000, 92, 0, 0,
                             current, alternate, ALIGN * scale, last_usable,
                             disk_id.bytes_le, entries, 128, 128, zlib.crc32(table))
            struct.pack_into("<I", block, 16, zlib.crc32(block[:92]))
            return bytes(block)

        mbr = bytearray(sector)
        mbr[450] = 0xee
        if not legacy_chs:
            # UEFI 2.11 §5.2.3. NVMe has no CHS geometry. Keep the shipped UFS MBR byte-exact.
            mbr[447:450] = b"\x00\x02\x00"
            mbr[451:454] = b"\xff\xff\xff"
        struct.pack_into("<II", mbr, 454, 1, min(last, 0xffffffff))
        mbr[510:512] = b"\x55\xaa"
        return bytes(mbr) + header(1, last, 2) + table, table + header(last, 1, mirror)


@dataclass(frozen=True)
class Layout(PartitionLayout):
    total: int
    efi_blocks: int
    root_blocks: int
    log_blocks: int

    def __post_init__(self):
        if (any(type(n) is not int or n <= 0 or n % ALIGN
                for n in (self.total, self.efi_blocks, self.root_blocks, self.log_blocks))
                or self.total > 0xffffffff or self.store_first >= self.log_first):
            raise ValueError("Invalid or unaligned UFS partition geometry")

    @property
    def log_first(self):
        return self.total - ALIGN - self.log_blocks

    def entries(self, sector=BLOCK):
        return self._entries(sector)

    def gpt(self, sector=BLOCK):
        # QEMU's virtio disk exposes 512-byte sectors. The real LUN uses 4096.
        return self._gpt(sector, self.total * BLOCK, DISK_ID, legacy_chs=True)

    def programs(self, *, first_install):
        # The target capacity is checked before any writes. Publish the primary GPT last.
        yield "macos-system", "userdata-root.img", self.system_first, self.root_blocks
        yield "EarlyLogClear", "zero_4k.bin", EARLY_LOG, 1
        yield "BootLogClear", "zero_4k.bin", self.log_first, 1
        if first_install:
            yield "macos-data", DATA_IMAGE, self.store_first, self.data_pages
        yield "efi", "esp.img", ALIGN, self.efi_blocks
        yield "BackupGPT", "gpt_backup0.bin", self.total - 5, 5
        yield "PrimaryGPT", "gpt_main0.bin", 0, 6

    def xml(self, *, first_install):
        root = ET.Element("data")
        for label, name, start, count in self.programs(first_install=first_install):
            ET.SubElement(root, "program", SECTOR_SIZE_IN_BYTES=str(BLOCK), file_sector_offset="0",
                          filename=name, label=label, num_partition_sectors=str(count),
                          partofsingleimage="false", physical_partition_number="0",
                          read_back_verify="false", sparse="true" if name == DATA_IMAGE else "false",
                          start_byte_hex=hex(start * BLOCK),
                          start_sector=str(start))
        ET.indent(root)
        return ET.tostring(root, encoding="utf-8", xml_declaration=True) + b"\n"


# 26C5035r SHNGROOT v2. Pin the system slot so a new image cannot move live Data.
FULL = Layout(total=31_246_336, efi_blocks=512 * ALIGN, root_blocks=4_297_728, log_blocks=32 * ALIGN)
NO_PATCH = b'<?xml version="1.0" encoding="utf-8"?>\n<patches/>\n'


if __name__ == "__main__":
    import json
    import sys
    if sys.argv[1:] == ["--data-bytes"]:
        print(FULL.data_bytes)
    elif not sys.argv[1:]:
        print(json.dumps(dict(sector_size=BLOCK, total_sectors=FULL.total,
                              partitions=FULL.partitions(), store=FULL.store()), indent=2))
    else:
        raise SystemExit("Usage: ufs_layout.py [--data-bytes]")
