"""Run with python3 -B firmware/loader/test_qfb_delta.py on a build host."""

import ctypes
from pathlib import Path
import random
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
from qfb_delta import BLOCK_SIZE, apply_offsets, baseline_offsets, encode


ABSENT, CONSUMED, BLOCKED = range(3)
MIB = 1024 * 1024
TAIL = 6 * MIB


def macho(size=4096):
    """One executable segment and one ARM_THREAD_STATE64 command."""
    data = bytearray(size)
    struct.pack_into("<6I", data, 0, 0xFEEDFACF, 0x0100000C, 2, 2, 2, 360)
    struct.pack_into("<II16x4QII", data, 32, 0x19, 72, 0x4000, size, 0, size, 5, 5)
    struct.pack_into("<4I", data, 104, 5, 288, 6, 68)
    struct.pack_into("<Q", data, 104 + 272, 0x4000 + 392)
    return bytes(data)


def bundle(kernel, runtime=True):
    parts = kernel, b"ADT", b"DBRDISK1" + bytes(24), b"-v test=1"
    extra = b"trust123" + b"NGPUADD2" + bytes(16) + struct.pack("<II", 8, 24) if runtime else b""
    return b"".join(parts) + extra + struct.pack("<4I", *map(len, parts))


class DeltaTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        library = Path(tmp.name) / "fixture.so"
        subprocess.run([
            "cc", "-O2", "-Wall", "-Wextra", "-Werror", "-fPIC",
            "-dynamiclib" if sys.platform == "darwin" else "-shared",
            "-Ithird_party/lz4/lib", "firmware/loader/test_qfb_delta.c",
            "firmware/loader/kernel_volume.c", "firmware/fastboot/boot_image.c",
            "third_party/lz4/lib/lz4.c", "-lz", "-o", library,
        ], cwd=ROOT, check=True)
        cls.lib = ctypes.CDLL(str(library))
        buf, size, integer = ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int
        cls.lib.LZ4_compress_default.argtypes = [buf, buf, integer, integer]
        cls.lib.test_boot.argtypes = [buf, size, buf, size, integer, ctypes.c_char_p, buf, size]
        cls.kernel = macho()
        cls.base = random.Random(42).randbytes(len(cls.kernel))

    def pack(self, data, magic=b"QFD2", kernel_size=None, base=None):
        if kernel_size is None:
            kernel_size = len(self.kernel)
        if base is None:
            base = self.base
        table = b""
        if magic == b"QFD3":
            offsets = baseline_offsets(data[:kernel_size], base)
            block = apply_offsets(data, base, kernel_size, offsets)
            self.assertEqual(apply_offsets(block, base, kernel_size, offsets), data)
            table = struct.pack(f"<I{len(offsets)}I", len(offsets), *offsets)
        else:
            block = encode(data, base, kernel_size) if magic == b"QFD2" else data
        packed = ctypes.create_string_buffer(self.lib.LZ4_compressBound(len(block)))
        length = self.lib.LZ4_compress_default(block, packed, len(block), len(packed))
        self.assertGreater(length, 0)
        return struct.pack("<4s4I", magic, len(data), len(table) + length, zlib.crc32(data), 42) + table + packed[:length]

    def boot(self, flag, expected, *, base=None, usb=False, fault=""):
        if base is None:
            base = self.base
        log = ctypes.create_string_buffer(4096)
        result = self.lib.test_boot(flag, len(flag), base, len(base), usb, fault.encode(), log, len(log))
        text = log.value.decode()
        self.assertEqual(result, expected, text)
        if expected == BLOCKED:
            self.assertNotIn("Verified ", text)
            self.assertNotIn("Install ", text)
        return text

    def test_overlap_and_round_trip(self):
        data = bytes(range(256)) * 4097 + b"suffix"
        base = bytes([255]) * (MIB + 1)
        for size in (0, 1, MIB - 1, MIB, MIB + 1, len(data)):
            limit = min(size, len(base))
            delta = encode(data, base, size)
            self.assertEqual(delta, bytes(x ^ 255 for x in data[:limit]) + data[limit:])
            self.assertEqual(encode(delta, base, size), data)
        self.assertEqual(encode(data, b"", len(data)), data)
        for size in (-1, len(data) + 1):
            with self.assertRaises(ValueError):
                encode(data, base, size)

    def test_tail_boundaries(self):
        # Zero input exposes the exact baseline slices used as the XOR mask.
        base = b"abc" + bytes(TAIL - 2) + b"yz"
        for size, mask in (
            (TAIL - 1, base[:TAIL - 1]),
            (TAIL, base[-TAIL:]),
            (TAIL + 2, base[:2] + base[-TAIL:]),
            (TAIL + 5, base[:5] + base[-TAIL:]),
            (len(base) + TAIL + 1, base + b"\0" + base[-TAIL:]),
        ):
            data = bytes(size) + b"literal addon"
            encoded = encode(data, base, size)
            self.assertEqual(encoded, mask + b"literal addon")
            self.assertEqual(encode(encoded, base, size), data)
        short = base[:TAIL - 1]
        self.assertEqual(encode(bytes(TAIL + 2), short, TAIL + 2), short + bytes(3))

    def test_firmware_aligned_tail(self):
        table = random.Random(17).randbytes(TAIL)
        base = bytes(142950400 - TAIL) + table
        kernel = self.kernel + bytes(143065088 - len(self.kernel) - TAIL) + table
        flag = self.pack(bundle(kernel), kernel_size=len(kernel), base=base)
        self.assertLess(len(flag), MIB)
        log = self.boot(flag, CONSUMED, base=base)
        self.assertIn("QFD2 restored kernel prefix=136773632 tail=6291456 base=142950400", log)

        # An exact 6 MiB kernel has no prefix and must seek forward immediately.
        small = self.pack(bundle(macho(TAIL)), kernel_size=TAIL, base=base)
        self.boot(small, CONSUMED, base=base)
        for fault in ("seek", "no-seek", "short-tail"):
            log = self.boot(small, BLOCKED, base=base, fault=fault)
            self.assertIn("QFD2 read kernel.macho", log)
        wrong = base[:-1] + bytes([base[-1] ^ 1])
        self.boot(small, BLOCKED, base=wrong)

    def test_mapped_blocks_and_short_tail(self):
        # A small change in early XNU text can move many MiB of instructions.
        # Make both forward and backward seeks necessary in the EFI reader.
        base = random.Random(77).randbytes(3 * BLOCK_SIZE + 81)
        kernel = (self.kernel + base[len(self.kernel):BLOCK_SIZE] +
                  base[BLOCK_SIZE + 48:2 * BLOCK_SIZE + 48] + base[2 * BLOCK_SIZE - 32:-113] + base[-81:])
        flag = self.pack(bundle(kernel), b"QFD3", len(kernel), base)
        self.assertEqual(struct.unpack_from("<5I", flag, 20),
                         (4, 0, BLOCK_SIZE + 48, 2 * BLOCK_SIZE - 32, 3 * BLOCK_SIZE))
        self.assertLess(len(flag), 16384)
        log = self.boot(flag, CONSUMED, base=base)
        self.assertIn("QFD3 restored kernel blocks=4 base=142950400", log)
        for fault in ("seek", "no-seek", "short-tail", "read", "missing", "small", "large"):
            self.boot(flag, BLOCKED, base=base, fault=fault)
        self.boot(flag, BLOCKED, base=base, usb=True, fault="no-base-access")
        self.boot(flag, BLOCKED, base=base[:-1] + bytes([base[-1] ^ 1]))

    def test_mapped_offset_bounds(self):
        flag = self.pack(bundle(self.kernel), b"QFD3")
        self.boot(flag, CONSUMED)
        for index, word in ((20, 0), (20, 1025), (20, 2), (24, 1), (24, 0xffffffff)):
            bad = bytearray(flag)
            struct.pack_into("<I", bad, index, word)
            self.boot(bytes(bad), BLOCKED, fault="no-base-access")
        for size in (1, 3, 4, 7, 8):
            bad = bytearray(flag[:20 + size])
            struct.pack_into("<I", bad, 8, size)
            self.boot(bytes(bad), BLOCKED, fault="no-base-access")
        kernel = macho(BLOCK_SIZE + 1)
        bad = bytearray(self.pack(bundle(kernel), b"QFD3", len(kernel), kernel))
        struct.pack_into("<I", bad, 28, 142950400)
        self.boot(bytes(bad), BLOCKED, fault="no-base-access")
        for offsets in ([], [0], [0, -1], [0, len(kernel)], [1, BLOCK_SIZE]):
            with self.assertRaises(ValueError):
                apply_offsets(kernel, kernel, len(kernel), offsets)

    def test_delta_and_legacy_bundles(self):
        for magic in (b"QFD2", b"QFB2"):
            for runtime in (True, False):
                data = bundle(self.kernel, runtime)
                fault = "no-base-access" if magic == b"QFB2" else ""
                log = self.boot(self.pack(data, magic), CONSUMED, fault=fault)
                self.assertIn("QFB2 id=0x0000002a", log)
                self.assertIn(f"Verified QFB2 crc32=0x{zlib.crc32(data):08x}", log)
                self.assertEqual("QFD2 restored kernel prefix=4096" in log, magic == b"QFD2")
                self.assertEqual("QFB2 trust=8 addon=24" in log, runtime)

    def test_multiple_reads_and_short_last_block(self):
        kernel = macho(MIB + 17)
        base = random.Random(7).randbytes(len(kernel))
        flag = self.pack(bundle(kernel), kernel_size=len(kernel), base=base)
        self.boot(flag, CONSUMED, base=base)
        # A highly compressible delta makes the spent LZ4 block smaller than one read.
        flag = self.pack(bundle(kernel), kernel_size=len(kernel), base=kernel)
        self.boot(flag, CONSUMED, base=kernel)

    def test_transport_and_consumption(self):
        usb = self.pack(self.kernel, b"QFB1")
        self.boot(usb, CONSUMED, usb=True, fault="no-base-access")
        self.boot(usb, BLOCKED)
        self.boot(b"1\n", ABSENT)
        flag = self.pack(bundle(self.kernel))
        self.boot(flag, BLOCKED, usb=True, fault="no-base-access")
        for fault in ("delete", "reopen", "present"):
            log = self.boot(flag, BLOCKED, fault=fault)
            self.assertNotIn("Unpack QFB2", log)

    def test_baseline_and_crc_failures(self):
        flag = self.pack(bundle(self.kernel))
        wrong = bytearray(self.base)
        wrong[28] ^= 1
        bad_crc = bytearray(flag)
        bad_crc[12] ^= 1
        for payload, base in ((flag, bytes(wrong)), (bytes(bad_crc), self.base)):
            log = self.boot(payload, BLOCKED, base=base)
            self.assertIn("QFD2 restored kernel prefix=", log)
            self.assertIn("Rejected corrupt or invalid QFB2", log)
        for fault in ("missing", "small", "large", "directory", "short-info", "read", "short-read"):
            log = self.boot(flag, BLOCKED, fault=fault)
            self.assertIn("QFD2 read kernel.macho", log)
        self.boot(flag, BLOCKED, fault="allocation")

    def test_malformed_before_base_access(self):
        data = bundle(self.kernel)
        flag = self.pack(data)
        for bad in (flag[:1], flag[:-1], flag + b"x", b"XXXX" + flag[4:],
                    flag[:4] + struct.pack("<I", 256 * MIB + 1) + flag[8:],
                    flag[:4] + struct.pack("<I", len(data) + 1) + flag[8:],
                    flag[:8] + struct.pack("<I", 1) + flag[12:20] + b"\xff"):
            self.boot(bad, BLOCKED, fault="no-base-access")
        for bad in (data[:-16] + struct.pack("<4I", 0xFFFFFFFF, 3, 32, 9),
                    data[:-24] + struct.pack("<II", 0xFFFFFFFF, 33) + data[-16:],
                    data[:-24] + b"x" + data[-16:],
                    data.replace(b"DBRDISK1", b"BADMAGIC"),
                    data.replace(b"test=1", b"test=\0")):
            self.boot(self.pack(bad), BLOCKED, fault="no-base-access")
        self.boot(self.pack(b"tiny", kernel_size=0), BLOCKED, fault="no-base-access")

    def test_bad_macho_with_valid_crc(self):
        self.boot(self.pack(bundle(bytes(len(self.kernel)))), BLOCKED)


if __name__ == "__main__":
    unittest.main(verbosity=2)
