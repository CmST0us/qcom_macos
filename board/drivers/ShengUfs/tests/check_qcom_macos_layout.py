#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Run the kernel's GPT, Data and log paths on in-memory UFS and NVMe devices."""
from pathlib import Path
from hashlib import sha256
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from uuid import UUID
import zlib

TESTS = Path(__file__).resolve().parent
DRIVER = TESTS.parent
REPO = DRIVER.parents[2]
sys.path.insert(0, str(REPO / "scripts/lib"))
from legacy_ufs import FULL  # noqa: E402
from ufs_layout import ALIGN, BLOCK  # noqa: E402
from nvme_layout import NvmeLayout  # noqa: E402
from storage_geometry import ufs_layout_from_probe  # noqa: E402


def sections_of(path, sections):
    # Compile the production entry points, omitting unrelated IOKit methods.
    source = path.read_text()
    parts = []
    for start, end in sections:
        begin = source.index(start)
        line = source.count("\n", 0, begin) + 1
        parts.append(f'#line {line} "{path.name}"\n' + source[begin:source.index(end, begin)])
    return "\n".join(parts)


def prepare_ramblock(work):
    # common.sh resolves build/ from its own location. Run the real patch chain
    # in an isolated tree, including the existing overlay and RAM trial tests.
    prepare = Path("scripts/20-kernel/prepare-ramblock.sh")
    trial = Path("board/scripts/test_qcom_macos_ram_trial.cpp")
    for pattern in (str(prepare), str(trial), "scripts/lib/common.sh", "scripts/lib/artifact_publish.py",
                    "board/patches/ramblock/*.patch",
                    "board/patches/ramblock/*.h", "third_party/lz4/lib/lz4.[ch]",
                    "third_party/UniXNU/drivers/RamBlock/*.h", "third_party/UniXNU/drivers/RamBlock/*.cpp",
                    "third_party/UniXNU/drivers/RamBlock/LICENSE", "third_party/UniXNU/drivers/RamBlock/Test/*.cpp"):
        for src in REPO.glob(pattern):
            target = work / src.relative_to(REPO)
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src, target)
    subprocess.run(["bash", work / prepare], cwd=work, check=True, timeout=60)
    driver = work / "build/data-boot/RamBlock"
    native = driver / "NativeRamBlock.cpp"
    (work / "TrialHost.inc").write_text(sections_of(work / trial, [
        ("#include <algorithm>", "static constexpr uint32_t blocks"),
    ]))
    (work / "RamGlobals.inc").write_text(sections_of(native, [
        ("volatile uint32_t native_ram_block_ready", "\n}"),
    ]))
    (work / "RamAttach.inc").write_text(sections_of(native, [
        ("  IOLock *gate =", "  static void flushTimer("),
        ("  uint8_t *takeStage()", "  void persistFailed()"),
        ("  static bool discardRequested()", "  void saveCheckpoint()"),
        ("  void attachStore()", "  bool start(IOService *)"),
        ("  IOReturn doSynchronizeCache()", "  IOReturn doSynchronize("),
    ]))
    (work / "RamDirect.inc").write_text(sections_of(native, [
        ("IOReturn NativeRamBlock::directReadWrite(", "void NativeRamBlock::stop("),
    ]))
    (work / "RamFree.inc").write_text(sections_of(native, [
        ("void NativeRamBlock::free()", "static int selectVolumeSeed"),
    ]))
    return driver


def refresh(gpt):
    """Update both copies after a semantic mutation, so the CRC checks still pass."""
    gpt[5 * BLOCK:9 * BLOCK] = gpt[BLOCK:5 * BLOCK]
    table_crc = zlib.crc32(gpt[BLOCK:5 * BLOCK])
    for start in (0, 9 * BLOCK):
        struct.pack_into("<I", gpt, start + 88, table_crc)
        struct.pack_into("<I", gpt, start + 16, 0)
        struct.pack_into("<I", gpt, start + 16, zlib.crc32(gpt[start:start + 92]))
    return bytes(gpt)


def legacy(original, dual):
    gpt = bytearray(original)
    gpt[BLOCK + 128:5 * BLOCK] = bytes(4 * BLOCK - 128)
    start = 23_658_752 if dual else 131_328
    if dual:
        struct.pack_into("<16s16sQQQ72s", gpt, BLOCK + 128, b"L", b"U", 131_328,
                         start - 1, 0, "rootfs".encode("utf-16le"))
    struct.pack_into("<16s16sQQQ72s", gpt, BLOCK + (256 if dual else 128), b"L", b"D",
                     start, 31_246_079, 0, "userdata".encode("utf-16le"))
    if dual:
        for header in (0, 9 * BLOCK):
            struct.pack_into("<QQ", gpt, header + 40, 6, 31_246_330)
    return refresh(gpt)


def invalid_tables(original, old):
    # Bad header/array checksums, a divergent disk identity, and both interrupted
    # transitions between the legacy and the split partition tables.
    for offset in (16, BLOCK + 16, 5 * BLOCK + 16, 9 * BLOCK + 16):
        data = bytearray(original)
        data[offset] ^= 1
        yield bytes(data)
    yield old[:5 * BLOCK] + original[5 * BLOCK:]
    yield original[:5 * BLOCK] + old[5 * BLOCK:]
    # Both headers describe this LUN, but both arrays were copied from a
    # smaller disk. The slots remain contiguous and both CRCs are valid.
    smaller = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=BLOCK, total_blocks=FULL.total - ALIGN)
    data = bytearray(original)
    data[BLOCK:5 * BLOCK] = smaller.entries()
    yield refresh(data)
    # The previous overlay occupied the very same LBAs as the APFS partition.
    data = bytearray(original)
    data[BLOCK + 256:BLOCK + 272] = UUID("E4499E69-C08A-5323-8AF9-9713DC7FCC57").bytes_le
    yield refresh(data)
    for offset in (32, 40, 48, 56, 9 * BLOCK + 24, 9 * BLOCK + 32, 9 * BLOCK + 72):
        data = bytearray(original)
        data[offset] ^= 1
        yield refresh(data)
    for index in range(4):
        start = BLOCK + 128 * index
        for field in (0, 16, 32, 40, 48, 56, 57, 127):
            data = bytearray(original)
            data[start + field] ^= 1
            yield refresh(data)
        data = bytearray(original)
        data[start:start + 128] = bytes(128)
        yield refresh(data)
    data = bytearray(original)
    data[BLOCK + 128:BLOCK + 384] = original[BLOCK + 256:BLOCK + 384] + original[BLOCK + 128:BLOCK + 256]
    yield refresh(data)
    for offset in (BLOCK + 512, 5 * BLOCK - 1):
        data = bytearray(original)
        data[offset] = 1
        yield refresh(data)
    # No v3 role can redirect legacy tail writes, even when only the GUID or
    # UTF-16 label survived and the type was cleared.
    for field, length in ((0, 16), (16, 16), (56, 72)):
        data = bytearray(old)
        data[BLOCK + 128 + field:BLOCK + 128 + field + length] = original[BLOCK + 256 + field:BLOCK + 256 + field + length]
        yield refresh(data)
    data = bytearray(old)
    data[BLOCK + 512 + 56:BLOCK + 640] = original[BLOCK + 384 + 56:BLOCK + 512]
    yield refresh(data)


def superblock(*, oid=1, xid=23, kind=0x80000001, subtype=0, magic=b"NXSB", size=BLOCK,
               blocks=FULL.data_pages, identity=bytes(range(16))):
    page = bytearray(BLOCK)
    struct.pack_into("<QQII4sIQ", page, 8, oid, xid, kind, subtype, magic, size, blocks)
    page[72:88] = identity
    page[-1] = 0xa5
    low = high = 0
    for (word,) in struct.iter_unpack("<I", page[8:]):
        low = (low + word) % 0xffffffff
        high = (high + low) % 0xffffffff
    first = 0xffffffff - (low + high) % 0xffffffff
    struct.pack_into("<II", page, 0, first, 0xffffffff - (low + first) % 0xffffffff)
    return bytes(page)


def check_recovery(work, compiler, crypto, package):
    binary = work / "QcomMacosRecovery"
    subprocess.run([*compiler, "-pthread", "-I", package / "Recovery", TESTS / "QcomMacosRecovery.cpp",
                    *crypto, "-o", binary], check=True, timeout=60)
    for sector, nsid in ((512, 7), (4096, 0xfffffffe), (4096, 0)):
        # A single MiB of Data plus an unaligned physical tail. Construct the
        # records independently of the kernel's C++ structs and checksum code.
        sectors = (17339 << 20) // sector + 3
        disk = (NvmeLayout(sector, sectors) if nsid else
                ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=sector, total_blocks=sectors))
        assert disk.data_pages == 256
        primary, backup = disk.gpt()
        nx = superblock(blocks=disk.data_pages)
        serial = b"TEST NVME".ljust(20) if nsid else bytes((20, 5)) + "Q8B-12345".encode("utf-16-be")
        fields = struct.pack("<4QII", 0xfedcba9876543210, disk.sector_count, disk.store_first,
                             disk.data_pages, sector, nsid)
        # The NVMe trial below leaves a blank disk. UFS starts on opaque old GPT bytes.
        if not nsid:
            primary = b"\x5a" * len(primary)
            backup = b"\xa5" * len(backup)
        inputs = (serial, bytes(len(primary)), bytes(len(backup))) if nsid else (serial[2:], primary, backup)
        hashes = b"".join(sha256(data).digest() for data in inputs)
        system = bytes.fromhex("043253b8efad44296ed65cfe0b53cdc0a0363c82f80e0376470b35d08ef67178")
        indexes = system + sha256(b"boot index").digest()
        records = []
        for phase, digest in ((1, bytes(32)), (2, sha256(nx).digest())):
            body = struct.pack("<8sII", b"Q8BREC01", 1, phase) + fields + hashes + indexes + digest + bytes(3816)
            assert len(body) == 4064
            records.append(body + sha256(body).digest())
        subprocess.run([binary], input=b"".join([*records, serial, primary, backup, nx]), check=True, timeout=30)
    print("PASS: Recovery RAM Data isolation, quick format, UFS and NVMe transactions and shutdown", flush=True)


def main():
    primary, backup = FULL.gpt()
    original = primary[BLOCK:] + backup
    assert len(original) == 10 * BLOCK and BLOCK == 4096
    assert FULL.data_bytes == 109_804_781_568 and FULL.data_pages == 26_807_808
    assert FULL.page_first == FULL.store_first == 4_430_080 and FULL.metadata_blocks == 0
    assert FULL.store()["data_mode"] == "native-apfs" and FULL.log_first == 31_237_888
    nx = superblock()
    bad_nx = [bytes(BLOCK), b"SHNGDATA".ljust(BLOCK, b"\0"), b"Q8BINIT2".ljust(BLOCK, b"\0"), nx[:-1] + b"\0",
              superblock(oid=2), superblock(xid=0), superblock(kind=1), superblock(subtype=1), superblock(identity=bytes(16)),
              superblock(magic=b"APSB"), superblock(size=512), superblock(blocks=FULL.data_pages - 1),
              superblock(blocks=FULL.data_pages + 1), superblock(blocks=(1 << 32) + FULL.data_pages)]
    old = legacy(original, False)
    invalid = list(invalid_tables(original, old))
    with tempfile.TemporaryDirectory(prefix="qcom-macos-layout-") as tmp:
        work = Path(tmp)
        (work / "QcomMacosWindows.inc").write_text(sections_of(DRIVER / "NativeUfs.cpp", [
            ("// ---- Persistent Data store window", 'extern "C" int native_ufs_query_desc'),
            ("// ---- Diagnostic log window", "// ---- UniPro attributes"),
            ('extern "C" int native_ufs_log_sync', "// Root window requests, for the log"),
        ]))
        package = REPO / "board/package"
        (work / "PreviousLog.inc").write_text(
            sections_of(package / "QcomMacosBootHealth.h", [("struct boot_log_header {", "\nenum {")])
            + sections_of(package / "BootLog.c", [
                ("enum {LogBlock =", "static struct qcom_macos_health boot_health"),
                ("enum {PrevSlots =", "// End of the previous run's log."),
                ("static void *prev_alloc(", "static void writer("),
            ]))
        binary = work / "QcomMacosLayout"
        compiler = [os.environ.get("CXX", "c++"), "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", work, "-I", DRIVER]
        crypto = [] if sys.platform == "darwin" else ["-lcrypto"]
        subprocess.run([*compiler, "-pthread", TESTS / "QcomMacosLayout.cpp", *crypto, "-o", binary], check=True, timeout=60)

        def run(mode, image, reserve=32, persist=2):
            subprocess.run([binary, mode, str(reserve), str(persist)], input=image, check=True, timeout=30)

        run("invalid", b"".join(invalid))
        run("invalid-nx", original + b"".join(bad_nx))
        run("split", original + nx)
        minimum = FULL.store_first + FULL.log_blocks + 2 * ALIGN
        for blocks in (minimum, FULL.total - ALIGN, FULL.total + 1, FULL.total + ALIGN, (1 << 29) + 37, 1 << 32):
            lun = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=BLOCK, total_blocks=blocks)
            main_gpt, backup_gpt = lun.gpt()
            run("ufs-probed", struct.pack("<2Q", blocks, lun.data_pages) + main_gpt[BLOCK:] + backup_gpt
                + superblock(blocks=lun.data_pages))
        run("no-apfs", original)
        run("wrong-gpt", old, 1024)
        run("reserve", original, 1024)
        run("reserve", original, 0)
        run("reserve", original, (1 << 32) + 32)
        run("readonly", original, persist=1)
        run("off", original, persist=0)
        run("off", original, persist=(1 << 32) + 2)
        run("legacy", old, 1024)
        run("dual", legacy(original, True), 1024)
        run("reserve", old, 32)
        for sector in (512, 4096):
            for capacity in (1_000_204_886_016, 4_000_787_030_016):
                disk = NvmeLayout(sector, capacity // sector + 3)
                geometry = struct.pack("<3Q", sector, disk.sector_count, disk.data_pages)
                run("nvme", geometry + b"".join(disk.gpt()) + superblock(blocks=disk.data_pages))
        print("PASS: NVMe GPT write protection, APFS Data and previous boot logs on 512 B and 4Kn", flush=True)
        print(f"PASS: Q8B GPT v3, {len(invalid)} malformed tables, {len(bad_nx)} invalid NXSBs, "
              "native APFS publication, volume lookup, direct I/O, log isolation and legacy layouts", flush=True)
        check_recovery(work, compiler, crypto, package)

        # Exercise the separate development RAM module only in its own binary.
        ramblock = prepare_ramblock(work)
        mount = work / "RamBlockMount"
        lz4 = work / "test-lz4.o"
        subprocess.run([os.environ.get("CC", "cc"), "-O2", "-c", work / "third_party/lz4/lib/lz4.c",
                        "-o", lz4], check=True, timeout=60)
        subprocess.run([*compiler, "-I", ramblock, "-I", work / "third_party/lz4/lib", TESTS / "RamBlockMount.cpp",
                        lz4, *crypto, "-o", mount], check=True, timeout=60)
        subprocess.run([mount], check=True, timeout=30)


if __name__ == "__main__":
    main()
