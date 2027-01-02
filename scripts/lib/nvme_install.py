"""Q8B 通用块传输与旧版 NVMe 安装。调用方负责选盘、授权和核验发布物及 EFI 配置。

会话按原生扇区寻址，write 返回时须已完成写入和同步，传输失败须抛出异常。
分区与 APFS 沿用 4 KiB 块。GPT 发布顺序见 UEFI 2.11 §5.3.2。
稀疏空洞语义参见 AOSP system/core 24f226df875c 的 libsparse/output_file.cpp
（Apache-2.0）。NXSB 字段见 Apple File System Reference (2020-06-22) pp. 27–29。
"""
from __future__ import annotations

from contextlib import contextmanager
import hashlib
import os
from pathlib import Path
import stat
import tempfile
from uuid import UUID

from apfs_partition import validate_image, validate_superblock
from nvme_layout import NvmeLayout
from shngroot import IMAGE_SHA256
from ufs_layout import ALIGN, BLOCK, EARLY_LOG
from ufs_layout import SYSTEM_SEGMENT_BYTES as CHUNK


BUFFER = 4 << 20


def _identity(info):
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


def _revision(path, size=None):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or (size is not None and info.st_size != size):
        raise ValueError(f"Invalid installation file type or size: {path.name}")
    return _identity(info)


def _check_inputs(inputs):
    for path, revision in inputs.items():
        if _revision(path) != revision:
            raise ValueError(f"Installation input changed: {path.name}")


@contextmanager
def _open_input(path, revision):
    with path.open("rb") as stream:
        if _identity(os.fstat(stream.fileno())) != revision:
            raise ValueError(f"Installation input changed while opening: {path.name}")
        yield stream
        if _revision(path) != revision:
            raise ValueError(f"Installation input changed while reading: {path.name}")


def _digest(stream, size, *, aggregate=None, output=None):
    """Hash one bounded range while optionally staging it or extending a whole-image digest."""
    digest = hashlib.sha256()
    while size:
        block = stream.read(min(size, BUFFER))
        if not block:
            raise ValueError("Truncated storage transfer")
        size -= len(block)
        digest.update(block)
        if aggregate is not None:
            aggregate.update(block)
        if output is not None:
            output.write(block)
    return digest.hexdigest()


def _system_index(system, size):
    whole = hashlib.sha256()
    segments = []
    with _open_input(system, _revision(system, size)) as source:
        for offset in range(0, size, CHUNK):
            length = min(CHUNK, size - offset)
            segments.append((offset, length, _digest(source, length, aggregate=whole)))
    if whole.hexdigest() != IMAGE_SHA256:
        raise ValueError("Invalid SHNGROOT system SHA-256")
    return segments


def _data_runs(data, pages, file_size):
    """Constrain every source and destination range before the first device transfer."""
    runs = validate_image(data, pages)
    if not runs or runs[0][0] != 0:
        raise ValueError("Missing APFS block zero")
    end = 0
    for first, count, offset in runs:
        if (first < end or count <= 0 or first + count > pages
                or offset < 0 or offset + count * BLOCK > file_size):
            raise ValueError("Invalid APFS RAW extent")
        end = first + count
    return runs


class _Target:
    """All session calls use native LBAs. Reuse private space after each synchronous transfer."""

    def __init__(self, session, layout, work, inputs):
        self.session = session
        self.namespace = getattr(session, "namespace", None)
        self.layout = layout
        self._check_namespace()
        self.scale = BLOCK // layout.sector_size
        self.inputs = inputs
        self.payload = work / "payload.bin"
        self.readback = work / "readback.bin"
        self.read_bytes = self.written_bytes = 0

    def check_inputs(self):
        _check_inputs(self.inputs)

    def source(self, path):
        return _open_input(path, self.inputs[path])

    def _check_namespace(self):
        # File-backed sessions only implement read/write. A probed session also
        # binds the exact last LBA, even when a change would round to the same MiB.
        current = getattr(self.session, "namespace", None)
        if current != self.namespace or (current is not None and current.layout != self.layout):
            raise ValueError(f"{self.layout.medium} namespace or geometry changed")

    def _sectors(self, lba, size):
        self._check_namespace()
        count, remainder = divmod(size, self.layout.sector_size)
        if remainder or not 0 < size <= CHUNK or lba < 0 or lba + count > self.layout.sector_count:
            raise ValueError(f"Invalid {self.layout.medium} transfer at LBA {lba}, {size} bytes")
        return count

    @contextmanager
    def read(self, lba, size):
        count = self._sectors(lba, size)
        self.session.read(lba, count, self.readback)
        self._check_namespace()
        revision = _revision(self.readback, size)
        self.read_bytes += size
        with _open_input(self.readback, revision) as stream:
            yield stream
        self.readback.unlink()

    def fetch(self, lba, size):
        with self.read(lba, size) as stream:
            data = stream.read(size)
            if len(data) != size:
                raise ValueError(f"Truncated {self.layout.medium} readback at LBA {lba}")
            return data

    def _write(self, lba, size):
        self._sectors(lba, size)
        _revision(self.payload, size)
        self.check_inputs()
        self.session.write(lba, self.payload)
        self.written_bytes += size
        self.payload.unlink()

    def put(self, label, lba, payload):
        """Verify a small write before releasing the next one, including each commit block."""
        with self.payload.open("xb") as out:
            out.write(payload)
        self._write(lba, len(payload))
        actual = self.fetch(lba, len(payload))
        if actual != payload:
            raise ValueError(f"Readback failed for {label} at LBA {lba}")
        return actual

    def image(self, label, lba, source, size, *, expected=None, aggregate=None):
        with self.payload.open("xb") as out:
            digest = _digest(source, size, output=out)
        if expected is not None and digest != expected:
            raise ValueError(f"Source changed before programming {label} at LBA {lba}")
        self._write(lba, size)
        with self.read(lba, size) as stream:
            actual = _digest(stream, size, aggregate=aggregate)
        if actual != digest:
            raise ValueError(f"Readback failed for {label} at LBA {lba}")
        return actual


def _system(target, system, segments, update, progress):
    installed = hashlib.sha256()
    reused = 0
    with target.source(system) as source:
        for index, (offset, length, expected) in enumerate(segments, 1):
            lba = (target.layout.system_first + offset // BLOCK) * target.scale
            label = f"system {index}/{len(segments)} LBA {lba}"
            if progress:
                progress(f"{label}  checking")
            # Discard the trial aggregate on mismatch. Only the verified replacement counts.
            trial = installed.copy()
            with target.read(lba, length) as stream:
                current = _digest(stream, length, aggregate=trial)
            if current == expected:
                installed = trial
                reused += 1
                if progress:
                    progress(f"{label}  verified in place")
                continue
            if update:
                raise ValueError(f"Installed system differs at LBA {lba}")
            source.seek(offset)
            target.image("system", lba, source, length, expected=expected, aggregate=installed)
            if progress:
                progress(f"{label}  written and verified")
    if installed.hexdigest() != IMAGE_SHA256:
        raise ValueError("Installed system SHA-256 mismatch")
    return installed.hexdigest(), reused


def _install_data(target, data, runs):
    layout = target.layout
    start = layout.store_first * target.scale
    with target.source(data) as source:
        source.seek(runs[0][2])
        nxsb = source.read(BLOCK)
        validate_superblock(nxsb, layout.data_pages)
        target.put("Data invalidation", start, bytes(BLOCK))
        for first, count, offset in runs:
            # Block zero can be the whole first run or share it with other RAW pages.
            skip = BLOCK if first == 0 else 0
            source.seek(offset + skip)
            for pos in range(skip, count * BLOCK, BUFFER):
                size = min(BUFFER, count * BLOCK - pos)
                payload = source.read(size)
                if len(payload) != size:
                    raise ValueError("Truncated APFS RAW extent")
                lba = start + (first + pos // BLOCK) * target.scale
                if target.fetch(lba, size) != payload:
                    target.put("Data RAW", lba, payload)
        return target.put("Data NXSB", start, nxsb)


def deploy(session, layout: NvmeLayout, system: Path, esp: Path, data: Path | None,
           work: Path, *, update=False, verified_inputs=None, progress=None) -> dict:
    """首装需传入按本盘制成的 Data。更新忽略 data，按现有容器身份只写 EFI。

    work 为已有目录。成功返回系统、EFI 摘要，容器 UUID，系统段计数与会话读写字节数。
    校验失败抛出 ValueError，文件与传输异常原样上抛。中断后可按原模式重试。
    """
    if not isinstance(layout, NvmeLayout) or type(update) is not bool:
        raise ValueError("Expected an NVMe layout and a boolean update mode")
    system_size = layout.root_blocks * BLOCK
    esp_size = layout.efi_blocks * BLOCK
    inputs = dict(verified_inputs or {})
    required = [(system, system_size), (esp, esp_size)]
    if not update:
        if data is None:
            raise ValueError("A fresh APFS Data image is required for installation")
        required.append((data, None))
    for path, size in required:
        current = _revision(path, size)
        if inputs.setdefault(path, current) != current:
            raise ValueError(f"Verified input changed before deployment: {path.name}")
    with tempfile.TemporaryDirectory(prefix="nvme-", dir=work) as folder:
        # Bind the namespace before validating Data and indexing the full system.
        target = _Target(session, layout, Path(folder), inputs)
        if not update:
            runs = _data_runs(data, layout.data_pages, inputs[data][2])
        segments = _system_index(system, system_size)
        primary, backup = layout.gpt()
        tail = layout.sector_count - len(backup) // layout.sector_size
        target.check_inputs()
        store = layout.store_first * target.scale
        # Exercise the physical tail before any writes, including on a blank namespace.
        old_backup = target.fetch(tail, len(backup))
        if update:
            layout.validate_gpt(target.fetch(0, len(primary)), old_backup)
            nxsb = target.fetch(store, BLOCK)
            validate_superblock(nxsb, layout.data_pages)

        system_sha, reused = _system(target, system, segments, update, progress)
        if not update:
            if progress:
                progress(f"Initializing logs and APFS Data ({layout.data_bytes} bytes)")
            target.put("early log", EARLY_LOG * target.scale, bytes(BLOCK))
            target.put("boot log", layout.log_first * target.scale, bytes(BLOCK))
            nxsb = _install_data(target, data, runs)
        if progress:
            progress("Writing and checking EFI")
        with target.source(esp) as source:
            esp_sha = target.image("EFI", ALIGN * target.scale, source, esp_size)
        if update:
            main = target.fetch(0, len(primary))
        else:
            if progress:
                progress("Publishing backup and primary GPT")
            target.put("backup GPT", tail, backup)
            main = target.put("primary GPT", 0, primary)
        layout.validate_gpt(main, target.fetch(tail, len(backup)))
        if target.fetch(store, BLOCK) != nxsb:
            raise ValueError("APFS Data NXSB changed during NVMe deployment")
        target.check_inputs()
        return dict(system_sha256=system_sha, esp_sha256=esp_sha, container_uuid=str(UUID(bytes=nxsb[72:88])),
                    system_reused_segments=reused, system_written_segments=len(segments) - reused,
                    read_bytes=target.read_bytes, written_bytes=target.written_bytes)
