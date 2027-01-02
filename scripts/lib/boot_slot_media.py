"""从通用正式 ESP 创建同版 Q8BSLOT1 更新文件或首次安装的双槽 ESP。"""
from __future__ import annotations

from dataclasses import dataclass
import hashlib
import json
import os
from pathlib import Path
import runpy
import struct
import tempfile
import zlib

import mk_edl_bundle as edl
from mk_esp_image import USB_RESCUE, run_mtools, sha256_file
from nvme_install import _check_inputs, _digest, _revision
import recovery_fat as fat
import recovery_usb
from shngroot import IMAGE_SHA256
from ufs_layout import BLOCK, EFI_BLOCKS


SCRIPTS = Path(__file__).resolve().parents[1]
VERIFIER = runpy.run_path(str(SCRIPTS / "50-verify/verify-resident-release.py"))
BUILD = bytes.fromhex(IMAGE_SHA256)
ESP_BYTES = EFI_BLOCKS * BLOCK
SLOT_BYTES = 192 << 20
SLOTS = ("EFI/Q8B/SLOT0.BIN", "EFI/Q8B/SLOT1.BIN")
STATES = ("EFI/Q8B/STATE0.BIN", "EFI/Q8B/STATE1.BIN")
LOADER = "EFI/BOOT/BOOTAA64.EFI"
FLAG = "EFI/Q8B/AUTO_BOOT.FLAG"
PROBES = ("Q8BProbe.efi", "Q8BUfsProbe.efi", "Q8BRamTest.efi")
# 顺序和长度与 slot_payload.c 的 inspect 一致。ADT 为属性头和 qcom_macos_slot_handoff 留出空间。
LIMITS = {
    "kernel.macho": (32, 256 << 20),
    "kernel.macho.adt": (8, (16 << 20) - 36 - 200),
    "kernel.macho.vroot": (32, 128 << 20),
    "kernel.macho.trustcache": (8, 16 << 20),
    "kernel.macho.gpuaddon": (24, 64 << 20),
    "BOOT_ARGS.TXT": (1, 990),
    "DarwinBoot.efi": (64, 16 << 20),
}
PARTS = tuple(LIMITS)
HEADER = struct.Struct("<8sIIQ32sII")
ENTRY = struct.Struct("<QQ32s")


@dataclass(frozen=True)
class TestBinding:
    """仅供显式的离线夹具使用。实际安装由板端根据目标身份初始化 QBS1。"""

    device: bytes
    disk: bytes
    installation: int
    log_first_4k: int


def _positive_u64(value):
    return type(value) is int and 0 < value < 1 << 64


def _state(binding, release, digest):
    if binding is None:
        return bytes(BLOCK)
    if (not isinstance(binding, TestBinding) or not _positive_u64(binding.installation)
            or not _positive_u64(binding.log_first_4k)
            or any(not isinstance(v, bytes) or len(v) != 32 or not any(v)
                   for v in (binding.device, binding.disk))):
        raise ValueError("Invalid QBS1 test binding")
    # qcom_macos_slots_seed(page, binding, QCOM_MACOS_SLOT_A, payload), boot_slots.h.
    page = bytearray(BLOCK)
    struct.pack_into("<4sIQQ32s32s32sQQ", page, 0, b"QBS1", 1, 1, 0, binding.device, binding.disk,
                     BUILD, binding.installation, binding.log_first_4k)
    struct.pack_into("<Q32s32s72xIIII", page, 136, release, BUILD, digest, 0, 2, 0, 0)
    struct.pack_into("<I", page, BLOCK - 4, zlib.crc32(page[:-4]))
    return bytes(page)


def _release(esp):
    from extract_raw_windows import inputs

    info = json.loads(esp.with_suffix(".json").read_bytes(), object_pairs_hook=edl.unique_object)
    if not edl.validate_esp_receipt(esp, info, size=ESP_BYTES, usb_fastboot=True):
        raise ValueError("Expected a production ESP with automatic storage selection")
    # 复用正式发布校验，包括签名根策略、实际 FAT 文件、无诊断配置及 USB 救援。
    _, windows, policies = inputs()
    try:
        health = VERIFIER["verify_boot"](esp, info, ESP_BYTES >> 20, root_policies=(windows, policies))
    except SystemExit as error:
        raise ValueError(str(error)) from error
    if not health:
        raise ValueError("Missing boot health support")
    parts = {name: edl.read_efi_file(esp, "Q8B/" + name) for name in PARTS[:-1]}
    parts["DarwinBoot.efi"] = edl.read_efi_file(esp, "UniXNU/Drivers/DarwinBoot.efi")
    if any(word.partition(b"=")[0] == b"log-sys" for word in parts["BOOT_ARGS.TXT"].split()):
        raise ValueError("Diagnostic BOOT_ARGS.TXT")
    return parts


def _manager(path):
    if not 0 < path.stat().st_size <= 8 << 20:
        raise ValueError("Invalid slot manager length")
    data = path.read_bytes()
    pe = int.from_bytes(data[60:64], "little")
    if (not data.startswith(b"MZ") or pe < 64 or data[pe:pe + 6] != b"PE\0\0\x64\xaa"
            or data[pe + 24:pe + 26] != b"\x0b\x02" or data[pe + 92:pe + 94] != b"\x0a\0"
            or any(Path(name).name.encode("utf-16le") not in data for name in SLOTS)):
        raise ValueError("Expected the AArch64 EFI application with both slot paths")
    return data


def _public_files(esp, manager):
    listing = run_mtools(["mdir", "-a", "-b", "-i", str(esp), "::/EFI/Q8B/"])
    names = {line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()}
    probes = [name for name in PROBES if name.upper() in names]
    public = {LOADER: manager, "EFI/Q8B/Q8BStart.efi": manager, FLAG: b"1"}
    for name in (*USB_RESCUE, "Q8BFastboot.efi", "NVME-LICENSE.TXT", *probes):
        data = edl.read_efi_file(esp, "Q8B/" + name)
        if not data:
            raise ValueError(f"Empty rescue file: {name}")
        public["EFI/Q8B/" + name] = data
    return public


def _slot_header(parts, release):
    header = bytearray(BLOCK)
    HEADER.pack_into(header, 0, b"Q8BSLOT1", 1, BLOCK, release, BUILD, len(PARTS), 0)
    offset = BLOCK
    for index, name in enumerate(PARTS):
        data = parts[name]
        minimum, maximum = LIMITS[name]
        if not minimum <= len(data) <= min(maximum, SLOT_BYTES - offset):
            raise ValueError(f"Invalid slot component length: {name}")
        ENTRY.pack_into(header, HEADER.size + index * ENTRY.size, offset, len(data), hashlib.sha256(data).digest())
        offset += len(data) + (-len(data) % BLOCK)
    return bytes(header), offset


def _write_slot(path, parts, release):
    header, used = _slot_header(parts, release)
    digest = hashlib.sha256()
    with path.open("xb") as stream:
        stream.truncate(SLOT_BYTES)
        stream.write(header)
        digest.update(header)
        for name in PARTS:
            data = parts[name]
            padding = -len(data) % BLOCK
            stream.write(data)
            stream.seek(padding, os.SEEK_CUR)
            digest.update(data)
            digest.update(bytes(padding))
        remaining = SLOT_BYTES - used
        while remaining:
            count = min(remaining, fat.MIB)
            digest.update(fat.ZERO_MIB[:count])
            remaining -= count
        stream.flush()
        os.fsync(stream.fileno())
    if path.stat().st_size != SLOT_BYTES or sha256_file(path) != digest.hexdigest():
        raise OSError("Slot readback failed")
    return dict(bytes=SLOT_BYTES, used_bytes=used, release=release, build=BUILD.hex(), sha256=digest.hexdigest())


def _layout(sizes):
    directories = {"": ["EFI"], "EFI": ["EFI/BOOT", "EFI/Q8B"], "EFI/BOOT": [LOADER],
                   "EFI/Q8B": [name for name in sizes if name.startswith("EFI/Q8B/")]}
    first, counts, used = fat._allocate(directories, sizes)
    volume = fat._Volume.plan(used, 0)
    if volume.efi_blocks * BLOCK != ESP_BYTES:
        raise ValueError("Boot slots and rescue files exceed the 512 MiB ESP")
    return volume, first, counts, used


def _verify_allocation(image, layout):
    volume, first, counts, used = layout
    # _Volume 的偏移包含 GPT 前缀，ESP 文件从 BPB 开始。
    offsets = {name: volume.offset(cluster) - fat.MIB for name, cluster in first.items() if name}
    paths = ["::/" + name for name in offsets]
    listing = run_mtools(["mdir", "-a", "-b", "-/", "-i", str(image), "::/"])
    names = [line.rstrip("/").upper() for line in listing.splitlines()]
    if sorted(names) != sorted(path.upper() for path in paths):
        raise ValueError("Unexpected ESP contents")
    extents = run_mtools(["mshowfat", "-i", str(image), *paths]).splitlines()
    expected = []
    for name in offsets:
        end = first[name] + counts[name] - 1
        span = str(first[name]) if counts[name] == 1 else f"{first[name]}-{end}"
        expected.append(f"::/{name} <{span}>")
    if [line.upper() for line in extents] != [line.upper() for line in expected]:
        raise ValueError("Non-contiguous or displaced FAT allocation")
    with image.open("rb") as stream:
        boot = stream.read(fat.RESERVED)
        fat_size = volume.fat_blocks * BLOCK
        table = stream.read(fat_size)
        chains = b"".join(fat._fat(first, counts)).ljust(fat_size, b"\0")
        if (image.stat().st_size != ESP_BYTES or boot[510:512] != b"\x55\xaa" or boot[82:90] != b"FAT32   "
                or boot[:512] != boot[6 * 512:7 * 512]
                or struct.unpack_from("<HBHBHHBH", boot, 11) != (512, 8, 32, 2, 0, 0, 0xf8, 0)
                or struct.unpack_from("<IIHHIHH", boot, 32) != (ESP_BYTES // 512, fat_size // 512, 0, 0, 2, 1, 6)
                or struct.unpack_from("<I", boot, 512 + 488)[0] != volume.clusters - used
                or tuple(n & 0x0fffffff for n in struct.unpack_from("<II", table)) != (0x0ffffff8, 0x0fffffff)
                or table != stream.read(fat_size) or table[8:] != chains[8:]):
            raise ValueError("Invalid ESP geometry, free space or FAT copies")
        stream.seek(offsets["EFI/Q8B"])
        directory = stream.read(BLOCK)
        for index, name in enumerate((*SLOTS, *STATES), start=2):
            entry = directory[32 * index:32 * (index + 1)]
            size = SLOT_BYTES if name in SLOTS else BLOCK
            short = Path(name).stem.ljust(8).encode() + b"BIN"
            if entry[:11] != short or entry[11] & 0x19 or int.from_bytes(entry[28:], "little") != size:
                raise ValueError(f"Invalid preallocation: {name}")
    return offsets, (volume.clusters - used) * BLOCK


def _stamp_directories(image, layout):
    """Use the same 1980-01-01 dates as the outer Recovery FAT volume."""
    volume, first, counts, _ = layout
    with image.open("r+b") as stream:
        for name in ("", "EFI", "EFI/BOOT", "EFI/Q8B"):
            position = volume.offset(first[name]) - fat.MIB
            stream.seek(position)
            entries = bytearray(stream.read(counts[name] * BLOCK))
            for start in range(0, len(entries), 32):
                if not entries[start]:
                    break
                # VFAT uses these fields for characters and name checksums.
                if entries[start] == 0xe5 or entries[start + 11] == 0x0f:
                    continue
                struct.pack_into("<BHHH", entries, start + 13, 0, 0, 0x21, 0x21)
                struct.pack_into("<HH", entries, start + 22, 0, 0x21)
            stream.seek(position)
            stream.write(entries)
        stream.flush()
        os.fsync(stream.fileno())


def _verify_fat(image, layout, public, page, slot):
    offsets, free = _verify_allocation(image, layout)
    with image.open("rb") as stream:
        stream.seek(offsets[SLOTS[0]])
        if _digest(stream, SLOT_BYTES) != slot["sha256"]:
            raise OSError("SLOT0.BIN readback failed")
        stream.seek(offsets[SLOTS[1]])
        if any(stream.read(fat.MIB) != fat.ZERO_MIB for _ in range(SLOT_BYTES // fat.MIB)):
            raise OSError("SLOT1.BIN is not blank")
        for name in STATES:
            stream.seek(offsets[name])
            if stream.read(BLOCK) != page:
                raise OSError(f"State readback failed: {name}")
    attr = run_mtools(["mattrib", "-i", str(image), "::/" + FLAG])
    if "R" not in attr.partition("::")[0]:
        raise ValueError("Expected read-only AUTO_BOOT.FLAG")
    for name, data in public.items():
        if edl.read_efi_file(image, name.removeprefix("EFI/")) != data:
            raise OSError(f"ESP readback failed: {name}")
    return dict(bytes=ESP_BYTES, sha256=sha256_file(image), free_bytes=free,
                offsets={name: offsets[name] for name in (*SLOTS, *STATES, *public)}, slot=slot)


def _write_esp(image, slot, public, page):
    sizes = {SLOTS[0]: SLOT_BYTES, SLOTS[1]: SLOT_BYTES, STATES[0]: BLOCK, STATES[1]: BLOCK}
    sizes.update({name: len(data) for name, data in public.items()})
    layout = _layout(sizes)
    with image.open("xb") as stream:
        stream.truncate(ESP_BYTES)
    with image.with_name("SLOT1.BIN").open("xb") as stream:
        stream.truncate(SLOT_BYTES)
    # 固定两张 FAT 各 1024 个 512 B 扇区，数据区和每个簇均按 4 KiB 对齐。
    run_mtools(["mformat", "-F", "-c", "8", "-L", "1024", "-N", "51384245", "-v", "Q8BESP", "-i", str(image), "::"])
    run_mtools(["mmd", "-i", str(image), "::/EFI", "::/EFI/BOOT", "::/EFI/Q8B"])
    for name in SLOTS:
        run_mtools(["mcopy", "-i", str(image), str(image.with_name(Path(name).name)), "::/" + name])
    for name, data in {STATES[0]: page, STATES[1]: page, **public}.items():
        run_mtools(["mcopy", "-i", str(image), "-", "::/" + name], data)
    run_mtools(["mattrib", "-i", str(image), "+r", "::/" + FLAG])
    _stamp_directories(image, layout)
    return _verify_fat(image, layout, public, page, slot)


def _build(esp, output, release, build, manager, test_binding):
    if not _positive_u64(release) or not isinstance(build, bytes) or build != BUILD:
        raise ValueError("Expected a positive uint64 release and the pinned SHNGROOT build")
    receipt = esp.with_suffix(".json")
    inputs = {esp: _revision(esp, ESP_BYTES), receipt: _revision(receipt)}
    if manager is not None:
        inputs[manager] = _revision(manager)
    target = fat._destination(output)
    if target and any(target[:2] == revision[:2] for revision in inputs.values()):
        raise ValueError("Output would replace an input")
    loader = _manager(manager) if manager is not None else None
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".boot-slot-") as folder:
        staged = Path(folder) / "SLOT0.BIN"
        result = _write_slot(staged, _release(esp), release)
        with staged.open("rb") as stream:
            recovery_usb.check_slot(stream, 0, release)
        if loader is not None:
            page = _state(test_binding, release, bytes.fromhex(result["sha256"]))
            staged = Path(folder) / "esp.img"
            result = _write_esp(staged, result, _public_files(esp, loader), page)
        _check_inputs(inputs)
        if fat._destination(output) != target:
            raise ValueError("Boot output changed during generation")
        staged.replace(output)
    return result


def build_slot(esp: Path, output: Path, *, release: int, build: bytes = BUILD) -> dict:
    """生成可放入任一槽的原始文件，返回覆盖完整 192 MiB 的 SHA-256。"""
    return _build(esp, output, release, build, None, None)


def build_slot_esp(esp: Path, manager: Path, output: Path, *, release: int, build: bytes = BUILD,
                   test_binding: TestBinding | None = None) -> dict:
    """生成首次装机用 ESP，offsets 从 ESP 的字节零起算。默认两份状态页均待板端初始化。"""
    if manager is None:
        raise ValueError("A slot-aware boot manager is required")
    return _build(esp, output, release, build, manager, test_binding)
