"""方案 B 的主机引导阶段。调用方负责首装授权和生成完整 FAT32 ESP。"""
from __future__ import annotations

import hashlib
from pathlib import Path
import tempfile

from nvme_install import _Target, _open_input, _revision
from recovery_usb import CHUNK, SYSTEM_INDEX
from storage_firehose import deployment_session
from ufs_layout import ALIGN, BLOCK, EFI_BLOCKS, ROOT_BLOCKS


def _esp_revision(esp):
    revision = _revision(esp, EFI_BLOCKS * BLOCK)
    with _open_input(esp, revision) as stream:
        boot = stream.read(512)
    if (boot[11:13] != b"\x00\x02" or boot[510:] != b"\x55\xaa"
            or boot[17:19] != bytes(2) or boot[22:24] != bytes(2)
            or int.from_bytes(boot[32:36], "little") * 512 != EFI_BLOCKS * BLOCK):
        raise ValueError("Expected a full FAT32 ESP with 512-byte sectors")
    return revision


def _inputs(esp, index):
    parts = (ROOT_BLOCKS * BLOCK + CHUNK - 1) // CHUNK
    revisions = {esp: _esp_revision(esp), index: _revision(index, parts * 32)}
    if hashlib.sha256(index.read_bytes()).hexdigest() != SYSTEM_INDEX:
        raise ValueError("Unexpected raw System SHA-256 table")
    return revisions


def _install(target, esp):
    layout = target.layout
    primary, backup = layout.gpt()
    tail = layout.sector_count - len(backup) // layout.sector_size
    transaction = (layout.store_first - 1) * target.scale
    layout.validate_gpt(primary, backup)

    def publish(label, lba, data):
        existing = target.fetch(lba, len(data))
        if existing == data:
            return existing
        return target.put(label, lba, data)

    publish("Recovery transaction", transaction, bytes(BLOCK))
    with target.source(esp) as stream:
        target.image("ESP", ALIGN * target.scale, stream, layout.efi_blocks * BLOCK)
    mirror = publish("backup GPT", tail, backup)
    main = publish("primary GPT", 0, primary)
    layout.validate_gpt(main, mirror)
    target.check_inputs()


def bootstrap(storage: str, esp: Path, index: Path, work: Path, location,
              loader: Path, *, dry_run: bool) -> None:
    """仅写事务页、ESP 和双 GPT。"""
    storage = storage.lower()
    if storage not in ("nvme", "ufs"):
        raise ValueError("Expected nvme or ufs")
    inputs = _inputs(esp, index)
    if dry_run:
        print(f"[EDL] {storage} dry run: probe, clear Recovery page, ESP, backup/primary GPT v3, reset")
        return
    # Only the original source-tree CLI needs to extract the host tool.
    import runpy

    root = Path(__file__).resolve().parents[2]
    with tempfile.TemporaryDirectory(prefix="cable-edl-", dir=work) as folder:
        scratch = Path(folder)
        tools = runpy.run_path(str(root / "scripts/40-deploy/install-ufs.py"))["tools"]
        edl, programmer = tools(root / "docker/vendor", scratch, loader=loader)
        with deployment_session(storage, edl, programmer, location, scratch) as session:
            layout = session.namespace.layout
            print(f"[EDL] {storage} {layout.sector_count} × {layout.sector_size} bytes", flush=True)
            _install(_Target(session, layout, scratch, inputs), esp)
