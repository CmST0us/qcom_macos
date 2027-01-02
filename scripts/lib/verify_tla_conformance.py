#!/usr/bin/env python3
"""Run TLC exhaustive checks on specs/tla/*.tla and verify static conformance with code/scripts/configs."""
from __future__ import annotations

import argparse
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib
from contextlib import redirect_stdout
from importlib import import_module
from pathlib import Path
from unittest.mock import patch
from uuid import UUID
from xml.etree import ElementTree as ET

from firmware_clock import BOOT_ARGS_CAP, RTC_ARG_LENGTH
from verify_recovery_install import check_recovery_install, check_storage_install, image_geometry
from verify_storage_recovery import _config, check_boot_slot_update, check_recovery_data_reset

REPO_ROOT = Path(__file__).resolve().parents[2]
SPECS_DIR = REPO_ROOT / "specs" / "tla"
SPECS = (
    "UfsPartitionSafety",
    "UfsOwnershipHandoff",
    "NvmeBootStorage",
    "StorageInstall",
    "RecoveryInstall",
    "RecoveryDataReset",
    "CableInstall",
    "BootSlotUpdate",
    "BootPipelineLifecycle",
    "FastbootProtocol",
    "UsbFastbootLifecycle",
    "FastbootBootLifecycle",
    "PersistentDataBoot",
    "NativeApfsIO",
    "RenderChannelLifecycle",
    "RamDataTrial",
    "UartDebugConsole",
    "BenchTrialCycle",
    "RamDataSnapshot",
    "AdrenoGpuLifecycle",
    "DpuDirectScanout",
    "DpuAsyncVBlank",
    "TypeCConnector",
    "WirelessRadioHandoff",
    "DualPortEthernet",
    "IrisVideoCodec",
)


def find_tla2tools() -> Path | None:
    candidates = [
        os.environ.get("TLA2TOOLS_JAR", ""),
        str(Path.home() / ".local/share/tla/tla2tools.jar"),
        "/opt/homebrew/share/tla/tla2tools.jar",
        "/opt/tla/tla2tools.jar",
        str(REPO_ROOT / "tools/tla2tools.jar"),
        str(REPO_ROOT / "docker/vendor/tla2tools.jar"),
    ]
    for c in candidates:
        if c and Path(c).is_file():
            return Path(c)
    return None


def run_tlc_specs(specs: tuple[str, ...] | None = None) -> list[str]:
    errors = []
    if specs is None:
        specs = SPECS
    jar = find_tla2tools()
    if jar:
        tlc = ["java", "-XX:+UseParallelGC", "-cp", str(jar.resolve()), "tlc2.TLC"]
    elif tlc_bin := shutil.which("tlc"):
        tlc = [os.path.abspath(tlc_bin)]
    else:
        return ["未找到 tla2tools.jar 或 tlc；可设置 TLA2TOOLS_JAR 或放到 ~/.local/share/tla/tla2tools.jar"]

    for spec in specs:
        tla = SPECS_DIR / f"{spec}.tla"
        cfg = SPECS_DIR / f"{spec}.cfg"
        if not tla.is_file() or not cfg.is_file():
            errors.append(f"缺少规约文件: {tla} 或 {cfg}")
            continue
        # TLC also writes counterexamples beside the module, outside -metadir.
        # Give each run its own sources and cwd. TLC checks deadlocks by default.
        with tempfile.TemporaryDirectory(prefix=f"qcom-macos-tlc-{spec}-") as tmp:
            shutil.copy(tla, tmp)
            shutil.copy(cfg, tmp)
            cmd = [*tlc, "-workers", "2", "-config", cfg.name, tla.name]
            res = subprocess.run(cmd, cwd=tmp, capture_output=True, text=True)
        out = res.stdout + "\n" + res.stderr
        if res.returncode != 0 or "Model checking completed. No error has been found." not in out:
            # The property name precedes the trace, which can span many states.
            errors.append(f"TLC FAIL ({spec}, rc={res.returncode}):\n{out.strip()}")
        else:
            m = re.search(r"(\d+ states generated, \d+ distinct states found.*)", out)
            summary = m.group(1) if m else "PASS"
            print(f"[tla] PASS {spec}: {summary}")
    return errors


def source_order_checker(model: str, root: Path, errors: list[str]):
    """Check source order only. Device responses and successful shutdown need trial evidence."""
    def ordered(path: str, *markers: str, forbidden: str | None = None):
        try:
            source = (root / path).read_text(encoding="utf-8")
        except OSError as error:
            errors.append(f"CONFORMANCE FAIL: {model} {path}: {error.strerror}")
            return
        if path.endswith(".patch"):
            # Removed lines cannot witness a check in the patched driver.
            source = "\n".join(line[1:] for line in source.splitlines() if line.startswith(("+", " ")))
        if forbidden and re.search(forbidden, source):
            errors.append(f"CONFORMANCE FAIL: {model} {path} unexpected pattern: {forbidden}")
            return
        for marker in markers:
            _, found, source = source.partition(marker)
            if not found:
                errors.append(f"CONFORMANCE FAIL: {model} {path} missing or out of order: {marker}")
                return

    return ordered


# GPT v3 role identities are common to both media. The last two roles
# take their bounds from the aligned usable area of each probed disk.
DATA_FILE = "macos-data.simg"
DATA_FIRST = 4_430_080
V3_ROLES = (
    ("efi", "C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "B8A21CC3-FF53-4AF4-ADB3-672415B8DBDA"),
    ("macos-system", "5D59B988-F356-5BC0-897B-DC32E8B698DE", "E5D704F9-4D0C-5C18-9E4F-2A934A369D89"),
    ("macos-data", "7C3457EF-0000-11AA-AA11-00306543ECAC", "5F5CA125-A768-5251-8F14-8F431F07CD73"),
    ("q8b-log", "51DA5B7E-AF33-58E7-8B27-683BBEF04F77", "8F127FF0-8F61-55B4-AB10-E68C04ACBB6A"),
)


def check_ufs_plan() -> None:
    """Check byte compatibility of the archived fixed-size LUN 0 package."""
    import board_config
    from legacy_ufs import FULL
    from mk_edl_bundle import install_files, write_rawprogram_and_patch
    from mk_esp_image import parse_kv_config, validate_adreno_layout
    from ufs_layout import BLOCK, DATA_IMAGE, LAYOUT_VERSION, PACKAGE_FILES

    _config("UfsPartitionSafety", {},
            "TypeOK PartitionSafety MaximalData LegacySafety SpiNorBootloaderImmutable DualBootUbuntuImmutable "
            "EarlyLoggerBounded RootImageImmutableAtRuntime EspMountSectorSize512 LoopDetachedOnPowerCycle "
            "BackupBeforeMutate LogIsolation AccessCoverage DeploymentSafety SparseSafety UpdateIdentity",
            "PublicationOrder DeploymentResolves InterruptionCoverage", samples=("PackagePages",))
    if board_config.RESIDENT != "radxa-q8b-macos_defconfig" or board_config.RESIDENT_NAME != "radxa-q8b-macos":
        raise ValueError("The resident build must select the shared Adreno defconfig and target")
    board = parse_kv_config(REPO_ROOT / "configs" / board_config.RESIDENT)
    layout = {key: value for key, value in board.items() if key not in board_config.CAPABILITY_KEYS}
    if layout != dict(QCOM_MACOS_TARGET_NAME="radxa-q8b-macos", QCOM_MACOS_FLASH_LAYOUT="standalone",
                     QCOM_MACOS_BOOT_PROFILE="adreno-metal", QCOM_MACOS_BOOT_MODE="auto",
                     QCOM_MACOS_ESP_SIZE_MIB="512", QCOM_MACOS_WANT_DATA_RAMDISK="0"):
        raise ValueError("Expected the storage-independent Adreno board profile")
    validate_adreno_layout(board)
    cfg = board_config.ufs_config(board)
    last = FULL.total - 1
    usable = FULL.total - 256
    log_first = usable - 8192
    data_pages = log_first - DATA_FIRST
    if LAYOUT_VERSION != 3 or cfg != dict(
            board, QCOM_MACOS_UFS_LAYOUT="3", QCOM_MACOS_FLASH_METHOD="edl", QCOM_MACOS_LUN0_TOTAL_SECTORS=str(FULL.total),
            QCOM_MACOS_SECTOR_SIZE="4096", QCOM_MACOS_EFI_FIRST_LBA="256", QCOM_MACOS_EFI_LAST_LBA="131327",
            QCOM_MACOS_USERDATA_FIRST_LBA="131328", QCOM_MACOS_USERDATA_LAST_LBA=str(usable - 1), QCOM_MACOS_USERDATA_BLOCKS=str(usable - 131328),
            QCOM_MACOS_BOOTLOG_BLOCKS="8192", QCOM_MACOS_EARLYLOG_START_LBA="16", QCOM_MACOS_EARLYLOG_COUNT="240"):
        raise ValueError("Derived UFS layout_version=3 or LUN 0 geometry differs from the model")
    files = install_files()
    primary, backup = files["gpt_main0.bin"], files["gpt_backup0.bin"]
    edges = (256, 131328, DATA_FIRST, log_first, usable)
    entries = b"".join(struct.pack("<16s16sQQQ72s", UUID(kind).bytes_le, UUID(ident).bytes_le,
                                   edges[i], edges[i + 1] - 1, 0, label.encode("utf-16le"))
                       for i, (label, kind, ident) in enumerate(V3_ROLES)).ljust(128 * 128, b"\0")
    if (BLOCK != 4096 or (primary, backup) != FULL.gpt()
            or len(primary) != 6 * BLOCK or primary[510:512] != b"\x55\xaa"
            or struct.unpack_from("<B3xII", primary, 450) != (0xee, 1, last)
            or primary[2 * BLOCK:] != entries or backup[:-BLOCK] != entries):
        raise ValueError("GPT v3 slot order, bounds, GUIDs, attributes or mirror differ")
    headers = ((primary[BLOCK:2 * BLOCK], 1, last, 2), (backup[-BLOCK:], last, 1, last - 4))
    for header, here, other, table in headers:
        crc = zlib.crc32(header[:16] + bytes(4) + header[20:92])
        if struct.unpack_from("<8sIIIIQQQQ16sQIII", header) != (
                b"EFI PART", 0x10000, 92, crc, 0, here, other, 256, usable - 1,
                UUID("8A4E5138-4200-4D41-834F-533237323032").bytes_le, table, 128, 128, zlib.crc32(entries)):
            raise ValueError(f"GPT header, usable range or CRC mismatch at LBA {here}")

    patches = ET.fromstring(files["patch0.xml"])
    if files["zero_4k.bin"] != bytes(BLOCK) or patches.tag != "patches" or patches.attrib or len(patches):
        raise ValueError("expected a zero log block and no GPT patches")
    if PACKAGE_FILES.count("userdata-root.img") != 1:
        raise ValueError("The UFS XML package must include the complete System image")
    if (DATA_IMAGE != DATA_FILE or PACKAGE_FILES.count(DATA_FILE) != 1 or DATA_FILE in files
            or {"init-data-v2.bin", "scratch-data.img"} & (set(files) | set(PACKAGE_FILES))):
        raise ValueError("macos-data.simg must be a separate first-install image without a RAM seed or marker")
    for first, name in ((True, "rawprogram-install.xml"), (False, "rawprogram0.xml")):
        plan = [("macos-system", "userdata-root.img", 131328, 4297728),
                ("EarlyLogClear", "zero_4k.bin", 16, 1), ("BootLogClear", "zero_4k.bin", log_first, 1)]
        if first:
            plan.append(("macos-data", DATA_FILE, DATA_FIRST, data_pages))
        plan.extend([("efi", "esp.img", 256, 131072), ("BackupGPT", "gpt_backup0.bin", last - 4, 5),
                     ("PrimaryGPT", "gpt_main0.bin", 0, 6)])
        xml = ET.fromstring(files[name])
        if xml.tag != "data" or xml.attrib or len(xml) != len(plan) or list(FULL.programs(first_install=first)) != plan:
            raise ValueError(f"{name} and installer must use the same ordered extents")
        for node, (label, filename, start, count) in zip(xml, plan):
            expected = dict(label=label, filename=filename, start_sector=str(start), num_partition_sectors=str(count),
                            physical_partition_number="0", SECTOR_SIZE_IN_BYTES="4096", file_sector_offset="0",
                            sparse="true" if filename == DATA_FILE else "false", start_byte_hex=hex(start * BLOCK),
                            partofsingleimage="false", read_back_verify="false")
            if node.tag != "program" or len(node) or node.attrib != expected:
                raise ValueError(f"{name} incorrect range or target for {label}")

    # Development rawprogram and dynamic GPT patches use a separate generator.
    with tempfile.TemporaryDirectory(prefix="qcom-macos-tla-xml-") as folder:
        write_rawprogram_and_patch(Path(folder), BLOCK, FULL.total, 256, 131072, 131328, 4297728, 8192, 16)
        for name, tag in (("rawprogram0.xml", "program"), ("patch0.xml", "patch")):
            root = ET.parse(Path(folder) / name).getroot()
            if not len(root) or any(node.tag != tag or len(node) or node.get("physical_partition_number") != "0"
                                    or node.get("SECTOR_SIZE_IN_BYTES") != "4096" for node in root):
                raise ValueError(f"Legacy {name} must target LUN 0 with 4096-byte blocks")

    errors = []
    ordered = source_order_checker("UfsPartitionSafety", REPO_ROOT, errors)
    ordered("scripts/lib/build_plan.py", 'self.add("apfs-data",', '"scripts/30-storage/build-apfs-data.py"',
            'args.extend(("--data-image", self.data_image))', 'bundle_deps.append("apfs-data")')
    ordered("scripts/30-storage/build-apfs-data.py", "def pack_image(", "apfs.validate_superblock(",
            "apfs.checkpoint_descriptors(nx, blocks)", "apfs.DONT_CARE", "apfs.RAW", "def _produce(", "disk.truncate(FULL.data_bytes)",
            '"newfs_apfs"', "pack_image(raw, image, FULL.data_pages)", "apfs.validate_image(candidate, FULL.data_pages)")
    ordered("scripts/lib/mk_edl_bundle.py", "def write_install_files(", "shutil.copyfile(data_image, directory / DATA_IMAGE)",
            "validate_image(directory / DATA_IMAGE, FULL.data_pages)", "board_config.ufs_config(image_config(",
            "auto = validate_esp_receipt(args.esp_image, meta,",
            'if auto != (cfg["QCOM_MACOS_TARGET_NAME"] == board_config.RESIDENT_NAME)', "raise SystemExit(",
            "validate_adreno_esp(args.esp_image, meta,", 'read_start(args.esp_image, "auto")',
            "write_install_files(staged, args.data_image)",
            "layout_version=LAYOUT_VERSION")
    ordered("scripts/40-deploy/install-ufs.py", "def verify(package, *, install=True):",
            "name for name in PACKAGE_FILES if install or name != DATA_IMAGE",
            'info["layout_version"] != LAYOUT_VERSION', 'info["lun"] != 0', 'info["sector_size"] != BLOCK',
            "FULL.store().items()", "FULL.programs(first_install=True)", "check_regular(package / name, blocks * BLOCK)",
            'with (package / "userdata-root.img").open("rb")', "header = stream.read(BLOCK)",
            '(b"SHNGROOT", 2, FULL.root_blocks * BLOCK)', 'pieces = {"userdata-root.img": hashes["userdata-root.img"]}',
            "for name in files:", "DataImage(package / name, FULL.data_pages, hashes[name])",
            "checksum.update(block)", "pieces[name, offset] = part.hexdigest()", "if checksum.hexdigest() != hashes[name]:",
            "raise ValueError(", "def program(", "lba + blocks > FULL.total",
            "if digest(path) != expected:", "self.session.write(lba, path)",
            "if not self.matches(lba, blocks, expected, aggregate):",
            "def image(", "(start, count) != (FULL.system_first, FULL.root_blocks)",
            'installed = hashlib.sha256() if name == "userdata-root.img"',
            "if self.matches(lba, size // BLOCK, expected, trial):", "installed = trial", "if verify_only:",
            "raise ValueError(", "stream.seek(offset)", "self.program(label, lba, path, expected,",
            "aggregate=installed)", "if installed.hexdigest() != pieces[name]:", "raise ValueError(",
            "def deploy(", "FULL.programs(first_install=install)", 'verify_only=not install and label == "macos-system"',
            "def run(", "verify(package, install=install)", "if not write:", "return", "with Firehose(",
            "Installer(session, work).deploy(package, info, pieces, install=install)",
            "def main(", 'mode.add_argument("--install"', 'mode.add_argument("--update"',
            "write = args.yes and not args.dry_run", "if write and not (args.install or args.update):",
            "run(HERE, install=args.install, write=write, location=port)",
            forbidden=r"install-account|FirstAccount|Q8BPEND1|personalize|User Template|blank-data")
    ordered("scripts/lib/qcom_macos_edl.py", "def _transfer(", "*self._memory_args", '"--lun", "0"',
            "serial != self._serial", "raise FirehoseError(", "def write(", "if self._serial is None:",
            "raise FirehoseError(", '"--memory", "UFS"', "from legacy_ufs import FULL",
            forbidden=r"""["']--(?:memory["'](?!,\s*["']UFS["'])|lun["'](?!,\s*["']0["']))""")
    if errors:
        raise ValueError("\n".join(errors))
    if (REPO_ROOT / "scripts/30-storage/install-account.py").exists():
        raise ValueError("scripts/30-storage/install-account.py must not exist")


def sample_nxsb(*, pages=None, xid=1, identity=1) -> bytes:
    """A checksummed APFS container header, independent of the package and its UUID."""
    if pages is None:
        from legacy_ufs import FULL

        pages = FULL.data_pages
    block = bytearray(4096)
    struct.pack_into("<QQII4sIQ", block, 8, 1, xid, 0x80000001, 0, b"NXSB", 4096, pages)
    block[72:88] = UUID(int=identity).bytes
    low = high = 0
    for (word,) in struct.iter_unpack("<I", block[8:]):
        low += word
        high += low
    modulus = 0xffffffff
    first = modulus - (low + high) % modulus
    struct.pack_into("<II", block, 0, first, modulus - (low + first) % modulus)
    return bytes(block)


def check_deployment(work: Path) -> None:
    """Run Installer.deploy on three RAW pages and a hole, without any transport or large images."""
    import apfs_partition
    from legacy_ufs import FULL
    from ufs_layout import BLOCK

    install = import_module("install-ufs")
    fresh = sample_nxsb()
    head, tail = fresh + b"A" * BLOCK, b"B" * BLOCK
    holes = FULL.data_pages - 3
    crc = zlib.crc32(tail, apfs_partition.crc_zeros(zlib.crc32(head), holes))
    sparse = (struct.pack("<I4H4I", 0xed26ff3a, 1, 0, 28, 12, BLOCK, FULL.data_pages, 3, crc)
              + struct.pack("<HHII", 0xcac1, 0, 2, 12 + len(head)) + head
              + struct.pack("<HHII", 0xcac3, 0, holes, 12)
              + struct.pack("<HHII", 0xcac1, 0, 1, 12 + len(tail)) + tail)
    path = work / DATA_FILE
    path.write_bytes(sparse)
    # No OS file tree in this fixture. Keep sparse coverage, CRC, NXSB,
    # file identity, RAW iteration and readback checks in the real path.
    with patch.object(apfs_partition, "_check_template") as template:
        image = install.DataImage(path, FULL.data_pages, hashlib.sha256(sparse).hexdigest())
        if template.call_count != 1:
            raise ValueError("APFS installation media must pass the unconfigured template check")

    primary, backup = FULL.gpt()
    mirror = FULL.total - 5
    zero = bytes(BLOCK)
    live = sample_nxsb(xid=82, identity=2)
    last_page = FULL.log_first - 1
    disk = {0: primary, mirror: backup, DATA_FIRST: live, DATA_FIRST + 1: zero, last_page: zero}
    actions, writes = [], []
    after_esp = {}

    class MemoryLun:
        fail_tail = True

        def read(self, lba, blocks, dest):
            if len(disk[lba]) != blocks * BLOCK:
                raise RuntimeError(f"Unexpected read at LBA {lba} for {blocks} blocks")
            dest.write_bytes(disk[lba])

        def write(self, lba, src):
            contents = src.read_bytes()
            if lba not in (DATA_FIRST, DATA_FIRST + 1, last_page) or len(contents) != BLOCK:
                raise RuntimeError("Data write outside the three RAW pages")
            writes.append((lba, contents))
            disk[lba] = zero if self.fail_tail and lba == last_page else contents

    class MemoryInstaller(install.Installer):
        def image(self, package, pieces, op, *, verify_only=False):
            actions.append((op, verify_only))
            if op[1] == DATA_FILE:
                super().image(package, pieces, op, verify_only=verify_only)
            elif op[0] == "efi":
                disk.update(after_esp)

    lun = MemoryLun()
    device = MemoryInstaller(lun, work)
    info = {"storage": FULL.store()}
    pieces = {DATA_FILE: image}

    def reject(reason, *, first=False):
        actions.clear()
        writes.clear()
        try:
            device.deploy(work, info, pieces if first else {}, install=first)
        except ValueError:
            return
        raise ValueError(f"Installer accepted {reason}")

    plan = [(op, False) for op in FULL.programs(first_install=True)]
    reject("a failed RAW readback", first=True)
    if (actions != plan[:4] or disk[DATA_FIRST] != zero or
            writes != [(DATA_FIRST, zero), (DATA_FIRST + 1, head[BLOCK:]), (last_page, tail)]):
        raise ValueError("A partial install must leave block zero invalid and stop before publishing ESP or GPT")
    lun.fail_tail = False
    actions.clear()
    writes.clear()
    device.deploy(work, info, pieces, install=True)
    if (actions != plan or writes != [(DATA_FIRST, zero), (last_page, tail), (DATA_FIRST, fresh)]):
        raise ValueError("Install retry must recheck RAW blocks, skip holes and commit NXSB last")

    # ESP updates use the live Data container. Require the same GPT and first block on readback.
    disk[DATA_FIRST] = live
    actions.clear()
    writes.clear()
    device.deploy(work, info, {}, install=False)
    update = [(("macos-system", "userdata-root.img", 131328, 4297728), True),
              (("efi", "esp.img", 256, 131072), False)]
    if actions != update or writes:
        raise ValueError("Update must verify the system and write only the ESP")
    for lba, damaged in ((0, bytes(len(primary))), (mirror, bytes(len(backup))),
                         (DATA_FIRST, zero), (DATA_FIRST, b"SHNGDATA".ljust(BLOCK, b"\0")),
                         (DATA_FIRST, b"Q8BINIT2".ljust(BLOCK, b"\0")),
                         (DATA_FIRST, sample_nxsb(xid=0)),
                         (DATA_FIRST, sample_nxsb(pages=FULL.data_pages - 1)),
                         (DATA_FIRST, live[:-1] + b"\1")):
        original = disk[lba]
        disk[lba] = damaged
        reject(f"invalid GPT or Data at LBA {lba}")
        if actions or writes:
            raise ValueError("Update must reject incompatible media before transferring images")
        disk[lba] = original
    for lba, changed in ((0, bytes(len(primary))), (mirror, bytes(len(backup))),
                         (DATA_FIRST, sample_nxsb(xid=82, identity=3)),
                         (DATA_FIRST, sample_nxsb(xid=83, identity=2))):
        original = disk[lba]
        after_esp[lba] = changed
        reject(f"a change at LBA {lba} during ESP update")
        if actions != update or writes:
            raise ValueError("Expected final GPT and live NXSB comparison after ESP update")
        after_esp.clear()
        disk[lba] = original


def check_nvme_plan() -> None:
    """Compare the on-disk GPT in native sectors with NvmeBootStorage's MiB windows."""
    from nvme_layout import NvmeLayout
    from ufs_layout import BLOCK, EARLY_LOG

    if EARLY_LOG * BLOCK != 65536:
        raise ValueError("NVMe early log must follow the primary GPT at 64 KiB")
    for sector in (512, 4096):
        per_mib = (1 << 20) // sector
        sizes = ((262144, 0), (262144, 1), (488386, 352256 // sector), (3815447, 876544 // sector))
        for whole, extra in sizes:
            count = whole * per_mib + extra
            layout = NvmeLayout(sector, count)
            primary, mirror = layout.gpt()
            layout.validate_gpt(primary, mirror)
            tail = count - 1 - 16384 // sector
            if struct.unpack_from("<Q", mirror, len(mirror) - sector + 72)[0] != tail:
                raise ValueError("NVMe backup table no longer follows the physical last LBA")
            edges = (1, 513, 17305, whole - 33, whole - 1)
            for slot, (start, limit) in enumerate(zip(edges, edges[1:])):
                extent = struct.unpack_from("<QQ", primary, 2 * sector + slot * 128 + 32)
                if extent != (start * per_mib, limit * per_mib - 1):
                    raise ValueError(f"NVMe GPT slot {slot + 1} disagrees with the model")
            if layout.data_pages != (whole - 33 - 17305) * 256 or layout.root_blocks != 4297728:
                raise ValueError("NVMe APFS capacity or system guard differs from the model")

    errors = []
    ordered = source_order_checker("NvmeBootStorage", REPO_ROOT, errors)
    ordered("specs/tla/NvmeBootStorage.cfg", "ControllerSafety", "BootDiskBinding", "AccessOrder")
    ordered("scripts/40-deploy/install-nvme.py", "validate_esp_receipt(esp, info,", "nvme=True)",
            'verifier["verify_boot"](esp, info,', "nvme=True)", "_check_inputs(before)")
    ordered("scripts/lib/nvme_install.py", "def _install_data(", 'target.put("Data invalidation"',
            'target.put("Data RAW"', 'target.put("Data NXSB"', "def deploy(",
            "old_backup = target.fetch(", "_system(target,", 'target.put("early log"',
            'target.put("boot log"', "_install_data(target,", 'target.image("EFI"',
            'target.put("backup GPT"', 'target.put("primary GPT"', "layout.validate_gpt(main,",
            "target.fetch(store, BLOCK) != nxsb")
    ordered("scripts/lib/storage_plan.py", "def build_plan(", "index.add(main)", "index.add(mirror)",
            "index.image(system,", "whole.hexdigest() != IMAGE_SHA256", "index.data(data,",
            "commit = len(index.records)", "index.image(esp,", "index.add(mirror)", "index.add(main)",
            "_check_inputs(inputs)", "HEADER.pack(")
    ordered("scripts/lib/storage_tcp.py", "def transmit(", "plan.check_inputs()", "connection.sendall(LENGTH",
            "plan.payload(index)", '_message(connection, count, b"R")', "plan.check_inputs()",
            "connection.sendall(digest)", '_message(connection, count, b"F")')
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS receive_plan(", "matches(&plan, bytes, approved)",
            '"Q8BNVI01"', "REQUIRE(!target_ufs", "plan.header.fingerprint, fingerprint", "nvme_plan_valid(",
            "static EFI_STATUS transfer(", "TRY(receive_plan(mode))", "TRY(data_check(1))", "TRY(receive_record(i))",
            "if (!onboard) TRY(data_check(mode == NVME_PLAN_INSTALL))", "TRY(verify_gpt())", "message('R'",
            "boot_log_equal(confirmed, approved", "TRY(write_part(part, data))", "TRY(disk->FlushBlocks(disk))",
            "TRY(verify_gpt())", "TRY(data_check(0))", "message('F'")
    ordered("board/drivers/ShengUfs/NativeUfs.cpp", "static bool startNvmeRoot (", "qcom_macos_nvme_start (",
            '!PE_parse_boot_argn ("q8b-nsid", &selected, sizeof (selected)) || selected != nsid',
            "return false;", "gNvme = {", "bool NativeUfs::start (", 'PE_parse_boot_argn ("q8b-nvme",',
            "nvme != 1 || probe || rootMode != 1", "return false;",
            "if (!(nvme ? startNvmeRoot (&why) : hostBringUp (&why)))")
    ordered("board/drivers/ShengUfs/NativeUfs.cpp", "unsigned native_ufs_store_gpt_check (",
            "IOLockLock (gStoreGptLock)", "result = gNvme.gptFailure", "result = checkStoreGpt (",
            "if (result && (gNvme.active () || kRecoveryStorage))", "__atomic_store_n (&gNvme.gptFailure, result",
            "IOLockUnlock (gStoreGptLock)")
    ordered("board/drivers/ShengUfs/RootCommands.h", "bool hostInWindow (", "gNvme.writeProtected ()",
            "IOReturn hostWrite4k (", "IOLockLock (gStoreGptLock)", "!gHostPanic", "hostInWindow (lba, blocks)",
            "gNvme.write4k (lba, blocks, src)", "IOLockUnlock (gStoreGptLock)")
    ordered("board/drivers/ShengUfs/NativeUfsData.h", "NativeUfsData::flush (", "IOLockLock (gStoreGptLock)",
            "native_ufs_store_sync ()", "if (stopping)", "closeNativeApfs ()",
            "IOLockUnlock (gStoreGptLock)")
    ordered("board/package/BootLog.c", "native_ufs_log_open(&first, &blocks, &why)",
            "prev_log_copy(first, blocks, native_ufs_log_read,", "native_ufs_log_write(LogSlotFirst")
    if errors:
        raise ValueError("\n".join(errors))


def check_cable_install() -> None:
    from cable_fastboot import CHUNK, ESP_COUNT, COUNT
    from ufs_layout import BLOCK, EFI_BLOCKS

    _config("CableInstall", dict(image_geometry(), EspParts=ESP_COUNT, SystemParts=COUNT),
            "Safe WriteBoundary Publication Handoff FinishOnce", "WriteOrder Resolves")
    if (CHUNK, ESP_COUNT, COUNT) != (8 << 20, 64, 2099) or EFI_BLOCKS * BLOCK != ESP_COUNT * CHUNK:
        raise ValueError("CableInstall does not match the USB image geometry")
    errors = []
    ordered = source_order_checker("CableInstall", REPO_ROOT, errors)
    ordered("scripts/lib/cable_edl.py", "def _install(", "layout.sector_count - len(backup) // layout.sector_size",
            "transaction = (layout.store_first - 1) * target.scale",
            'publish("Recovery transaction", transaction, bytes(BLOCK))', 'target.image("ESP", ALIGN * target.scale',
            'publish("backup GPT", tail, backup)', 'publish("primary GPT", 0, primary)', "layout.validate_gpt(main, mirror)")
    ordered("scripts/lib/cable_fastboot.py", "def select_ram_disk(", '_expect(client, "Q8B-storage", storage)',
            'fingerprint = _get(client, "Q8B-disk")', "ufs_layout_from_probe(", "NvmeLayout(sector, count)",
            "def _send_image(", '"Q8B-disk" if prefix == "ESP" else "Q8B-session"', "_expect(client, key, identity)",
            "def publish_esp(", "select_ram_disk(client, storage)", 'b"Q8BRAM01" + fingerprint + hashes',
            'def transfer(', '_expect(client, "Q8B-session", session)', '_expect(client, "Q8B-storage", storage)',
            '_expect(client, "Q8B-next", str(COUNT))', '_run(client, "reboot")')
    ordered("firmware/fastboot/ram_install.c", f"ESP_CHUNKS = {ESP_COUNT}", "app->probe(ufs, &app->disk)",
            "recovery_gpt_build(", "app->phase = SELECTED", "static EFI_STATUS publish(",
            "io->revalidate(&app->disk)", "QCOM_MACOS_RECOVERY_TXN_BLOCK * scale", "gpt->edges[QCOM_MACOS_EFI]",
            "gpt->backup_lba", "recovery_write_verified(io, 0, gpt->primary_bytes",
            'boot_log_equal(plan->magic, "Q8BRAM01", 8)', "boot_log_equal(plan->disk, app->disk.fingerprint",
            "app->phase = RECEIVING", "recovery_digest_is(data, size, app->plan.digest[app->next])",
            "app->next == 1 && io->revalidate", "recovery_write_verified(io, lba, NVME_CHUNK",
            "if (++app->next == ESP_CHUNKS)", "if (publish(app))", "app->phase = PUBLISHED")
    ordered("firmware/fastboot/usb/cable.c", "QCOM_MACOS_RECOVERY_SYSTEM_INDEX", "open_system_partition(esp, source)",
            "ROOT_BYTES - (uint64_t)chunk * CHUNK_BYTES", "next_chunk >= CHUNK_COUNT",
            "pwrite(system_fd, data + done, size - done, offset + done)", "if (!cable_target(", "size != expected",
            "memcmp(digest, hashes[next_chunk]", "write_chunk(data, size)", "next_chunk + 1 == CHUNK_COUNT",
            "fsync(system_fd)", "rename(INDEX_PATH, READY_PATH)", "syncfs(index_fd)")
    ordered("firmware/loader/qcom_macos_start.c", "CABLE.EFI", "CABLE.IDX", "CABLE.RDY",
            "receiving == EFI_SUCCESS && ready == EFI_NOT_FOUND", "launch_usb_fastboot(",
            "receiving == EFI_NOT_FOUND && ready == EFI_SUCCESS", "launch_esp_tool(", '"CABLE_RECOVERY", installer')
    ordered("firmware/installer/nvme_install.c", "static EFI_STATUS reset_target(",
            "probe_target(recovery_ufs_lun0(&parent), selected)", "CABLE.RDY", "if (marker) {",
            "recovery_cable(system_table, image, &marker, &selected, &io)")
    ordered("firmware/recovery/media.c", "static EFI_STATUS cable_index(", "REQUIRE(bytes == sizeof(system_index))",
            "if (*consumed) buffer[0] ^= 0xff", "boot_log_equal(buffer, system_index, sizeof(system_index))",
            "EFI_STATUS recovery_cable(", "TRY(reset_source(", "transaction_lba(disk) == gpt.edges[QCOM_MACOS_DATA] - scale",
            "TRY(cable_index(", "TRY(io->revalidate(disk))", "io->transfer(transaction_lba(disk), NVME_PLAN_BLOCK",
            "if (boot_log_equal(io->readback, &transaction, sizeof(transaction)))", "if (!consumed)", "QCOM_MACOS_RESET_RETRY",
            "TRY(check_gpt(io))", "TRY(check_data(io, disk->data_blocks, 1))", "TRY(resume_job(disk, io, 1))",
            "if (!consumed)", "system_index[0][0] ^ 0xff", "TRY(file->Write(file, &size, &byte))",
            "TRY(file->Flush(file))", "TRY(io->flush())", "TRY(cable_index(", "REQUIRE(consumed)",
            "QCOM_MACOS_RECOVERY_FINISH, QCOM_MACOS_RESET_READY", "file->Delete(file)", "if (deleted) return deleted",
            "ResetSystem(EfiResetCold")
    if errors:
        raise ValueError("\n".join(errors))


def check_data_boot() -> None:
    """Bind the published native device and the development-only initializer to their separate layouts."""
    from storage_geometry import native_layout
    from ufs_layout import ALIGN, BLOCK, LOG_BLOCKS

    sample = _config("PersistentDataBoot", {},
                     "TypeOK WindowSafety OneShot DeltaSafety DataSafety NativeSafety Checkpoints",
                     "WriteOrder BootResolves FreshAndResume AutoReboots NativeBoot NativeRefusal",
                     samples=("UfsPages",))["UfsPages"]
    for blocks in (sample, DATA_FIRST + LOG_BLOCKS + 2 * ALIGN, sample + ALIGN + 13):
        disk = native_layout("ufs", BLOCK, blocks)
        limit = (blocks // ALIGN - 1) * ALIGN - LOG_BLOCKS
        pages = limit - DATA_FIRST
        expected = dict(data_mode="native-apfs", store_first_lba=DATA_FIRST, page_first_lba=DATA_FIRST,
                        metadata_blocks=0, data_pages=pages, data_bytes=pages * BLOCK, log_reserve_mib=32)
        if disk.store() != expected or disk.log_first != limit or disk.page_first + disk.data_pages != limit:
            raise ValueError("Native APFS must occupy every Data block, with a separate 32 MiB log")

    errors = []
    ordered = source_order_checker("PersistentDataBoot", REPO_ROOT, errors)
    ordered("scripts/20-kernel/prepare-ramblock.sh", "apply_patch init-empty.patch", "apply_patch ram-trial.patch",
            "apply_patch snapshot.patch")
    ordered("board/patches/ramblock/init-empty.patch",
            "checkHeader (block, pages, seed, &generation)", "if (initEmpty)", "occupied |= byte",
            "reset = occupied == 0;", 'PE_parse_boot_argn("data-init-empty", &init, sizeof init) && init == 1;',
            "overlay.open(ops, pages, seedHash, mode == 1, overlayBits, discardRequested(), initEmpty)")
    native = "board/drivers/ShengUfs/NativeUfs.cpp"
    ordered(native, "prepareStoreGeometry (", 'PE_parse_boot_argn ("q8b-apfs"', "apfs != (layout.qcomMacosV3 ? 1U : 0U)",
            "!qcomMacosV3::validUfsGeometry ()", "hostLun0Blocks () != qcomMacosV3::lunBlocks", "int native_ufs_store_open (",
            "if (gStoreGeometry.qcomMacosV3)", "hostStoreOpen (first, blocks)")
    ordered(native, "bool validApfsSuperblock (", 'memcmp (block + 32, "NXSB", 4)',
            "le32 (block + 36) != qcomMacosV3::kBlockBytes", "le64 (block + 40) != qcomMacosV3::dataBlocks ()",
            "le32 (block) == first", "le32 (block + 4) == second",
            "openNativeApfs (", "!gStoreGeometry.qcomMacosV3", "snapshotSelected ()", "storeMode () != 2",
            "reserveBlocks () != kLogReserveBlocks", "native_ufs_store_gpt_check ()", "if (native_data_persist_gpt)",
            "hostRead4k (0, qcomMacosV3::kDataFirst, 1, block)", "!validApfsSuperblock (block)",
            "native_ufs_store_gpt_check ()", "if (native_data_persist_gpt_after)",
            "hostStoreOpen (qcomMacosV3::kDataFirst, qcomMacosV3::dataBlocks ())", "gStoreRegionFirst = qcomMacosV3::kDataFirst",
            "__atomic_store_n (&gStoreRegionBlocks, qcomMacosV3::dataBlocks (), __ATOMIC_RELEASE)")
    if errors:
        raise ValueError("\n".join(errors))
    with tempfile.TemporaryDirectory(prefix="qcom-macos-apfs-") as work:
        check_deployment(Path(work))


def check_native_io() -> None:
    """Bind the block mapping and retry model to ShengUfs, including its independent C++ GPT table."""
    _config("NativeApfsIO", {}, "TypeOK DirectRange FlushGate Completion", "RetryOrder Resolves",
            samples=("UfsPages",))
    driver = REPO_ROOT / "board/drivers/ShengUfs"
    source = (driver / "RootLayout.h").read_text(encoding="utf-8")
    table = source.partition("kPartitions[] = {")[2].partition("};")[0]
    slots = []
    for name, kind, guid in re.findall(r'"([^"]+)"[^{}]*\{([^{}]+)\},\s*\{([^{}]+)\}', table):
        ids = [bytes(int(byte, 16) for byte in re.findall(r"0x[0-9a-fA-F]+", values)) for values in (kind, guid)]
        slots.append((name, *(str(UUID(bytes_le=value)).upper() for value in ids)))
    if tuple(slots) != V3_ROLES:
        raise ValueError("RootLayout.h disagrees with the GPT v3 slot order, type or unique GUID")

    errors = []
    ordered = source_order_checker("NativeApfsIO", driver, errors)
    ordered("NvmeRoot.h", "uint64_t alignedBlocks ()", "sectorCount / (4096 / sectorBytes) & ~uint64_t (255)")
    ordered("RootLayout.h", "kRootBlocks = 4297728", "kBlockBytes = 4096", "kLogBlocks = 8192",
            "kMiBBlocks = (1U << 20) / kBlockBytes", "kEfiBlocks = 512 * kMiBBlocks",
            "kGuardBlocks = 4 * kMiBBlocks", "kEfiFirst = kMiBBlocks", "kSystemFirst = kEfiFirst + kEfiBlocks",
            "kDataFirst = kSystemFirst + kRootBlocks + kGuardBlocks", "kSystemLast = kDataFirst - 1",
            "static uint64_t logFirst ()", "gNvme.alignedBlocks () : lunBlocks & ~(kMiBBlocks - 1)",
            "end > kDataFirst + kMiBBlocks + kLogBlocks", "end - kMiBBlocks - kLogBlocks",
            "static uint64_t dataBlocks ()", "first = logFirst ()", "first - kDataFirst",
            "lunBlocks <= (UINT64_C (1) << 32) && dataBlocks ()",
            "static bool matchesEntries (", "kEfiFirst, kSystemFirst, kDataFirst, logStart, logStart + kLogBlocks",
            "first = edges[slot], end = edges[slot + 1]",
            "memcmp (entries, role.type, 16)", "memcmp (entries + 16, role.guid, 16)",
            "le64 (entries + 32) != first * scale", "le64 (entries + 40) != end * scale - 1",
            "le64 (header + 32) != lunBlocks - 1", "le64 (header + 48) != logFirst () + kLogBlocks - 1",
            "matchesEntries (entries, 1, logFirst ())", "gNvme.alignedBlocks () <= (UINT64_C (1) << 32)",
            "gNvme.sectorCount - 1 - tableSectors", "matchesEntries (entries, scale, logFirst ())",
            "tableLba = lunBlocks - 1 - kTableBlocks", "qcomMacosV3::lunBlocks = hostLun0Blocks ()",
            "qcomMacosV3::matches (primary, gScratch)",
            "qcomMacosV3::mirrorMatches (primary, gScratch)", "version == 1 && !layout->qcomMacosV3", "version == 2",
            "imageBytes != qcomMacosV3::kRootBlocks * 4096")
    ordered("RootTransportLayout.h", "kDataMax = 131072")
    native = "NativeUfs.cpp"
    ordered(native, "int native_ufs_store_read (", "!blocks", "rel >= gStoreRegionBlocks", "blocks > gStoreRegionBlocks - rel",
            "hostRead4k (0, gStoreRegionFirst + rel, chunk, dst)", "rel += chunk;", "blocks -= chunk;",
            "int storeWrite (", "available = __atomic_load_n (&gStoreRegionBlocks, __ATOMIC_ACQUIRE)",
            "storeMode () != 2", "!blocks", "rel >= available", "blocks > available - rel",
            "hostWrite4k (0, gStoreRegionFirst + rel, chunk, src, fua)", "rel += chunk;", "blocks -= chunk;",
            "int native_ufs_store_write (", "storeWrite (rel, blocks, src, true)",
            "int native_ufs_store_write_cached (", "storeWrite (rel, blocks, src, false)",
            "int native_ufs_store_sync (", "hostSyncCache ()")
    ordered(native, "nativeApfsTransfer (", "kDataMax / qcomMacosV3::kBlockBytes", "gHostPanic || gHost.poisoned",
            "buffer->readBytes (done, stage, bytes) != bytes", "fua ? native_ufs_store_write (block, chunk, stage)",
            "native_ufs_store_write_cached (block, chunk, stage)", "if (!written) return kIOReturnIOError",
            "!native_ufs_store_read (block, chunk, stage)", "buffer->writeBytes (done, stage, bytes) != bytes",
            "done += bytes;", "block += chunk;", "count -= chunk;")
    ordered(native, "gStoreGeometry.qcomMacosV3 ? 0 : kExportBlocks", "first = qcomMacosV3::logFirst ()",
            "qcomMacosV3::matches (primary, block)", "qcomMacosV3::mirrorMatches (primary, block)",
            '#include "NativeUfsData.h"', '"Q8B UFS layout v3')
    device = "NativeUfsData.h"
    ordered(device, 'getProductString ()', '"Q8B native APFS Data"', "reportBlockSize (", "qcomMacosV3::kBlockBytes",
            "reportMaxValidBlock (", "qcomMacosV3::dataBlocks () - 1", "NativeUfsData::start (",
            "openNativeApfs (", "if (failure)", "return false;", 'PE_parse_boot_argn ("data-fua"',
            "registerService ();", "if (published)", "__atomic_store_n (&gNativeApfsDevice,",
            forbidden=r"SHNGDATA|DBRDISK1|Q8BINIT2|seed_identity|data_volume_uuid|data_uuid|data_sha256")
    ordered(device, "NativeUfsData::doAsyncReadWrite (", "!count", "block >= qcomMacosV3::dataBlocks ()",
            "count > qcomMacosV3::dataBlocks () - block", "buffer->getLength () < count * qcomMacosV3::kBlockBytes",
            "kIODirectionIn", "kIODirectionOut", "return kIOReturnBadArgument;",
            "while (online && (!available || flushers))", "if (!online)", "available &= ~(1U << index)",
            "forceUnitAccess ||", "kIOStorageOptionForceUnitAccess", "nativeApfsTransfer (buffer, block, count,",
            "available |= 1U << index", "completion->action (", "status, done)",
            "NativeUfsData::flush (", "++flushers", "while (online && available != allocated)",
            "native_ufs_store_sync ()", "status = kIOReturnIOError", "closeNativeApfs ()")
    ordered(device, "native_qcom_macos_apfs_volume (", "disk->waitQuiet (", 'metaCast ("AppleAPFSVolume")',
            "onNativeApfsDevice (media, disk)", "kIOMediaWritableKey", "selected.get () != media",
            "!selected", "selected->isInactive ()", "&gNativeApfsDevice, __ATOMIC_ACQUIRE) != disk",
            "*device = candidate", "*bytes = qcomMacosV3::dataBlocks () * qcomMacosV3::kBlockBytes")
    retry = "if (!hostRetryable (status, scsi, attempt)) break;"
    progress = ("if (status != kIOReturnSuccess) return status;", "done += chunk;")
    ordered("RootCommands.h", "kBusyRetries = 50;", "bool hostRetryable (",
            "status != kIOReturnNotReady || (scsi != 0x08 && scsi != 0x28) || attempt >= kBusyRetries",
            "return false;", "return true;", "hostRead4k (", "hostScsiDir (slot, lun, cdb, 10, 2,",
            retry, *progress, "hostReadRuns (", "bool hostInWindow (", "!blocks || lba > 0xffffffffULL - (blocks - 1)",
            "blocks <= gStoreBlocks - (lba - gStoreFirst)", "bool hostStoreOpen (", "!hostSnapshotMode ()",
            "gLogFirst >= first + blocks", "hostWrite4k (", "lun != 0", "!hostInWindow (lba, blocks)",
            "fua ? 0x08 : 0", "hostScsiDir (slot, 0, cdb, 10, 1,", retry, *progress,
            "hostFlushLun0 (", "hostScsiDir (slot, 0, cdb, 10, 0,", retry, "return status;",
            "hostSyncCache (", "if (!gNvme.active ()) return hostFlushLun0 ();", "hostQueryReadDesc (")
    if errors:
        raise ValueError("\n".join(errors))


def check_apfs_payload() -> None:
    """Exercise the resident policy with no seed, then inject one stale field or selector at a time."""
    import mk_edl_bundle as edl
    import mk_esp_image as esp
    import resident_package_policy as policy

    slots = {"TrustCache", "RootPolicies", "GpuAddon"}
    if (policy.GRAPHICS_MEMORY_MAP != slots or policy.RAM_GRAPHICS_MEMORY_MAP != slots | {"PackedRAMDisk"}
            or {"scratch-data.img", DATA_FILE} & set(esp.ADRENO_PAYLOAD)):
        raise ValueError("Native boot must omit Data files and ADT RAMDisk slots; keep the development map separate")

    args = ("vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
            "smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 aks-data-identity=2 log=1 apfs-boot-shim=1 "
            "q8b-apfs=1 data-persist=2 log-reserve=32 " + policy.graphics_args(4, 0))
    legacy = args.replace("q8b-apfs=1", "data-init-empty=1").replace("log-reserve=32", "log-reserve=1024")
    policy.validate_boot_args(args, gpu_mode=4)
    policy.validate_boot_args(legacy, gpu_mode=4, legacy=True)

    def must_reject(reason, check, *values, **options):
        try:
            check(*values, **options)
        except SystemExit:
            return
        raise ValueError(f"Resident policy accepted {reason}")

    for key in ("q8b-apfs=1", "data-persist=2", "log-reserve=32", "data-fua=1"):
        must_reject(f"missing {key}", policy.validate_boot_args, args.replace(key, ""), gpu_mode=4)
        wrong = key.partition("=")[0] + "=0"
        must_reject(wrong, policy.validate_boot_args, args.replace(key, wrong), gpu_mode=4)
    for word in ("q8b-apfs=1", "data-init-empty=1", "data-reset=1", "q8b-ram=1", "q8s=1"):
        must_reject(word, policy.validate_boot_args, f"{args} {word}", gpu_mode=4)
    must_reject("APFS selector on legacy media", policy.validate_boot_args, legacy + " q8b-apfs=1",
                gpu_mode=4, legacy=True)

    # The transport-neutral stage becomes a portable ESP only at FAT publication.
    auto = args + " q8b-disk=auto"
    explicit = args + " q8b-nvme=1"
    policy.validate_boot_args(auto, gpu_mode=4, auto=True)
    policy.validate_boot_args(explicit, gpu_mode=4, nvme=True)
    for invalid in (args, explicit, args + " q8b-disk=nvme", auto + " q8b-disk=auto",
                    auto + " q8b-nvme=0", auto + " q8b-nvme=1", auto + " q8b-nsid=7",
                    auto + " q8b-ufs-lun=0", auto + " q8b-rtc=1", auto + " q8b-boot=1"):
        must_reject(f"automatic ESP selectors {invalid[len(args):]!r}", policy.validate_boot_args,
                    invalid, gpu_mode=4, auto=True)
    must_reject("automatic selector in the shared stage", policy.validate_boot_args, auto, gpu_mode=4)
    must_reject("automatic selector on legacy media", policy.validate_boot_args,
                legacy + " q8b-disk=auto", gpu_mode=4, auto=True, legacy=True)
    # Count the replaced selector, longest firmware suffix and terminating NUL independently.
    required = " q8b-nsid=0x00000007 q8b-boot=0x0000000000000001"
    limit = BOOT_ARGS_CAP - 1 - RTC_ARG_LENGTH - len(required) + len("q8b-disk=auto") - len("q8b-nvme=1")
    boundary = (auto + " pad=").ljust(limit, "x")
    policy.validate_boot_args(boundary, gpu_mode=4, auto=True)
    must_reject("truncated automatic handoff", policy.validate_boot_args, boundary + "x", gpu_mode=4, auto=True)

    storage = dict(transport="auto", data_mode="native-apfs", kernel_sha256="a" * 64)
    for nvme in (False, True):
        if not edl.validate_native_storage(storage, nvme=nvme):
            raise ValueError("Both installers must accept the same automatic ESP receipt")
        for stale in (dict(storage, kernel_sha256=""), dict(storage, data_mode="ram"),
                      dict(storage, store_first_lba=DATA_FIRST), dict(storage, nsid=7)):
            try:
                edl.validate_native_storage(stale, nvme=nvme)
            except ValueError:
                continue
            raise ValueError("Installer accepted invalid automatic ESP storage metadata")

    markers = (b"Q8B UFS layout v3", b"Q8B native APFS Data")
    kernel = b"\0".join((*markers, b"q8b-apfs", b"[q8b-gop]", b"NativeLegacyDisplay", b"QcomMacosEthernet",
                         b"q8b-hid", b"aks-keybag", b"[q8b-gpu]", b"NativeAdrenoMetal", b"RadxaQ8BAdrenoClient"))
    policy.validate_kernel(kernel, gpu_mode=4)
    for marker in markers:
        must_reject(f"missing {marker!r}", policy.validate_kernel, kernel.replace(marker, b""), gpu_mode=4)

    manifest = dict(profile="adreno-metal", boot_mode="auto", flag_file="AUTO_BOOT.FLAG",
                    original_trustcache="original", boot_args=args, adt_memory_map=sorted(slots))
    with patch.object(esp, "adreno_metadata", return_value={"boot_args": args}):
        esp.adreno_stage_metadata({}, manifest, usb_host=False, dpu_mode=0)
        for key in ("seed_identity", "data_uuid", "data_volume_uuid", "data_sha256"):
            must_reject(f"stage field {key}", esp.adreno_stage_metadata, {}, {**manifest, key: "legacy"},
                        usb_host=False, dpu_mode=0)
        for slot in ("RAMDisk", "PackedRAMDisk"):
            must_reject(f"ADT slot {slot}", esp.adreno_stage_metadata, {},
                        dict(manifest, adt_memory_map=sorted(slots | {slot})), usb_host=False, dpu_mode=0)


def check_boot_pipeline_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("BootPipelineLifecycle", REPO_ROOT, errors)
    # Check the shared budget at generation and again on the staged ESP inputs.
    limits = ('"vm_compression_limit=294912"', '"vm_max_num_swap_files=1"', '"kern.compressor_pool_multiplier=3"')
    ordered("specs/tla/BootPipelineLifecycle.tla", "FixedWindowArgs ==", '"vm_compressor=2"', *limits)
    ordered("specs/tla/BootPipelineLifecycle.tla", "NativeArgs ==", '"q8b-disk=auto"',
            'ArgLimits == {"ArgsTooLong", "NoRtcRoom"}', r"BootChecks == CounterIO \cup ArgLimits",
            f"RtcArgLength == {RTC_ARG_LENGTH}",
            "CanRecord ==", "Remaining > (IF window = OtherWindow THEN 0 ELSE RtcArgLength)",
            "Cardinality(Parents) = 1", "ResolvedArgs(id, available) ==", '<<"q8b-nvme=1">>',
            r'rtc == IF available /\ Remaining > RtcArgLength THEN <<"q8b-rtc">> ELSE <<>>',
            "nsid == IF nvme THEN <<Parent.nsid>> ELSE <<>>", r"IN prefix \o rtc \o nsid \o <<id>>",
            "BeginAutoBoot ==", r"\E available \in BOOLEAN", "parent |-> Parent", "rtcAvailable |-> available",
            "ResolvedArgs(attempt', available)", "BootDiskBinding ==", "handoff.parent = espParent",
            r'rtc == IF handoff.rtcAvailable /\ bootCheck # "NoRtcRoom" THEN <<"q8b-rtc">> ELSE <<>>',
            "IF espParent = Nvme THEN <<espParent.nsid, attempt>> ELSE <<attempt>>",
            r"handoff.args = prefix \o rtc \o required", "RetryCoverage ==", r"\A available \in BOOLEAN",
            "handoff'.rtcAvailable = available")
    ordered("specs/tla/BootPipelineLifecycle.cfg", "NativeBootPolicy", "BootDiskBinding", "RetryCoverage")
    ordered("scripts/lib/display_log_decoder.py", "LARGE_TRIAL_ARGS =", *limits,
            'FIXED_WINDOW_ARGS = ("vm_compressor=2", *LARGE_TRIAL_ARGS)')
    budget_import = "from display_log_decoder import FIXED_WINDOW_ARGS"
    ordered("scripts/lib/oneshot_bundle.py", budget_import, 'large = meta.get("memory_mib") == 12256',
            'if session in ("setup", "signin"):', '" ".join(FIXED_WINDOW_ARGS) if large else "vm_compressor=2"')
    ordered("scripts/lib/resident_package_policy.py", budget_import, '"adreno-metal": 4', "ADRENO_MEMORY_MIB = 12256", "def graphics_args(",
            '" ".join(FIXED_WINDOW_ARGS) + " " if gpu_mode == 4 else ""', "return memory +",
            "def validate_boot_args(", "graphics = graphics_args(gpu_mode, dpu_mode, bluetooth=bluetooth)",
            "if len(keys) != len(words)", "raise SystemExit(", "window-auto=0", ") + graphics",
            "missing = set(required.split()).difference(words)", "if missing:", "raise SystemExit(")
    ordered("scripts/30-storage/stage-payload.sh", 'elif [ "$PROFILE" = adreno-metal ]', "base_profile=data-resume",
            'if [ "$PROFILE" = adreno-metal ]', 'BOOT_ARGS+=" q8b-apfs=1"')
    ordered("scripts/lib/stage_payload.py", 'native = args.profile == "adreno-metal"',
            "if native and args.data_ramdisk is not None:", "raise SystemExit(",
            "args.memory_mib = resident_package_policy.ADRENO_MEMORY_MIB", "if not native:", "stage_packed_data(",
            "LOG_BLOCKS // ALIGN if native else 1024", "resident_package_policy.graphics_args(gpu_mode,",
            "resident_package_policy.validate_boot_args(args.boot_args,", 'out_dir / "BOOT_ARGS.TXT"')
    ordered("scripts/lib/build_plan.py", "self.universal = self.target.config.name == RESIDENT",
            '"scripts/lib/mk_esp_image.py"', '"--out", self.esp', "if self.universal:", 'args.append("--auto-storage")',
            'self.add("esp-image", args, [self.esp, self.esp.with_suffix(".json")]',
            'build-storage-kit.py"', '"--esp", self.esp, "--system"',
            '"--receiver", receiver', '"--recovery"', 'self.add("os-package",', "installer = self.kit / storage_kit.KIT",
            "installer, action,",
            '"--storage", self.storage, "--transport", self.transport')
    ordered("scripts/lib/mk_esp_image.py", 'AUTO_STORAGE_MARKER = b"[Q8BStart] storage=auto"',
            "def adreno_metadata(", 'args = payload["BOOT_ARGS.TXT"]',
            "resident_package_policy.validate_boot_args(args, usb_host=usb_host, gpu_mode=4,",
            "nvme=nvme, auto=auto", "if (nvme or auto) and any(tag not in kernel for tag in resident_package_policy.NVME_MARKERS)",
            'if data_uuid is not None or "scratch-data.img" in payload:', "raise SystemExit(",
            "memory_map_keys(adt, resident_package_policy.ADRENO_MEMORY_MIB, native=True",
            "def adreno_stage_metadata(", "adreno_metadata(staged,", "adreno_stage_metadata(staged, manifest, usb_host=",
            "marker = AUTO_STORAGE_MARKER if auto", "if marker not in qcom_macos_start.read_bytes():", "raise SystemExit(",
            "selector = resident_package_policy.AUTO_DISK_ARG if auto else resident_package_policy.NVME_ARG",
            'staged["BOOT_ARGS.TXT"] = ', "{graphics['boot_args']} {selector}", "adreno_metadata(staged,",
            "nvme=nvme, auto=auto",
            'tmp_img = work / "esp.img"', "read_adreno_esp(tmp_img,", 'meta["layout_version"] = LAYOUT_VERSION',
            "if auto or nvme:", 'storage = {"transport": "auto" if auto else "nvme", "data_mode": "native-apfs"}',
            "else:", "from legacy_ufs import FULL", "storage = FULL.store()",
            'meta["storage"] = {**storage, "kernel_sha256": manifest["files"]["kernel.macho"]["sha256"]}',
            "elif persistent:")
    ordered("scripts/lib/mk_edl_bundle.py", "def read_start(", 'if read_efi_file(image, "BOOT/BOOTAA64.EFI") != start:',
            'if transport == "auto" and AUTO_STORAGE_MARKER not in start:', "raise ValueError(",
            "def validate_adreno_esp(", "validate_native_storage(data,", "read_adreno_esp(image,",
            "auto=auto, nvme=nvme and not auto", 'data["kernel_sha256"] != hashlib.sha256(staged["kernel.macho"])')

    start = "firmware/loader/qcom_macos_start.c"
    ordered(start, 'QcomMacosBootHealth.h"', "BOOT_FAIL.CNT", "read_attempt(", "!attempt->id", "qcom_macos_health_crc(",
            "store_attempt(", "file->Write(", "file->Flush(", "read_attempt(root, &check)", "boot_log_equal(",
            forbidden=r"delete_named_file\s*\([^;]*(?:counter_path|BOOT_FAIL\.CNT)")
    reader = "firmware/loader/boot_log_reader.h"
    ordered(reader, "boot_log_partition_edges(", "mib = 256 * scale",
            "log_blocks = qcom_macos_full[QCOM_MACOS_LOG].blocks_4k * scale", "limit % mib",
            "limit <= qcom_macos_full[QCOM_MACOS_DATA].first_4k * scale + log_blocks",
            "edges[i] = qcom_macos_full[i].first_4k * scale", "edges[QCOM_MACOS_LOG] = limit - log_blocks",
            "edges[QCOM_MACOS_PARTITIONS] = limit", "boot_log_full_edges(", "mib = (1 << 20) / sector",
            "aligned_end = (last + 1) / mib * mib",
            "boot_log_partition_edges(4096 / sector, aligned_end - mib, edges)", "boot_log_slot_matches(",
            "hd->PartitionStart == edges[slot] && hd->PartitionSize == edges[slot + 1] - edges[slot]",
            "boot_log_check_layout(", "gpt->last != edges[QCOM_MACOS_PARTITIONS] - 1",
            ".first = edges[i], .last = edges[i + 1] - 1")
    ordered(reader, "boot_log_find_userdata(", "part.parent_bytes != esp->parent_bytes",
            "!boot_log_equal(part.path, esp->path,", "boot_log_namespace(", "media->nvme_path = node->SubType == 0x17",
            "!boot_log_j3(esp->path, node)", "!media->nsid || media->nsid == UINT32_MAX",
            "if (media->automatic) media->nvme = media->nvme_path;", "if (media->nvme != media->nvme_path)",
            "return 0;", "boot_log_check_layout(", "nvme ? &qcom_macos_nvme_disk_guid : &qcom_macos_ufs_disk_guid")
    ordered(reader, "boot_log_media_status(", "now->MediaId != original->MediaId", "return BOOT_LOG_MEDIA_CHANGED;",
            "boot_log_disk_read(", "disk->ReadBlocks(disk, original->MediaId", "boot_log_media_status(disk->Media, original)",
            "boot_log_same_parent(", "!boot_log_equal(path, node,", "boot_log_read_disk(",
            "!boot_log_same_parent(path, esp)", "part.parent_bytes != esp->parent_bytes",
            "if (disk || bs->HandleProtocol(", "if (!disk || !found_esp)", "sector != 4096 || last > UINT32_MAX",
            "!boot_log_full_edges(sector, last, edges)", "!boot_log_slot_matches(hd, i, edges)",
            "backup = last - BOOT_GPT_BYTES / sector",
            "boot_log_disk_read(disk, &original, 1,", "!boot_log_check_layout(bs, buffer, data + sector,",
            "boot_log_disk_read(disk, &original, backup,", "!boot_log_check_layout(bs, header, data,",
            "boot_log_disk_read(disk, &original, edges[QCOM_MACOS_LOG]", "boot_log_media_status(esp_io->Media, esp_media)",
            "media->verified = status != BOOT_LOG_NO_MEDIA && status != BOOT_LOG_MEDIA_CHANGED")
    ordered(reader, "read_boot_log(", "boot_log_path(bs, esp,", "!boot_log_namespace(&source, media)",
            "require_disk = media->automatic || media->nvme || media->apfs", "if (require_disk)",
            "boot_log_read_disk(bs, &source, esp_io, &esp_media,",
            "else", "boot_log_find_userdata(bs, &source,", "io->ReadBlocks(")
    ordered("firmware/fastboot/fb_storage.c", "static int matches_full_layout(",
            "!boot_log_full_edges(media->BlockSize, media->LastBlock, edges)",
            "rd_u64_le(hdr + 48) != edges[QCOM_MACOS_PARTITIONS] - 1", "&qcom_macos_ufs_disk_guid",
            "!entry_matches(entry, part->name, &part->unique, edges[i], edges[i + 1] - edges[i])",
            "static void scan_gpt_on_disk(", "!boot_log_namespace(esp, &source) || source.nvme",
            "const UINT64 last = media.LastBlock", "backup = last - GPT_TABLE_BYTES / block",
            "boot_log_disk_read(disk, &media, backup, bytes, mirror)", "!gpt_header_ok(bs, hdr, entries, 1, last, 2)",
            "!gpt_header_ok(bs, mirror + GPT_TABLE_BYTES, mirror, last, 1, backup)",
            "!boot_log_equal(entries, mirror, GPT_TABLE_BYTES)", "matches_full_layout(hdr, entries, &media)",
            "if (full && hd->PartitionNumber == QCOM_MACOS_SYSTEM + 1) stor->part_userdata = io",
            "!is_esp && size > QCOM_MACOS_ROOT_BLOCKS * 4096ULL")
    ordered(start, "required_health(", 'arg_equals(key, args, "q8b-boot")', 'arg_equals(key, args, "q8b-nsid")',
            'arg_equals(key, args, "q8b-ufs-lun")', 'arg_equals(key, args, "q8b-rtc")) return 0;',
            "boot_disk_mode(", "mode = DISK_UFS;",
            'arg_equals(key, end, "q8b-disk") || arg_equals(key, end, "q8b-nvme")',
            "if (selected) return DISK_INVALID;", "selected = 1;", 'arg_equals(key, cursor, "q8b-disk=auto")',
            "mode = DISK_AUTO;", "*auto_offset = key - args;", '"q8b-nvme=1")) mode = DISK_NVME;',
            '"q8b-nvme=0")) return DISK_INVALID;', "mode != DISK_UFS && (!root || !apfs || conflict)",
            "return DISK_INVALID;")
    ordered(start, "resolve_boot_disk(", 'selected[] = u"q8b-nvme=1";', 'offset + sizeof("q8b-disk=auto") - 1;',
            "if (nvme)", "memcpy(args + offset, selected,", "else if (offset)", "--offset;",
            "memmove(args + offset, args + tail, (length - tail + 1) * sizeof(CHAR16))", "return length - (tail - offset)")
    ordered("firmware/loader/boot_args.h", f"BOOT_ARGS_CAP = {BOOT_ARGS_CAP} }};")
    ordered(start, 'RTC_ARG_LENGTH = sizeof(" q8b-rtc=0x0000000000000000") - 1', "static int append_rtc_arg(",
            'lb_str(&arg, " q8b-rtc=")', "lb_hex(&arg, stamp, 16)", "static UINTN append_board_rtc(",
            "rt->GetTime(&time, NULL) != EFI_SUCCESS) goto unavailable", "utc = rtc_utc_seconds(&time)",
            "if (!utc) goto unavailable", "seconds = counter.ticks / counter.frequency",
            "seconds > UINT32_MAX || !append_rtc_arg(args, length, ((UINT64)utc << 32) | seconds)",
            "return length + RTC_ARG_LENGTH;", "unavailable:", "return length;")
    ordered(start, "begin_auto_boot(", "read_attempt(root, &previous)", 'return "FASTBOOT_COUNTER_READ"',
            'if (!length || length > STATIC_ARGS_LIMIT) return "FASTBOOT_COUNTER_ARGS"',
            "boot_disk_mode(args, &auto_offset)", ".automatic = mode == DISK_AUTO, .nvme = mode == DISK_NVME",
            "required_health(args)", "if (mode == DISK_INVALID || !required)", 'return "FASTBOOT_COUNTER_ARGS"',
            'lb_str(lb, "[Q8BStart] storage=auto', "read_boot_log(bs, esp, block, &first, &media)",
            "if (qcom_macos_health_matches(record, first, previous.id, previous.required))", "count = 0;", "record->attempt == id",
            'if (nvme && !media.verified) return "FASTBOOT_NVME_MEDIA"',
            'if (!media.valid_esp || ((media.automatic || media.apfs) && !media.verified)) return "FASTBOOT_STORAGE_MEDIA"',
            'if (count >= 3) return "FASTBOOT_FAILSAFE"',
            "if (media.automatic) length = resolve_boot_disk(args, length, auto_offset, media.nvme)",
            "'1' + count", "if (media.nvme)", 'lb_str(&arg, " q8b-nsid=")', "lb_hex(&arg, media.nsid, 8)",
            "if (record_attempt)", 'lb_str(&arg, " q8b-boot=")', "lb_hex(&arg, id, 16)",
            "UINTN reserve = media.automatic ? RTC_ARG_LENGTH : 0;",
            'if (length + arg.len + reserve >= BOOT_ARGS_CAP) return "FASTBOOT_COUNTER_ARGS"',
            "if (record_attempt)", 'if (!store_attempt(root, &next)) return "FASTBOOT_COUNTER_WRITE"',
            "if (length + RTC_ARG_LENGTH + arg.len < BOOT_ARGS_CAP)",
            "length = append_board_rtc(args, length, system->RuntimeServices, read_counter, lb);",
            "args[length++] = arg.buf[i]", "args[length] = 0;",
            forbidden=r"(?s)UINTN reserve = .*?\bnvme\b.*?length = append_board_rtc\(")

    # A/B payloads build the same installed suffix in a separate loader.
    ordered("firmware/loader/slot_payload.c", '#define RTC_ARG " q8b-rtc=0x"', '#define NSID_ARG " q8b-nsid=0x"',
            '#define BOOT_ARG " q8b-boot=0x"', "sizeof(RTC_ARG NSID_ARG BOOT_ARG) - 1 + 16 + 8 + 16",
            "length - sizeof(AUTO_DISK) + sizeof(NVME_DISK) + suffix < BOOT_ARGS_CAP",
            "static UINT64 board_rtc(", "seconds = counter_seconds();", "if (seconds > UINT32_MAX) return 0;",
            "return ((UINT64)utc << 32) | seconds;", "static void boot_args(", "UINT64 rtc = board_rtc(rt);",
            "if (rtc) cursor = append_hex(cursor, RTC_ARG, rtc, 16);",
            "if (nsid) cursor = append_hex(cursor, NSID_ARG, nsid, 8);",
            "cursor = append_hex(cursor, BOOT_ARG, attempt, 16);", "*cursor = 0;",
            "boot_args(run->args, &view, nsid, boot_attempt, system->RuntimeServices);",
            forbidden=r"(?s)view->args_length;.*?\bnsid\b.*?append_hex\(cursor, RTC_ARG,")

    ordered("board/package/BootLog.c", "static int qcom_macos_read_clock(",
            "qcom_macos_trial_utc(firmware_rtc, log_ticks(), frequency, seconds)",
            "static void qcom_macos_clock_start(void)",
            'installed = PE_parse_boot_argn("q8b-boot", &attempt, sizeof attempt) && attempt;',
            "if (installed) {", "} else {", "qcom_macos_persistent_login();",
            'if (PE_parse_boot_argn("q8b-rtc", &firmware_rtc, sizeof firmware_rtc) && firmware_rtc)',
            "armdt_platform_clock_register(qcom_macos_read_clock, NULL);",
            "STARTUP(EARLY_BOOT, STARTUP_RANK_SECOND, qcom_macos_clock_start);",
            forbidden=r'(?s)static void qcom_macos_clock_start\(void\).*?"q8b-(?:nvme|nsid|disk|ufs-lun)".*?'
                      r'STARTUP\([^;]*qcom_macos_clock_start\)')

    # Both paths must handle a failed counter update before handing off to the installed kernel.
    begin = "fastboot_reason = begin_auto_boot(BS, li->DeviceHandle, root,"
    rescue = ("if (fastboot_reason)", "enter_fastboot(", "return EFI_SUCCESS;")
    ordered(start, "efi_main(", "if (!fastboot_reason && auto_boot && root)", "memcpy(retry_args, boot_args,",
            begin, "SystemTable, auto_boot)", *rescue, "BS->LoadImage(", "req.BootArgs = boot_args",
            "loader->Boot(loader, &req)", "if (download.handle)", "if (auto_present &&",
            "memcpy(boot_args, retry_args,", begin, "SystemTable, 1)", *rescue,
            "req.Volume = li->DeviceHandle", "loader->Boot(loader, &req)")

    ordered("board/package/QcomMacosBootHealth.h", "qcom_macos_health_sample(", "QcomMacosHealthSamples", "qcom_macos_health_encode(",
            "record.attempt = health->attempt", "record.crc = qcom_macos_health_crc(", "qcom_macos_health_matches(",
            "!attempt || record->attempt != attempt", "record->crc != qcom_macos_health_crc(", '"SHLOG001"',
            "!log->boot_id", "log->first_lba != first_lba", "log->state != 2", "log->write_errors",
            "record->ready_round < QcomMacosHealthSamples", "record->ready_round > log->rounds",
            "required == record->required", "(record->observed & required) == required")
    # A synced header carries the previous samples. Only then can this round count toward readiness.
    ordered("board/package/BootLog.c", '"QcomMacosBootHealth.h"', 'PE_parse_boot_argn("q8b-boot", &boot_health.attempt',
            "init_health();", "qcom_macos_health_encode(boot_log_buffer,", "native_ufs_log_write(0, 1, boot_log_buffer)",
            "native_ufs_log_sync()", "if (ok && !h.write_errors", "qcom_macos_health_sample(")
    ordered("firmware/fastboot/usb/transport.c", '"clear-bootfail"', "clear_bootfail()")
    ordered("firmware/fastboot/usb/boot.c", "int clear_bootfail(", "select_route() != STANDALONE",
            'unlinkat(dir, "BOOT_FAIL.CNT",', "fsync(dir)")
    ordered("firmware/fastboot/fb_storage.c", 'cstr_eq_ci(target, "bootfail")', "BOOT_FAIL.CNT",
            "file->Delete(file) != EFI_SUCCESS", 'cstr_eq_ci(args, "clear-bootfail")',
            'fb_storage_erase_target(stor, "bootfail",', "fb_storage_boot_darwin(",
            forbidden=r"delete_esp_file\s*\([^;]*BOOT_FAIL\.CNT")
    if not errors:
        print("[tla-check] PASS BootPipelineLifecycle source order (window budget, ESP parent, boot arguments, RTC, health and recovery)")
    return errors


def check_console_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("UartDebugConsole", REPO_ROOT, errors)
    console = "board/package/QcomMacosConsole.cpp"
    ordered(console, "bool benchBoot(", "!attempt", 'matches("q8b-commission", 1)', 'matches("data-persist", 2)',
            'matches("q8b-apfs", 1)', 'matches("data-fua", 1)', '"q8b-ram"', '"data-init-empty"', "return true")
    ordered(console, "configureConsole()", 'PE_parse_boot_argn("q8b-boot"', "#ifdef QCOM_MACOS_BOOT_BENCH",
            "if (!benchBoot(attempt)) return false", "commissioning = true", "#else", "return false",
            'PE_parse_boot_argn("q8b-uart"', "qcom_macos_persistent_login()", "!configureConsole()",
            "kernel_thread_start(console,")
    ordered(console, "bool dispatch(", "if (commissioning && data[0] > 3)", "memcmp(data, restart, sizeof restart)",
            "qcom_macos_radio_join(", "return networkCommand(")
    ordered(console, "void receive(", "if (restartScheduled) return", "memcmp(request.tag,", "request.checksum",
            "request.sequence <= sequence", "sequence = request.sequence", "dispatch(request.data)",
            "if (!line(ack)) continue", "commissioning && ok && request.data[0] == 6", "qcom_macos_schedule_reboot()")
    ordered("board/package/BootLog.c", "int qcom_macos_schedule_reboot(", "kernel_thread_start(clean_reboot,")
    if not errors:
        print("[tla-check] PASS UartDebugConsole source order (resident gate, dispatch, ACK and orderly reboot)")
    return errors


def check_radio_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("WirelessRadioHandoff", REPO_ROOT / "board", errors)
    ordered("patches/xnu-12377/radxa-q8b-radio-dma.patch", "base <= (1ULL << 32) - QCOM_MACOS_RADIO_POOL_SIZE",
            "held == QCOM_MACOS_RADIO_POOL_SIZE / PAGE_SIZE", "qcom_macos_radio_pool_va = phystokv(base)")
    ordered("package/QcomMacosMtDma.cpp", "pa < 0x80000000u", "uint64_t(pa) + bytes > (1ULL << 32)",
            "ml_vtophys(va + off) != pa + off", "__atomic_store_n(&state, Ready")
    ordered("package/QcomMacosRadio.cpp", "if (!qcom_macos_mt_dma_pool_init(", "return false;", "radxa_q8b_pcie_wifi_start()")
    ordered("patches/radio/qcom-macos-firmware.patch", "ringReset(rxData)", "if (!radxa_q8b_pcie_wifi_master(true))",
            "GLO_TX_DMA_EN | GLO_RX_DMA_EN);")
    ordered("patches/radio/qcom-macos-firmware.patch", "radxa_q8b_pcie_wifi_master(false)", "if (!idle || !masterOff) return;",
            "ringFree(txData)", "quiesced = true")
    ordered("package/QcomMacosConsole.cpp", 'PE_parse_boot_argn("q8b-radio"', "&& radio) networkAllowed = false")
    ordered("package/QcomMacosEthernet.cpp", "qcom_macos_wireless_port()", "if (!wireless ||", '"QcomMacosTransport", "MT7925-PCIe"')
    ordered("runtime/qcom_macos_btusb_host.m", "[reader stop]", "[interface destroy]")
    ordered("runtime/qcom_macos_btusb_host.m", "bt->open_cleanup_error = [host close]",
            "int qcom_macos_btusb_close(", "return [host close]")
    ordered("runtime/qcom_macos_btusb_host.m", "rc = qcom_macos_btusb_load_wmt(", "rc = qcom_macos_btusb_probe(",
            "@finally", "closed = qcom_macos_btusb_close(&bt)", "if (closed ||", "result->interface_id = interface_id")
    ordered("runtime/qcom_macos_radio.m", "static int h4_bluetooth(", "rc = qcom_macos_btusb_open(", "bt.open_cleanup_error",
            "rc = qcom_macos_btusb_load_wmt(", "rc = qcom_macos_btusb_reopen(", "rc = qcom_macos_btusb_resume_hci(",
            'open("/dev/q8b-bth4"', "qcom_macos_btusb_complete(&bt, 0x1009", "ioctl(port, QCOM_MACOS_BT_H4_READY",
            'write(STDOUT_FILENO, "R", 1)', "qcom_macos_bt_h4_run(&bt, port,", "close(port)",
            "closed = qcom_macos_btusb_close(&bt)", "if (!rc) rc = closed")
    ordered("runtime/qcom_macos_btusb_host.m", "int qcom_macos_btusb_reopen(", "rc = qcom_macos_btusb_close(bt)",
            "if (rc)", "open_session(bt, true, interface_id)")
    ordered("runtime/qcom_macos_btusb_host.m", "IORegistryEntryGetRegistryEntryID(service, &interfaceID)",
            "expectedID && interfaceID != expectedID", "initWithIOService:service",
            "openedID != expectedID", "desc->bInterfaceNumber != 0")
    ordered("runtime/qcom_macos_btusb_hci.c", "int qcom_macos_btusb_resume_hci(", "int rc = identify(bt)",
            "if (rc) return rc", "return reset_and_identify(")
    ordered("runtime/qcom_macos_bt_h4.c", "qcom_macos_btusb_send(", "++h->commands", "qcom_macos_btusb_event(", "++h->events")
    ordered("runtime/apfs_boot_util.c", "static void load_radio_firmware(", '"--preload"', "posix_spawn(",
            "waitpid(", "if (options.wmt_only || options.h4) load_radio_firmware(")
    ordered("runtime/qcom_macos_radio.m", "static int preload(", "rc = qcom_macos_btusb_load(", "auto_usb && !result.bluetooth_only",
            "qcom_macos_bt_compat(result.interface_id", "if (probe.cleanup_rc || stop_requested) return 3",
            "if (!rc && result.interface_id && !stop_requested)", "rc = qcom_macos_bt_publish(")
    ordered("runtime/qcom_macos_radio.m", "if (options.wmt_only || options.h4) {", 'sysctlbyname("kern.q8b_bt_handoff"',
            "if (!rc) qcom_macos_bt_observe(seconds, &stop_requested, ready_ms)", "return rc;")
    ordered("runtime/qcom_macos_radio.m", "rc = qcom_macos_btusb_run_cancelable(", "result.nonce_reads && result.write_acks",
            "rc == 0 || rc == -ENOENT", "result.scan.stopped", "qcom_macos_bt_publish(", "qcom_macos_bt_observe(")
    ordered("runtime/qcom_macos_bt_system.m", "int qcom_macos_bt_publish(", "qcom_macos_btusb_system_owner()", "system=handoff owner=")
    ordered("runtime/qcom_macos_btusb_peer.c", "++out->nonce_reads", "send_att(bt, handle, response + 1",
            "read_att(bt, handle, 0x13", "if (!rc) ++out->write_acks")
    ordered("runtime/qcom_macos_radio_net.c", "state = probe(", "after = inspect(", "!same_path(&path, &current)",
            "[q8b-net] stage=online dhcp=1")
    ordered("package/QcomMacosRadio.cpp", 'self->quiesce("shutdown")', "self->quiesced", "record(8, result ? -1 : 0)")
    ordered("package/QcomMacosRadio.cpp", "qcom_macos_radio_shutdown()", "__atomic_store_n(&stopping", "__atomic_load_n(&finished",
            "[q8b-radio] stop timeout")
    ordered("package/RadxaQ8BUsb.cpp", "radxa_q8b_usb_shutdown()", "__atomic_store_n(&retire", "__atomic_load_n(&workerDone",
            "USB MP removal pending at reboot")
    ordered("package/BootLog.c", "static void clean_reboot(", "qcom_macos_radio_shutdown();", "radxa_q8b_usb_shutdown();",
            "radxa_q8b_gpu_shutdown();", "reboot_kernel(")
    if not errors:
        print("[tla-check] PASS WirelessRadioHandoff source order (DMA, port, USB handoff, network, ATT, shutdown)")
    return errors


def check_typec_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("TypeCConnector", REPO_ROOT / "board/package", errors)
    ordered("RadxaQ8BTypeCSession.h", "bool apply(", "port.audio(false)", "port.display(flipped, 0, false)",
            "port.detach()", "port.isolate()", "port.route(", "port.attach(wanted)",
            "port.display(flipped, lanes", "port.audio(true)")
    ordered("RadxaQ8BUsb.cpp", "int route(", "phy.power(", "bus.hw.takeOver(", "phy.prepare(", "pins.sbu(")
    ordered("RadxaQ8BUsb.cpp", "int attach(", "dma.prepare(", "phy.role(", "startController(bus)")
    ordered("BootLog.c", "static void clean_reboot(", "radxa_q8b_typec_shutdown();",
            "radxa_q8b_audio_shutdown();", "radxa_q8b_usb_shutdown();")
    if not errors:
        print("[tla-check] PASS TypeCConnector source order (GLINK, mux, DMA, display and audio)")
    return errors


def check_lan_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("DualPortEthernet", REPO_ROOT, errors)
    lan = "board/package/RadxaQ8BLan.cpp"
    pcie = "board/package/RadxaQ8BLanPcie.cpp"
    mac = "board/package/RadxaQ8BLanMac.cpp"
    replay = "scripts/lib/tc9563_lan_verify.py"

    ordered(pcie, "bool closeMaster()", "for (auto &window : pf)", "!command(window, busMaster, 0)",
            "for (auto &window : pf)", "!drainTransactions(window, false)",
            "!command(downstream, busMaster, 0)", "!command(upstream, busMaster, 0)",
            "return command(root, busMaster, 0) && ok")
    ordered(pcie, "bool RadxaQ8BLanBridge::prepare()", "!assignBars(0) || !assignBars(1)", "!validMapping()",
            "!translate()", "prepared = true", "bool RadxaQ8BLanBridge::master(", "if (!portMask) return closeMaster()",
            "validMapping() && translationValid()", "command(root, busMaster, busMaster)",
            "command(pf[i], busMaster, (portMask & (1u << i)) ? busMaster : 0)", "closeMaster();")
    ordered(lan, "memory->prepare() == kIOReturnSuccess", "bool start(unsigned port)", "!allocate()",
            "phy.start(", "length >= RadxaQ8BLanMac::kDmaBytes", "mac.start(", "release();")
    ordered(lan, "bool update()", "radxa_q8b_lan_publish(", "phy.link()", "radxa_q8b_lan_link(index, unsigned(speed), &active)",
            "mac.setLink(active)", "void report()", "failed ? 0 : mac.speed()", "void pollPorts()",
            "if (port.failed)", "radxa_q8b_lan_link(i, 0)", "port.mac.stop()", "port.report()")
    ordered(mac, "kPage = 16384", "bool RadxaQ8BLanMac::start(", "PAGE_SIZE != kPage",
            "dmaPA > (1ull << 36) - kDmaBytes", "ml_vtophys(dmaVA + offset) != dmaPA + offset",
            "if (reset() && configure()) return true")
    ordered(mac, "bool RadxaQ8BLanMac::disable()", "gate(kDmaTx, kTxStopped)", "gate(kDmaRx, kRxStopped)",
            "waitFor(kStatus, pendingStop_", "pendingStop_ = 0", "bool RadxaQ8BLanMac::stop()",
            "if (!needsReset_ && !disable()) return false", "if (!reset()) return false", "dma_ = nullptr")
    ordered(lan, "void worker(", "bridge.prepare()", "ports[1].start(1)) ready |= 2",
            "ports[0].start(0)) ready |= 1", "ready && running() && bridge.master(ready)", "pollPorts();",
            'if (running()) failure = "link-lost"', "shutdownPorts();", "__atomic_store_n(&phase, Finished")
    ordered(lan, "void shutdownPorts()", "radxa_q8b_lan_link_up() && (port.mac.stop()",
            "idle |= 1u << i", "masterOff = bridge.master(0)", "if (!masterOff || idle != ready) return;",
            "ports[i].release()", "radxa_q8b_lan_stop_status(", "!= Finished) return 0",
            "!failure && ready && ready == idle && masterOff")
    ordered(replay, "def _stop(", "stop=1 ready={mask} idle={mask} master=0", "for mask in (1 << port, 3)",
            "def _carrier(", "if int(mac) != port:", "if not bridge or ready:", "active.clear()",
            "def _check_report(", "flags != _STAGES.get(stage)", 'row["bound"] != row["dns"]',
            'row["online"] != 1', 'row["http"] != 200', 'row["content"] != 1')
    ordered(replay, "def _probes(", 'if row["port"] != port:', "continue", "_check_report(row)",
            'errors + delta - row["online"]', "successes.append(at)", "successes.clear()",
            "len(successes) < 2", "exit_at - successes[-1] > _FRESH", "1 <= successes[-1] - successes[-2] <= _FRESH",
            "def _traffic(", "after.tx <= before.tx or after.rx <= before.rx", "start = after.at",
            "def verify(", "_carrier(events, port,", "_probes(notes, port,", "_traffic(active, successes)",
            "_stop(directory, tag, port)")
    if not errors:
        print("[tla-check] PASS DualPortEthernet source order (shared bridge, DMA, stop, per-port probes and traffic)")
    return errors


def check_static_conformance() -> list[str]:
    errs = []

    def must(cond: bool, msg: str):
        if not cond:
            errs.append(f"CONFORMANCE FAIL: {msg}")
        else:
            print(f"[tla-check] PASS {msg}")

    standalone_cfg = (REPO_ROOT / "configs/radxa_q8b_macos27_edl_standalone_defconfig").read_text(encoding="utf-8")
    must("QCOM_MACOS_EFI_FIRST_LBA=256" in standalone_cfg and "QCOM_MACOS_EFI_LAST_LBA=131327" in standalone_cfg,
         "standalone defconfig efi LBA == 256..131327 (512 MiB)")
    must("QCOM_MACOS_ESP_SIZE_MIB=512" in standalone_cfg, "standalone defconfig ESP == 512 MiB")
    dualboot_cfg = (REPO_ROOT / "configs/radxa_q8b_macos27_dualboot_dev_defconfig").read_text(encoding="utf-8")
    for name, config, first in (("standalone", standalone_cfg, 131328), ("dualboot", dualboot_cfg, 23658752)):
        numbers = {key: int(value) for key, value in re.findall(r"^QCOM_MACOS_(\w+)=(\d+)$", config, re.M)}
        limit = numbers.get("LUN0_TOTAL_SECTORS", 0) - 256
        must(numbers.get("SECTOR_SIZE") == 4096 and numbers.get("USERDATA_FIRST_LBA") == first
             and limit > first and numbers.get("USERDATA_LAST_LBA") == limit - 1
             and numbers.get("USERDATA_BLOCKS") == limit - first,
             f"{name} development userdata fits its declared LUN 0 and leaves a 1 MiB margin")

    qcom_macos_start = (REPO_ROOT / "firmware/loader/qcom_macos_start.c").read_text(encoding="utf-8")
    must("AUTO_BOOT.FLAG" in qcom_macos_start and "STANDALONE_AUTO" in qcom_macos_start, "qcom_macos_start.c supports persistent AUTO_BOOT.FLAG")
    must("BOOT_XNU.FLAG" in qcom_macos_start and "ONE_SHOT" in qcom_macos_start, "qcom_macos_start.c supports one-shot BOOT_XNU.FLAG")
    must("ENTER_FASTBOOT.FLAG" in qcom_macos_start and "BOOT_FAIL.CNT" in qcom_macos_start and "Q8BFastboot.efi" in qcom_macos_start,
         "qcom_macos_start.c integrates ENTER_FASTBOOT.FLAG, BOOT_FAIL.CNT failsafe, and Q8BFastboot.efi")

    radxa_q8b_probe = (REPO_ROOT / "firmware/probe/radxa_q8b_probe.c").read_text(encoding="utf-8")
    must("EfiResetWarm" not in radxa_q8b_probe, "radxa_q8b_probe.c does not reference EfiResetWarm")

    fb_proto = (REPO_ROOT / "firmware/fastboot/fb_proto.c").read_text(encoding="utf-8")
    fb_main = (REPO_ROOT / "firmware/fastboot/qcom_macos_fastboot.c").read_text(encoding="utf-8")
    fb_stor = (REPO_ROOT / "firmware/fastboot/fb_storage.c").read_text(encoding="utf-8")
    must("scan_gpt_on_disk" in fb_stor and "hdr[0] != 'E'" in fb_stor and "hdr[4] != 'P'" in fb_stor and "hdr[7] != 'T'" in fb_stor,
         "fb_storage.c performs dynamic GPT partition discovery (EFI PART)")
    must("TLA+" not in fb_proto and "TLA+" not in fb_stor and "TLA+" not in fb_main,
         "Q8BFastboot runtime contains zero hardcoded TLA+ gatekeeper denials")
    must("EfiResetWarm" not in fb_main and "EfiResetWarm" not in fb_stor,
         "Q8BFastboot does not reference EfiResetWarm")

    mk_esp = (REPO_ROOT / "scripts/lib/mk_esp_image.py").read_text(encoding="utf-8")
    from release_names import ESP_APPLICATIONS
    must(ESP_APPLICATIONS.get("QcomMacosFastboot.efi") == "Q8BFastboot.efi"
         and "for host_name, opt_efi in ESP_APPLICATIONS.items():" in mk_esp
         and 'f"::/EFI/Q8B/{opt_efi}"' in mk_esp,
         "QcomMacos Fastboot is installed at the firmware's persistent ESP path")

    mk_edl = (REPO_ROOT / "scripts/lib/mk_edl_bundle.py").read_text(encoding="utf-8")
    must(set(re.findall(r'physical_partition_number="([^"]*)"', mk_edl)) == {"0"},
         "mk_edl_bundle.py targets physical_partition_number=\"0\" ONLY")
    must('SECTOR_SIZE_IN_BYTES="{sector}"' in mk_edl and "QCOM_MACOS_SECTOR_SIZE" in mk_edl,
         "mk_edl_bundle.py honors 4096-byte UFS sector size")

    dockerfile = (REPO_ROOT / "docker/Dockerfile").read_text(encoding="utf-8")
    must("AS sdk-lite" in dockerfile and "AS full-xnu" in dockerfile, "docker/Dockerfile defines sdk-lite and full-xnu stages")

    envsetup = (REPO_ROOT / "envsetup.sh").read_text(encoding="utf-8")
    must(all(fn in envsetup for fn in ("qcom_macos_lunch", "qcom_macos_make", "qcom_macos_flash")),
         "envsetup.sh provides qcom_macos_lunch, qcom_macos_make, qcom_macos_flash")

    ufs_log = (REPO_ROOT / "board/scripts/radxa_q8b_ufs_log.c").read_text(encoding="utf-8")
    must(bool(re.search(r"#define\s+QCOM_MACOS_LBA_HDR\s+16U", ufs_log)), "radxa_q8b_ufs_log.c QCOM_MACOS_LBA_HDR == 16U")
    must(bool(re.search(r"#define\s+QCOM_MACOS_LBA_LOG_END\s+255U", ufs_log)), "radxa_q8b_ufs_log.c QCOM_MACOS_LBA_LOG_END == 255U")
    must("radxa_q8b_ufs_log_panic_dump" in ufs_log, "radxa_q8b_ufs_log.c defines radxa_q8b_ufs_log_panic_dump")

    native_ufs = (REPO_ROOT / "board/drivers/ShengUfs/NativeUfs.cpp").read_text(encoding="utf-8")
    smmu_hdr = (REPO_ROOT / "board/drivers/ShengUfs/SmmuTakeover.h").read_text(encoding="utf-8")
    must("mapPhys (0x15000000ULL, 0x100000, keep)" in native_ufs, "NativeUfs.cpp maps 1 MiB SMMU window")
    must("smmuBypassStream (0xe0," in native_ufs, "NativeUfs.cpp uses SC8280XP UFS SID 0xe0")
    must("0xd0000)" not in smmu_hdr and "0xd0000U" not in native_ufs and "0xd0000," not in native_ufs,
         "No remaining 0xd0000 SMMU span cap in ShengUfs")
    must("(p.pages + banks) * 4096 > 0x100000" in smmu_hdr, "SmmuTakeover.h uses 0x100000 SMMU bound")

    boot_reset = (REPO_ROOT / "board/package/BootReset.c").read_text(encoding="utf-8")
    panic_block_idx = boot_reset.find("case kPEPanicRestartCPU:")
    panic_block = boot_reset[panic_block_idx:] if panic_block_idx >= 0 else ""
    idx_flush = panic_block.find("boot_log_panic_flush();")
    idx_dump = panic_block.find("radxa_q8b_ufs_log_panic_dump(")
    idx_reset = panic_block.find("PsciSystemReset", max(0, idx_dump))
    must(0 <= idx_flush < idx_dump < idx_reset, "BootReset.c orders boot_log_panic_flush -> radxa_q8b_ufs_log_panic_dump -> PsciSystemReset")
    must("EfiResetWarm" not in boot_reset, "BootReset.c does not reference EfiResetWarm")

    common_sh = (REPO_ROOT / "scripts/lib/common.sh").read_text(encoding="utf-8")
    must("native-ufs-coherent=0" in common_sh, "common.sh enforces native-ufs-coherent=0")
    must("window-auto=0" in common_sh, "common.sh enforces window-auto=0")
    code_lines = "\n".join(line for line in common_sh.splitlines() if not line.lstrip().startswith("#"))
    must("armcpu-spi-ipi=1" not in code_lines, "common.sh never emits armcpu-spi-ipi=1")

    flash_esp = (REPO_ROOT / "scripts/40-deploy/flash-esp.sh").read_text(encoding="utf-8")
    must("losetup -f --show --sector-size 512" in flash_esp, "flash-esp.sh mounts ESP with --sector-size 512")
    must("losetup -d" in flash_esp, "flash-esp.sh detaches loop device")

    boot_once = (REPO_ROOT / "scripts/40-deploy/boot-once.sh").read_text(encoding="utf-8")
    must("efibootmgr -n" in boot_once, "boot-once.sh uses volatile efibootmgr -n")
    boot_once_code = "\n".join(line for line in boot_once.splitlines() if not line.lstrip().startswith("#"))
    must("efibootmgr -o" not in boot_once_code, "boot-once.sh never modifies BootOrder (-o)")

    flash_ud = (REPO_ROOT / "scripts/40-deploy/flash-userdata.sh").read_text(encoding="utf-8")
    must("sda-gpt-orig.bin" in flash_ud and "sda1-efi-orig.img.gz" in flash_ud, "flash-userdata.sh checks backups before writing")
    must("QCOM_MACOS_USERDATA_BLOCKS" in flash_ud and "QCOM_MACOS_USERDATA_BLOCKS=7587328" in common_sh and "userdata" in flash_ud,
         "flash-userdata.sh verifies sda3 userdata and 7587328 4K blocks")

    return errs


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--model", choices=SPECS, help="仅运行指定的 TLC 模型和该模型专属的源码检查")
    model = parser.parse_args().model
    specs = (model,) if model else SPECS
    errs = run_tlc_specs(specs)
    paths = [str(REPO_ROOT / "scripts" / folder) for folder in ("lib", "40-deploy")]
    for name, check in (("UfsPartitionSafety", check_ufs_plan), ("NvmeBootStorage", check_nvme_plan),
                        ("StorageInstall", check_storage_install),
                        ("RecoveryInstall", check_recovery_install),
                        ("RecoveryDataReset", check_recovery_data_reset),
                        ("CableInstall", check_cable_install),
                        ("BootSlotUpdate", check_boot_slot_update),
                        ("PersistentDataBoot", check_data_boot),
                        ("NativeApfsIO", check_native_io), ("BootPipelineLifecycle", check_apfs_payload)):
        if name not in specs:
            continue
        try:
            with patch.object(sys, "path", paths + sys.path), redirect_stdout(None):
                check()
        except (OSError, ValueError, KeyError, TypeError, ImportError, RuntimeError, struct.error, ET.ParseError, SystemExit) as error:
            errs.append(f"CONFORMANCE FAIL: {name}: {error}")
        else:
            print(f"[tla-check] PASS {name} storage contract")
    if "BootPipelineLifecycle" in specs:
        errs.extend(check_boot_pipeline_conformance())
    if "UartDebugConsole" in specs:
        errs.extend(check_console_conformance())
    if "WirelessRadioHandoff" in specs:
        errs.extend(check_radio_conformance())
    if "TypeCConnector" in specs:
        errs.extend(check_typec_conformance())
    if "DualPortEthernet" in specs:
        errs.extend(check_lan_conformance())
    if not model:
        errs.extend(check_static_conformance())
    if errs:
        for e in errs:
            print(e, file=sys.stderr)
        return 1
    if not model:
        print("[tla] ALL TLA+ MODELS AND STATIC CONFORMANCE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
