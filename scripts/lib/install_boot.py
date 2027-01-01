"""从正式 ESP 生成首装交接文件。只有构建机需要 mtools。

handoff 是不压缩的 ZIP。ready/偏移记录干净 ESP 到 Recovery 的改动，
cable/偏移再将同一份索引切换到 Fastboot。外层发布包负责压缩和固定摘要。
"""
from __future__ import annotations

from contextlib import contextmanager
import gzip
import hashlib
import mmap
from pathlib import Path
import re
import shutil
import tempfile
import zipfile

from recovery_usb import SECTOR, SYSTEM_INDEX
from ufs_layout import BLOCK, EFI_BLOCKS


ESP_BYTES = EFI_BLOCKS * BLOCK
BUFFER = 4 << 20
# 让 mtools 分配完整的 CABLE.ID。占位内容不符合板端的十六进制会话协议。
_SESSION_SLOT = b"Q8B-CABLE-ID".ljust(32, b"!")


def handoff_index(esp: Path, recovery: Path) -> bytes:
    """开发安装器和发布打包器共用的板端协议及 System 版本检查。"""
    from mk_edl_bundle import read_efi_file
    from recovery_content import CHUNK, SYSTEM_BYTES

    index_bytes = len(range(0, SYSTEM_BYTES, CHUNK)) * hashlib.sha256().digest_size
    with recovery.open("rb") as source, mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as app:
        marker = b"Q8BCableIndexV01"
        start = app.find(marker)
        if start < 0 or app.find("CABLE.RDY".encode("utf-16le")) < 0:
            raise ValueError("Rebuild cable-release with cable Recovery support")
        start += len(marker)
        table = app[start:start + index_bytes]
        if len(table) != index_bytes or hashlib.sha256(table).hexdigest() != SYSTEM_INDEX:
            raise ValueError("Recovery has an incompatible System index")

    loader = read_efi_file(esp, "BOOT/BOOTAA64.EFI")
    if any(name.encode("utf-16le") not in loader for name in ("CABLE.IDX", "CABLE.RDY", "CABLE.EFI")):
        raise ValueError("Rebuild cable-release with cable Q8BStart support")
    if b"Q8B-CABLE-2" not in gzip.decompress(read_efi_file(esp, "Q8B/usb.cpio.gz")):
        raise ValueError("Rebuild cable-release with the USB System writer")
    return table


@contextmanager
def _new_file(path):
    output = path.open("xb")
    try:
        with output:
            yield output
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def _copy_esp(esp, output):
    if esp.stat().st_size != ESP_BYTES:
        raise ValueError("Invalid ESP size")
    digest = hashlib.sha256()
    with esp.open("rb") as source:
        while data := source.read(BUFFER):
            digest.update(data)
            output.write(data)
    return digest.hexdigest().encode("ascii")


def _add_delta(archive, layer, original, staged):
    """合并相邻的变动扇区，限制每个 ZIP 成员的内存用量。"""
    run = bytearray()
    slots = 0
    with original.open("rb") as before, staged.open("rb") as after:
        # 末尾同时读到 EOF，提交最后一段。
        for offset in range(0, ESP_BYTES + SECTOR, SECTOR):
            data = after.read(SECTOR)
            changed = data != before.read(SECTOR)
            if run and (not changed or len(run) == BUFFER):
                if layer == "cable":
                    slots += run.count(_SESSION_SLOT)
                archive.writestr(zipfile.ZipInfo(f"{layer}/{offset - len(run)}"), run)
                run.clear()
            if changed:
                run.extend(data)
    if layer == "cable" and slots != 1:
        raise ValueError("Expected one CABLE.ID slot in the Fastboot changes")


def build_handoff(esp: Path, recovery: Path, output: Path) -> bytes:
    """使用同一份 CABLE.EFI 和索引构建两个首装变体，返回 SYSTEM.IDX。"""
    import runpy
    from mk_esp_image import run_mtools
    from nvme_install import _check_inputs, _revision

    inputs = {esp: _revision(esp, ESP_BYTES), recovery: _revision(recovery)}
    kit = Path(__file__).resolve().parents[1] / "30-storage/build-recovery-kit.py"
    runpy.run_path(str(kit))["check_esp_files"](esp)
    table = handoff_index(esp, recovery)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix="handoff-") as directory:
        ready = Path(directory) / "ready.img"
        cable = Path(directory) / "cable.img"
        with ready.open("xb") as image:
            base_digest = _copy_esp(esp, image)
        run_mtools(["mcopy", "-i", str(ready), str(recovery), "::/EFI/Q8B/CABLE.EFI"])
        shutil.copyfile(ready, cable)
        run_mtools(["mcopy", "-i", str(ready), "-", "::/EFI/Q8B/CABLE.RDY"], table)
        run_mtools(["mcopy", "-i", str(cable), "-", "::/EFI/Q8B/CABLE.IDX"], table)
        run_mtools(["mcopy", "-i", str(cable), "-", "::/EFI/Q8B/CABLE.ID"], _SESSION_SLOT)
        with _new_file(output) as stream, zipfile.ZipFile(stream, "w") as archive:
            archive.comment = base_digest
            _add_delta(archive, "ready", esp, ready)
            _add_delta(archive, "cable", ready, cable)
            _check_inputs(inputs)
    return table


def materialize(esp: Path, handoff: Path, output: Path, *, session: str | None = None) -> None:
    """只写新的临时 ESP。直接安装用 RDY，USB 安装用 IDX 和调用方本次生成的 ID。"""
    if session is not None and (not isinstance(session, str) or not re.fullmatch("[0-9a-f]{32}", session)):
        raise ValueError("Expected a 32-character lowercase hexadecimal cable session")
    ends = {"ready": 0, "cable": 0}
    slots = 0
    try:
        with zipfile.ZipFile(handoff) as archive, _new_file(output) as image:
            if _copy_esp(esp, image) != archive.comment:
                raise ValueError("Handoff does not match the clean ESP")
            for entry in archive.infolist():
                layer, position = entry.filename.split("/")
                offset = int(position)
                size = entry.file_size
                if (layer not in ends or (layer == "ready" and ends["cable"])
                        or offset < ends[layer] or offset % SECTOR or not 0 < size <= BUFFER
                        or size % SECTOR or offset + size > ESP_BYTES):
                    raise ValueError("Invalid ESP handoff extent")
                ends[layer] = offset + size
                if layer == "cable" and session is None:
                    continue
                data = archive.read(entry)
                if layer == "cable":
                    slots += data.count(_SESSION_SLOT)
                    data = data.replace(_SESSION_SLOT, session.encode("ascii"))
                image.seek(offset)
                image.write(data)
            if not all(ends.values()) or (session is not None and slots != 1):
                raise ValueError("Incomplete ESP handoff")
    except zipfile.BadZipFile as error:
        raise ValueError("Corrupt ESP handoff") from error
