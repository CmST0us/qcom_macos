"""Offline Q8B GPT v3 geometry from a read-only UFS LUN 0 probe."""
from hashlib import sha256
from pathlib import Path
import struct
import sys
import unittest
from xml.etree import ElementTree as ET

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "lib"))
from nvme_layout import NvmeLayout  # noqa: E402
from storage_geometry import ufs_layout_from_probe  # noqa: E402
from legacy_ufs import FULL
from ufs_layout import NO_PATCH  # noqa: E402


def probe(count, **changes):
    fields = dict(mem_type="UFS", lun=0, block_size=4096, total_blocks=count)
    fields.update(changes)
    return ufs_layout_from_probe(**fields)


class UfsLayoutTests(unittest.TestCase):
    def test_published_gpt_and_xml(self):
        # Known answers from package/ in the 26C5035r Q8B-Install.zip.
        digests = (
            "a857768fd9e9d5e2911cf145e6ddae486c63b148a4b676f60628bec301472ed4",
            "5023012d297985450c3173f34853cb2cdce8703bba0aee33cac7f0bbe4fa793c",
            "e1ce9d47c6a4788a6a0451289a3840fa924f6f5f4c9eace13fffc0d688b157e3",
            "6b4fb6fc17df5e31fd97e469d810a515cbafe4336002d3efaa14934d195ec727",
            "b46dfb6db507d6fbc3c517a0d48edf314a334fc5010fb80bc157e9f01ff42ff4",
        )
        layout = probe(31_246_336)
        self.assertEqual(layout.store(), FULL.store())
        self.assertEqual(layout.partitions(), FULL.partitions())
        layout.validate_gpt(*FULL.gpt())
        for disk in (FULL, layout):
            files = (*disk.gpt(), disk.xml(first_install=False), disk.xml(first_install=True), NO_PATCH)
            self.assertEqual(tuple(sha256(data).hexdigest() for data in files), digests)

    def test_capacity_vectors_match_both_nvme_sector_sizes(self):
        for count, log_first, data_bytes in (
                (4_438_784, 4_430_336, 1_048_576),
                (16_777_216, 16_768_768, 50_539_266_048),
                (31_246_080, 31_237_632, 109_803_732_992),
                (31_246_335, 31_237_632, 109_803_732_992),
                (31_246_336, 31_237_888, 109_804_781_568),
                (31_246_337, 31_237_888, 109_804_781_568),
                (31_246_592, 31_238_144, 109_805_830_144),
                (67_108_864, 67_100_416, 256_697_696_256),
                (134_217_728, 134_209_280, 531_575_603_200),
                (4_294_967_295, 4_294_958_592, 17_574_004_785_152),
                (4_294_967_296, 4_294_958_848, 17_574_005_833_728)):
            with self.subTest(count=count):
                layout = probe(count)
                self.assertEqual((layout.sector_size, layout.sector_count, layout.total), (4096, count, count))
                self.assertEqual((layout.system_first, layout.store_first), (131_328, 4_430_080))
                self.assertEqual((layout.log_first, layout.data_bytes), (log_first, data_bytes))
                self.assertEqual(layout.aligned_end_4k, count - count % 256)
                self.assertEqual(layout.backup_header_native_lba, count - 1)
                main, mirror = layout.gpt()
                layout.validate_gpt(main, mirror)
                self.assertEqual(struct.unpack_from("<QQQQ", main, 4096 + 24),
                                 (1, count - 1, 256, log_first + 8191))
                self.assertEqual(struct.unpack_from("<QQ", mirror, -4096 + 24), (count - 1, 1))
                self.assertEqual(struct.unpack_from("<Q", mirror, -4096 + 72), (count - 5,))
                self.assertEqual(main[8192:], mirror[:-4096])
                for sector in (512, 4096):
                    nvme = NvmeLayout(sector, count * 4096 // sector)
                    self.assertEqual(nvme.partitions(), layout.partitions())
                    self.assertEqual(nvme.store(), layout.store())
                    with self.assertRaises(ValueError):
                        layout.validate_gpt(*nvme.gpt())

    def test_xml_targets_real_tail_and_only_lun_zero(self):
        for count in (4_438_784, 31_246_335, 31_246_337, 1 << 32):
            layout = probe(count)
            for first_install in (False, True):
                with self.subTest(count=count, first_install=first_install):
                    xml = ET.fromstring(layout.xml(first_install=first_install))
                    ranges = {}
                    for program in xml:
                        self.assertEqual(program.get("physical_partition_number"), "0")
                        self.assertEqual(program.get("SECTOR_SIZE_IN_BYTES"), "4096")
                        start = int(program.get("start_sector"))
                        blocks = int(program.get("num_partition_sectors"))
                        self.assertEqual(int(program.get("start_byte_hex"), 16), start * 4096)
                        self.assertTrue(0 <= start < start + blocks <= count)
                        ranges[program.get("label")] = (start, blocks)
                    self.assertEqual(ranges["BootLogClear"], (layout.log_first, 1))
                    self.assertEqual("macos-data" in ranges, first_install)
                    if first_install:
                        self.assertEqual(ranges["macos-data"], (4_430_080, layout.data_pages))
                    self.assertEqual(list(ranges.items())[-2:],
                                     [("BackupGPT", (count - 5, 5)), ("PrimaryGPT", (0, 6))])

    def test_mixed_or_stale_gpt_pair(self):
        layout = probe(31_246_337)
        main, mirror = layout.gpt()
        self.assertEqual(layout.partitions(), FULL.partitions())
        for other in (FULL, probe(31_246_592)):
            old_main, old_mirror = other.gpt()
            for pair in ((main, old_mirror), (old_main, mirror), (old_main, old_mirror)):
                with self.assertRaises(ValueError):
                    layout.validate_gpt(*pair)

    def test_probed_sector_size_is_binding(self):
        disk = probe(31_246_336, mem_type="Ufs")
        self.assertEqual(disk.gpt(4096), FULL.gpt())
        for encode in (disk.entries, disk.gpt):
            with self.assertRaisesRegex(ValueError, "4096"):
                encode(512)

    def test_invalid_probe_and_native_address_limits(self):
        for field, invalid in (
                ("mem_type", ("NVMe", "ufſ", "", None, b"UFS")),
                ("lun", (False, "0", 0.0, None, -1, 1, 7)),
                ("block_size", (True, 512, 4096.0, "4096", 8192)),
                ("total_blocks", (True, None, -1, 0, "31246336", 31_246_336.0, 4_438_783))):
            for value in invalid:
                with self.subTest(field=field, value=value), self.assertRaises(ValueError):
                    probe(31_246_336, **{field: value})
        with self.assertRaisesRegex(ValueError, "32-bit LBA"):
            probe((1 << 32) + 1)
        with self.assertRaisesRegex(ValueError, "XNU"):
            probe((1 << 32) + 256)
        with self.assertRaisesRegex(ValueError, "overflow"):
            probe(1 << 52)


if __name__ == "__main__":
    unittest.main()
