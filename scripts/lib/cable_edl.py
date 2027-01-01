"""方案 B 的主机引导阶段。调用方负责首装授权和生成完整 FAT32 ESP。"""
from __future__ import annotations

import hashlib
import json
from pathlib import Path
import re
import runpy
import sys
import tempfile

from nvme_edl import Namespace, NvmeFirehose
from nvme_install import _Target, _revision
from q8b_edl import FirehoseError, _device, _receipt, _run, _unique
from recovery_usb import CHUNK, SYSTEM_INDEX
from storage_geometry import ufs_layout_from_probe
from ufs_layout import ALIGN, BLOCK, FULL


ROOT = Path(__file__).resolve().parents[2]


def _ufs_identity(payload):
    try:
        info = json.loads(payload, object_pairs_hook=_unique)["storage_info"]
        layout = ufs_layout_from_probe(mem_type=info["mem_type"], lun=0,
                                       block_size=info["block_size"], total_blocks=info["total_blocks"])
        serial = info["serial_num"]
    except (KeyError, TypeError, ValueError, RecursionError):
        raise FirehoseError("Invalid UFS LUN 0 geometry") from None
    if type(serial) is not int or not 0 < serial < 1 << 63:
        raise FirehoseError("Missing UFS identity")
    return Namespace(layout, serial), BLOCK


def _ufs_receipt(output, lba, blocks, writing):
    return _receipt(output, lba, blocks, writing, storage=_ufs_identity)


class _CableFirehose(NvmeFirehose):
    # The normal session exit expects the EDL device to remain connected.
    # A successful reset deliberately detaches it while we still hold the lock.
    reset_sent = False

    def _check_device(self, *, reenumerated=False):
        if not self.reset_sent:
            super()._check_device(reenumerated=reenumerated)


class _UfsFirehose(_CableFirehose):
    """复用逐次写前探测和原生 LBA 限制，使用动态 UFS LUN 0 回执。"""

    def _transfer(self, lba, blocks, path, *, source_fd=None):
        args = [self._edl, "--loader", self._loader, "--memory", "UFS"]
        return self._exchange(args, lba, blocks, path, source_fd, _ufs_receipt)


def _inputs(esp, index):
    parts = (FULL.root_blocks * BLOCK + CHUNK - 1) // CHUNK
    revisions = {esp: _revision(esp, FULL.efi_blocks * BLOCK), index: _revision(index, parts * 32)}
    if hashlib.sha256(index.read_bytes()).hexdigest() != SYSTEM_INDEX:
        raise ValueError("Unexpected raw System SHA-256 table")
    with esp.open("rb") as stream:
        boot = stream.read(512)
    if (boot[11:13] != b"\x00\x02" or boot[510:] != b"\x55\xaa"
            or boot[17:19] != bytes(2) or boot[22:24] != bytes(2)
            or int.from_bytes(boot[32:36], "little") * 512 != FULL.efi_blocks * BLOCK):
        raise ValueError("Expected a full FAT32 ESP with 512-byte sectors")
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


def _reset(session, memory):
    session._require_session()
    session._check_device()
    args = [session._edl, "--loader", session._loader, "--memory", memory,
            "--vid", "05c6", "--pid", "9008"]
    if memory == "Nvme":
        args.extend(["--slot", "0"])
    output = _run([*args, "reset"], 60, pass_fds=(session._lock,))
    session.reset_sent = True
    if re.search(rb"\[ERROR\]|DEVPRG LOG: ERROR|\bNA(?:C)?K(?:ed)?\b", output, re.I):
        raise FirehoseError("EDL reset failed after verified installation")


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
    if location is None:
        location, _ = _device(None)
    if sys.platform == "darwin" and isinstance(location, str):
        location = int(location, 0)
    transport = _CableFirehose if storage == "nvme" else _UfsFirehose
    with tempfile.TemporaryDirectory(prefix="cable-edl-", dir=work) as folder:
        scratch = Path(folder)
        tools = runpy.run_path(str(ROOT / "scripts/40-deploy/install-ufs.py"))["tools"]
        edl, programmer = tools(ROOT / "docker/vendor", scratch, loader=loader)
        with transport(edl, programmer, location=location) as session:
            namespace = session.probe(scratch)
            layout = namespace.layout
            if namespace.serial is None or layout.sector_count > 1 << 32:
                raise FirehoseError("Missing storage identity or unreachable backup GPT")
            print(f"[EDL] {storage} {layout.sector_count} × {layout.sector_size} bytes", flush=True)
            _install(_Target(session, layout, scratch, inputs), esp)
            _reset(session, "Nvme" if storage == "nvme" else "UFS")
