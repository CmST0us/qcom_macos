"""Check Q8B NVMe geometry and both on-disk GPT copies entirely in memory."""
from binascii import crc32
from dataclasses import replace
from pathlib import Path
import struct
import sys
import unittest
from uuid import UUID

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from nvme_layout import NvmeLayout  # noqa: E402
from storage_tcp import target  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import BLOCK, EARLY_LOG  # noqa: E402


MIB = 1 << 20
TABLE_BYTES = 128 * 128
NVME_GUID = UUID("0e84a0e9-934e-4fd8-bc73-96b7c08338ac").bytes_le


def reseal(image, header_at, table_at):
    """Give a deliberately wrong layout valid entry and header checksums."""
    table = image[table_at:table_at + TABLE_BYTES]
    struct.pack_into("<I", image, header_at + 88, crc32(table))
    struct.pack_into("<I", image, header_at + 16, 0)
    struct.pack_into("<I", image, header_at + 16, crc32(image[header_at:header_at + 92]))


class NvmeLayoutTests(unittest.TestCase):
    def test_report_capacities_and_partition_units(self):
        for capacity, data_bytes in (
                (274_877_906_944, 256_697_696_256),
                (512_110_190_592, 493_929_627_648),
                (1_000_204_886_016, 982_023_929_856),
                (2_000_398_934_016, 1_982_218_633_216),
                (4_000_787_030_016, 3_982_605_942_784)):
            for sector in (512, 4096):
                with self.subTest(capacity=capacity, sector=sector):
                    layout = NvmeLayout(sector, capacity // sector)
                    self.assertEqual(layout.sector_size * layout.sector_count, capacity)
                    self.assertEqual((layout.efi_blocks, layout.root_blocks), (131_072, 4_297_728))
                    self.assertEqual((layout.system_first, layout.store_first), (131_328, 4_430_080))
                    self.assertEqual(layout.data_bytes, data_bytes)
                    self.assertEqual(layout.data_pages, data_bytes // 4096)
                    self.assertEqual(layout.log_first, (17_305 * MIB + data_bytes) // 4096)
                    expected = FULL.partitions()
                    expected[2].update(last_lba=layout.log_first - 1, sectors=layout.data_pages)
                    expected[3].update(first_lba=layout.log_first, last_lba=layout.log_first + 8191)
                    self.assertEqual(layout.partitions(), expected)
                    self.assertEqual(expected[1]["guard_sectors"], 1024)

    def test_native_headers_tables_and_physical_tail(self):
        for sector in (512, 4096):
            maximum = ((16 << 40) + MIB) // sector - 1
            for count in ((1 << 32) - 1, 1 << 32, (1 << 32) + 1, maximum):
                with self.subTest(sector=sector, count=count):
                    layout = NvmeLayout(sector, count)
                    primary, backup = layout.gpt()
                    self.assertIsInstance(primary, bytes)
                    self.assertIsInstance(backup, bytes)
                    self.assertEqual(len(primary), TABLE_BYTES + 2 * sector)
                    self.assertEqual(len(backup), TABLE_BYTES + sector)
                    self.assertEqual(EARLY_LOG * BLOCK, 64 * 1024)
                    self.assertLessEqual(len(primary), EARLY_LOG * BLOCK)
                    last = count - 1
                    self.assertEqual(layout.backup_header_native_lba, last)
                    self.assertEqual(primary[446:454], b"\x00\x00\x02\x00\xee\xff\xff\xff")
                    self.assertEqual(struct.unpack_from("<II", primary, 454), (1, min(last, 0xffffffff)))
                    self.assertEqual(primary[462:510], bytes(48))
                    self.assertEqual(primary[510:512], b"\x55\xaa")
                    self.assertEqual(primary[512:sector], bytes(sector - 512))
                    table = primary[2 * sector:]
                    self.assertEqual(backup[:-sector], table)
                    usable_end = (count * sector // MIB - 1) * MIB // sector
                    for header, here, other, entries in (
                            (primary[sector:2 * sector], 1, last, 2),
                            (backup[-sector:], last, 1, last - TABLE_BYTES // sector)):
                        crc = crc32(header[:16] + bytes(4) + header[20:92])
                        self.assertEqual(struct.unpack_from("<8s4I4Q16sQ3I", header), (
                            b"EFI PART", 0x10000, 92, crc, 0, here, other, MIB // sector,
                            usable_end - 1, NVME_GUID, entries, 128, 128, crc32(table)))
                        self.assertEqual(header[92:], bytes(sector - 92))
                    boundaries = (MIB // sector, 513 * MIB // sector, 17_305 * MIB // sector,
                                  usable_end - 32 * MIB // sector, usable_end)
                    for index, part in enumerate(FULL.partitions()):
                        self.assertEqual(struct.unpack_from("<16s16s3Q72s", table, index * 128), (
                            UUID(part["type_guid"]).bytes_le, UUID(part["guid"]).bytes_le,
                            boundaries[index], boundaries[index + 1] - 1, 0,
                            part["label"].encode("utf-16le").ljust(72, b"\0")))
                    self.assertEqual(table[512:], bytes(TABLE_BYTES - 512))
                    self.assertIsNone(layout.validate_gpt(primary, backup))

    def test_geometry_limits(self):
        for size in (0, 512.0, "512", 1024, 2048, 8192, True, None):
            with self.subTest(size=size), self.assertRaises(ValueError):
                NvmeLayout(size, 1 << 30)
        for sector in (512, 4096):
            minimum = 17_339 * MIB // sector
            overflow = (1 << 64) // sector
            for count in (None, True, -1, 0, float(minimum), str(minimum), minimum - 1):
                with self.subTest(sector=sector, count=count), self.assertRaises(ValueError):
                    NvmeLayout(sector, count)
            self.assertEqual(NvmeLayout(sector, minimum).data_bytes, MIB)
            with self.assertRaisesRegex(ValueError, "XNU"):
                NvmeLayout(sector, overflow - 1)
            for count in (overflow, overflow + 1, 1 << 64):
                with self.subTest(sector=sector, count=count), self.assertRaisesRegex(ValueError, "overflow"):
                    NvmeLayout(sector, count)

    def test_tcp_target_obeys_xnu_aligned_limit_before_planning(self):
        identity = bytes(range(32))
        for sector in (512, 4096):
            limit = (16 << 40) // sector
            per_mib = MIB // sector
            for count in (limit, limit + 1, limit + per_mib - 1):
                with self.subTest(sector=sector, count=count):
                    layout, actual = target("192.0.2.15", f"{sector}:{count}:{identity.hex()}")
                    self.assertEqual(actual, identity)
                    self.assertEqual(layout.aligned_end_4k, 1 << 32)
                    self.assertEqual((layout.log_first, layout.data_pages), (4_294_958_848, 4_290_528_768))
                    self.assertEqual(layout.backup_header_native_lba, count - 1)
                    layout.validate_gpt(*layout.gpt())
            for count in (limit + per_mib, limit + per_mib + 1, limit * 2):
                with self.subTest(sector=sector, count=count), self.assertRaisesRegex(ValueError, "XNU"):
                    target("192.0.2.15", f"{sector}:{count}:{identity.hex()}")

    def test_ufs_identity_and_limits_stay_distinct(self):
        for sector in (512, 4096):
            layout = NvmeLayout(sector, FULL.total * BLOCK // sector)
            self.assertEqual(layout.partitions(), FULL.partitions())
            self.assertEqual(layout.gpt()[0][2 * sector:], FULL.entries(sector))
            with self.assertRaises(ValueError):
                layout.validate_gpt(*FULL.gpt(sector))
        for total in (FULL.total + 1, 1 << 32):
            with self.assertRaises(ValueError):
                replace(FULL, total=total)

    def test_stale_tail_and_mixed_copies(self):
        for sector in (512, 4096):
            layout = NvmeLayout(sector, (4 << 40) // sector + 1)
            other = NvmeLayout(sector, layout.sector_count + 1)
            self.assertEqual(layout.partitions(), other.partitions())
            primary, backup = layout.gpt()
            stale_primary, stale_backup = other.gpt()
            for pair in ((stale_primary, backup), (primary, stale_backup), (stale_primary, stale_backup),
                         (primary[:-1], backup), (primary, backup + b"\0"), (backup, primary), (primary, None)):
                with self.assertRaises(ValueError):
                    layout.validate_gpt(*pair)

    def test_readback_damage(self):
        for sector in (512, 4096):
            layout = NvmeLayout(sector, (4 << 40) // sector + 7)
            for copy, offset, reason in (
                    (0, 450, "geometry"), (0, 462, "geometry"), (0, 510, "geometry"),
                    (0, sector + 16, "header CRC"), (1, TABLE_BYTES + 16, "header CRC"),
                    (0, 2 * sector, "entries CRC"), (1, TABLE_BYTES - 1, "entries CRC"),
                    (0, sector + 92, "geometry"), (1, -1, "geometry")):
                with self.subTest(sector=sector, copy=copy, offset=offset):
                    pair = list(map(bytearray, layout.gpt()))
                    pair[copy][offset] ^= 1
                    with self.assertRaisesRegex(ValueError, reason):
                        layout.validate_gpt(*pair)

    def test_resealed_wrong_geometry_identity_or_extra_partition(self):
        for sector in (512, 4096):
            layout = NvmeLayout(sector, (4 << 40) // sector + 7)
            # Mutate both copies, including role type, GUID, extent, flags, name and unused slots.
            for region, offsets in (("header", (0, 8, 20, 24, 32, 40, 48, 56, 72)),
                                    ("table", (0, 144, 288, 296, 432, 440, 512, TABLE_BYTES - 1))):
                for offset in offsets:
                    with self.subTest(sector=sector, region=region, offset=offset):
                        clean_primary, clean_backup = layout.gpt()
                        primary, backup = bytearray(clean_primary), bytearray(clean_backup)
                        for image, header_at, table_at in ((primary, sector, 2 * sector), (backup, TABLE_BYTES, 0)):
                            start = header_at if region == "header" else table_at
                            image[start + offset] ^= 1
                            reseal(image, header_at, table_at)
                        with self.assertRaisesRegex(ValueError, "geometry or identity"):
                            layout.validate_gpt(primary, backup)
                        with self.assertRaisesRegex(ValueError, "backup GPT geometry or identity"):
                            layout.validate_gpt(clean_primary, backup)


if __name__ == "__main__":
    unittest.main()
