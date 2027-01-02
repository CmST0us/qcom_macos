"""In-memory sparse DBR images for the Q8B container-only RAM trial."""
from pathlib import Path
from struct import pack, pack_into
import sys
import unittest
from unittest.mock import patch
from uuid import UUID

with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "lib"), *sys.path]):
    from apfs_seed_layout import fletcher64, validate_container_seed

SIZE = 10 * 1024**3
PAGE = 4096
DESC, DATA, OMAP, ROOT, VOLUME = 25, 50, 70, 71, 72
UUID_DATA = UUID("abcdef01-2345-6789-abcd-ef0123456789")


def obj(oid, xid, kind, sub=0):
    page = bytearray(PAGE)
    pack_into("<QQII", page, 8, oid, xid, kind, sub)
    return page


def fixture(xid=7, index=0):
    nx = obj(1, xid, 0x80000001)
    pack_into("<4sI4Q16sQQ", nx, 32, b"NXSB", PAGE, SIZE // PAGE, 0, 0, 2, UUID(int=1).bytes, 1986, xid + 1)
    pack_into("<IIqq6I", nx, 104, 8, 8, DESC, DATA, (index + 2) % 8, (index + 3) % 8, index, 2, index, 3)
    pack_into("<3QIIQ", nx, 152, 1984, OMAP, 1025, 0, 20, 1026)
    mapping = obj(DESC + index, xid, 0x4000000C)
    pack_into("<II", mapping, 32, 1, 3)
    pages = {0: nx, DESC + index: mapping, DESC + (index + 1) % 8: nx.copy()}
    objects = [(0x80000011, 0, 1025), (0x80000005, 0, 1984), (0x80000002, 9, 1985)]
    for i, (kind, sub, oid) in enumerate(objects):
        addr = DATA + (index + i) % 8
        pack_into("<4I3Q", mapping, 40 + 40 * i, kind, sub, PAGE, 0, 0, oid, addr)
        pages[addr] = obj(oid, xid, kind, sub)

    pages[OMAP] = obj(OMAP, xid - 1, 0x4000000B)
    pack_into("<4IQ", pages[OMAP], 32, 1, 0, 0x40000002, 0x40000002, ROOT)
    root = pages[ROOT] = obj(ROOT, xid - 1, 0x40000002, 11)
    pack_into("<HHI4H", root, 32, 7, 0, 1, 0, 448, 32, 3488)
    pack_into("<4H", root, 48, 16, 16, 32, 16)
    for offset in (520, 4024):
        pack_into("<HH", root, offset, 0xFFFF, 16)
    pack_into("<HH", root, 56, 0, 16)
    pack_into("<QQ", root, 504, 1026, 6)
    pack_into("<IIq", root, 4040, 0, PAGE, VOLUME)
    pack_into("<6IQQ", root, 4056, 0x12, PAGE, 16, 16, 16, 16, 1, 1)
    volume = pages[VOLUME] = obj(1026, 6, 13)
    pack_into("<4sI", volume, 32, b"APSB", 0)
    volume[240:256] = UUID_DATA.bytes
    volume[704:709] = b"Data\0"
    return pages


def packed(pages, corrupt=None):
    header = pack("<8sIIQQ", b"DBRDISK1", 1, PAGE, SIZE, len(pages))
    table = b"".join(pack("<QQ", addr * PAGE, PAGE) for addr in sorted(pages))
    payload = bytearray()
    for addr in sorted(pages):
        body = pages[addr][8:]
        payload += (bytes(8) if addr == corrupt else fletcher64(body)) + body
    return header + table + payload


def with_sibling():
    pages = fixture(8)
    for address in (0, DESC + 1):
        pack_into("<Q", pages[address], 192, 1027)
        pack_into("<Q", pages[address], 1264, 4)
        pack_into("<qQ", pages[address], 1296, 87, 1)
    root = pages[ROOT]
    pack_into("<I", root, 36, 2)
    pack_into("<HH", root, 60, 16, 32)
    pack_into("<QQ", root, 520, 1027, 7)
    pack_into("<IIq", root, 4024, 0, PAGE, VOLUME + 1)
    pack_into("<Q", root, 4080, 2)
    peer = pages[VOLUME + 1] = pages[VOLUME].copy()
    pack_into("<QQ", peer, 8, 1027, 7)
    pack_into("<I", peer, 36, 1)
    peer[240:256] = UUID(int=3).bytes
    pack_into("<Q", peer, 264, 8)
    pack_into("256s", peer, 704, b"QcomMacosTrial-" + b"a" * 24)
    return pages


def group_images():
    original, group = fixture(), with_sibling()
    pack_into("<Q", original[VOLUME], 40, 2)
    pack_into("<Q", original[VOLUME], 264, 1)
    for address in (0, DESC + 1):
        pack_into("<Q", group[address], 1264, 0)
        group[address][1296:1312] = bytes(16)
    for address in (OMAP, ROOT):
        pack_into("<Q", group[address], 16, 8)
    for index, role in enumerate((64, 1)):
        member = group[VOLUME + index]
        pack_into("<Q", group[ROOT], 512 + 16 * index, 8)
        pack_into("<Q", member, 40, 0x12)
        pack_into("<Q", member, 264, 1)
        pack_into("<H", member, 964, role)
        member[1008:1024] = UUID_DATA.bytes
        for offset in (16, 1056, 1120):
            pack_into("<Q", member, offset, 8)
    pack_into("256s", group[VOLUME + 1], 704, b"QcomMacosSystem")
    return packed(original), group


class ContainerSeedTests(unittest.TestCase):
    original = packed(fixture())

    def test_group_requires_explicit_pair_and_preserves_data(self):
        original, pages = group_images()
        candidate = packed(pages)
        with self.assertRaises(ValueError):
            validate_container_seed(original, candidate, allow_sibling=True)
        self.assertEqual(validate_container_seed(original, candidate, allow_group=True), str(UUID_DATA).upper())
        pack_into("256s", pages[VOLUME + 1], 704, b"Q8BSystem")
        self.assertEqual(validate_container_seed(original, packed(pages), allow_group=True), str(UUID_DATA).upper())
        for addr, offset in ((VOLUME, 40), (VOLUME, 1120), (VOLUME, 964), (VOLUME, 240),
                             (VOLUME, 320), (VOLUME, 1008), (VOLUME + 1, 1008), (VOLUME + 1, 964),
                             (VOLUME + 1, 704), (VOLUME + 1, 264), (VOLUME + 1, 184)):
            _, changed = group_images()
            changed[addr][offset] ^= 1
            with self.subTest(addr=addr, offset=offset), self.assertRaises(ValueError):
                validate_container_seed(original, packed(changed), allow_sibling=True, allow_group=True)

    def test_bundle_checks_group_and_apparent_single_volume_checkpoints(self):
        from oneshot_bundle import packed_ramdisk, ram_volume_uuid

        original, pages = group_images()
        metadata = {}

        def check(image, first=True):
            _, extents = packed_ramdisk.regions(image)
            return ram_volume_uuid(original, image, extents, first, metadata)

        self.assertEqual(check(packed(pages)), str(UUID_DATA).upper())
        self.assertEqual(metadata["ram_layout"], "group")
        with self.assertRaises(SystemExit):
            check(packed(pages), False)
        pages[VOLUME + 1][240:256] = UUID_DATA.bytes
        with self.assertRaises(SystemExit):
            check(packed(pages))
        _, changed = group_images()
        pack_into("<Q", changed[0], 192, 0)
        for invalid in (packed(changed), packed({0: pages[VOLUME]})):
            with self.assertRaises(SystemExit):
                check(invalid)

    def test_group_survives_a_later_container_only_checkpoint(self):
        original, pages = group_images()
        for address in (0, DESC + 1, DESC, DATA, DATA + 1, DATA + 2):
            pack_into("<Q", pages[address], 16, 9)
        for address in (0, DESC + 1):
            pack_into("<Q", pages[address], 96, 10)
        self.assertEqual(validate_container_seed(original, packed(pages), allow_group=True), str(UUID_DATA).upper())

    def test_bundle_resolves_current_volume_even_if_uuid_scan_would_see_only_one(self):
        with patch.object(sys, "path", [str(Path(__file__).resolve().parents[1] / "lib"), *sys.path]):
            from oneshot_bundle import packed_ramdisk, ram_volume_uuid

        pages = with_sibling()
        candidate = packed(pages)
        _, extents = packed_ramdisk.regions(candidate)
        self.assertEqual(ram_volume_uuid(self.original, candidate, extents, True), str(UUID_DATA).upper())
        with self.assertRaises(SystemExit):
            ram_volume_uuid(self.original, candidate, extents, False)
        pages[VOLUME + 1][240:256] = UUID_DATA.bytes
        candidate = packed(pages)
        _, extents = packed_ramdisk.regions(candidate)
        with self.assertRaises(SystemExit):
            ram_volume_uuid(self.original, candidate, extents, True)

    def test_allocation_must_match_active_checkpoint(self):
        pages = with_sibling()
        pack_into("<Q", pages[DESC + 1], 1304, 0)
        with self.assertRaises(ValueError):
            validate_container_seed(self.original, packed(pages), allow_sibling=True)

    def test_locked_sibling_requires_explicit_ram_trial_and_unchanged_data(self):
        candidate = packed(with_sibling())
        with self.assertRaises(ValueError):
            validate_container_seed(self.original, candidate)
        self.assertEqual(validate_container_seed(self.original, candidate, allow_sibling=True),
                         str(UUID_DATA).upper())
        for addr, offset, fmt, value in (
                (VOLUME, 964, "H", 64), (VOLUME + 1, 264, "Q", 1),
                (VOLUME + 1, 704, "4s", b"Data"), (VOLUME + 1, 964, "H", 64),
                (VOLUME + 1, 240, "16s", UUID_DATA.bytes), (VOLUME + 1, 36, "I", 0),
                (0, 1304, "Q", 0), (0, 1296, "q", DESC), (0, 1264, "Q", 0),
                (0, 200, "Q", 1028), (ROOT, 60, "H", 0), (ROOT, 62, "H", 16)):
            pages = with_sibling()
            pack_into("<" + fmt, pages[addr], offset, value)
            if addr == 0:
                pages[DESC + 1] = pages[0].copy()
            with self.subTest(address=addr, offset=offset), self.assertRaises(ValueError):
                validate_container_seed(self.original, packed(pages), allow_sibling=True)

    def test_only_active_mapping_counts_across_wrapped_checkpoint(self):
        pages = fixture(10, 7)
        pages[0][984] = 4  # The unmounted copy has a different diagnostic counter.
        old = fixture(9, 3)
        pack_into("<Q", old[DESC + 4], 192, 1027)
        pages.update({a: old[a] for a in (DESC + 3, DESC + 4, DATA + 3, DATA + 4, DATA + 5)})
        stale = pages[90] = pages[VOLUME].copy()
        pack_into("<QQ", stale, 8, 1027, 9)
        pack_into("<I", stale, 36, 1)
        stale[240:256] = UUID(int=3).bytes
        self.assertEqual(validate_container_seed(self.original, packed(pages)), str(UUID_DATA).upper())

    def test_uses_checkpoint_indices_and_leaf_offsets(self):
        pages = fixture(10, 4)
        pages[0][128:152] = bytes(24)
        root = pages[ROOT]
        pack_into("<6H", root, 48, 0, 16, 16, 16, 16, 32)
        root[504:536] = root[520:536] + root[504:520]
        root[4024:4056] = root[4040:4056] + root[4024:4040]
        self.assertEqual(validate_container_seed(self.original, packed(pages)), str(UUID_DATA).upper())

    def test_checksums_and_holes_in_both_inputs(self):
        for addr in fixture():
            pages = fixture()
            broken = packed(pages, corrupt=addr)
            del pages[addr]
            for bad in (broken, packed(pages)):
                with self.subTest(addr=addr), self.assertRaises(ValueError):
                    validate_container_seed(self.original, bad)
                with self.subTest(original=addr), self.assertRaises(ValueError):
                    validate_container_seed(bad, self.original)

    def test_rejects_invalid_packing_and_ambiguous_checkpoints(self):
        for bad in (None, b"", self.original[:-1], self.original + b"x", packed(fixture(10))):
            with self.assertRaises(ValueError):
                validate_container_seed(bad, self.original)
        for xid in (7, 8):
            pages = fixture()
            pages[DESC + 6] = fixture(xid)[0]
            with self.subTest(xid=xid), self.assertRaises(ValueError):
                validate_container_seed(self.original, packed(pages))

    def test_rejects_replacement_uuid_and_same_uuid_with_changed_superblock(self):
        for offset in (240, 964):
            pages = fixture()
            pages[VOLUME][offset] ^= 0x40
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                validate_container_seed(self.original, packed(pages))

    def test_rejects_rechecksummed_structural_changes(self):
        for addr, offset, fmt, value in (
            (0, 24, "I", 1), (0, 32, "4s", b"xxxx"), (0, 36, "I", 8192), (0, 40, "Q", 1),
            (0, 72, "16s", bytes(16)), (0, 72, "16s", UUID(int=2).bytes), (0, 96, "Q", 7),
            (0, 104, "I", 0x80000008), (0, 112, "q", -1), (0, 120, "q", DESC),
            (0, 136, "I", 8), (0, 140, "I", 1), (0, 152, "Q", 0), (0, 160, "Q", SIZE // PAGE),
            (0, 184, "Q", 0), (0, 192, "Q", 1027), (0, 976, "Q", 1026),
            (DESC + 1, 160, "Q", 1), (DESC, 32, "I", 0), (DESC, 36, "I", 102),
            (DESC, 72, "q", DATA + 1), (DATA, 8, "Q", 1026),
            (OMAP, 8, "Q", 1), (OMAP, 16, "Q", 8), (OMAP, 24, "I", 11),
            (OMAP, 40, "I", 2), (OMAP, 48, "Q", SIZE // PAGE), (OMAP, 56, "Q", 1),
            (ROOT, 24, "I", 0x40000003), (ROOT, 28, "I", 0), (ROOT, 32, "H", 3),
            (ROOT, 34, "H", 1), (ROOT, 36, "I", 2), (ROOT, 42, "H", 65532),
            (ROOT, 44, "H", 0), (ROOT, 56, "H", 65535), (ROOT, 58, "H", 0),
            (ROOT, 504, "Q", 1027), (ROOT, 512, "Q", 7), (ROOT, 4040, "I", 1),
            (ROOT, 4044, "I", 8192), (ROOT, 4048, "q", -1), (ROOT, 4048, "q", DATA),
            (ROOT, 4064, "I", 8), (ROOT, 4080, "Q", 2),
            (VOLUME, 8, "Q", 1027), (VOLUME, 16, "Q", 5), (VOLUME, 24, "I", 0x4000000D),
            (VOLUME, 32, "4s", b"XXXX"), (VOLUME, 36, "I", 1), (VOLUME, 240, "16s", bytes(16)),
            (VOLUME, 704, "4s", b"Test"),
        ):
            pages = fixture()
            pack_into("<" + fmt, pages[addr], offset, value)
            if addr == 0:
                pages[DESC + 1] = pages[0].copy()
            altered = packed(pages)
            # Isolate malformed APSBs from the comparison between images.
            original = altered if addr == VOLUME else self.original
            with self.subTest(addr=addr, offset=offset, value=value), self.assertRaises(ValueError):
                validate_container_seed(original, altered)


if __name__ == "__main__":
    unittest.main()
