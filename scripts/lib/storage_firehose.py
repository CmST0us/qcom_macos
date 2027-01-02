"""Q8B UFS LUN 0 and J3 NVMe Firehose sessions using the probed medium's native LBAs."""
from contextlib import contextmanager
from dataclasses import dataclass, field
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import tempfile

import qcom_macos_edl
from nvme_layout import NvmeLayout
from qcom_macos_edl import FirehoseError, FirehoseSession, _receipt, _unique
from storage_geometry import NativeGeometry, ufs_layout_from_probe


@dataclass(frozen=True)
class Namespace:
    layout: NativeGeometry
    serial: object = field(repr=False)

    @property
    def fingerprint(self) -> bytes:
        """Bind the local EDL plan to the exact probed medium without publishing its serial."""
        if self.serial is None:
            raise FirehoseError("Missing storage identity")
        layout = self.layout
        identity = ("Q8B EDL", layout.medium, layout.sector_size, layout.sector_count, self.serial)
        return hashlib.sha256(json.dumps(identity, separators=(",", ":")).encode("ascii")).digest()


def _namespace(payload):
    try:
        info = json.loads(payload, object_pairs_hook=_unique)["storage_info"]
        memory = info["mem_type"]
        if not isinstance(memory, str) or memory.upper() != "NVME":
            raise FirehoseError("Expected NVMe storage on J3")
        layout = NvmeLayout(info["block_size"], info["total_blocks"])
        serial = info.get("serial_num")
    except (KeyError, ValueError, TypeError, RecursionError):
        raise FirehoseError("Invalid Firehose NVMe geometry") from None
    # A programmer without a stable serial is useful for inspection only.
    numeric = type(serial) is int and 0 < serial < (1 << 64)
    textual = (isinstance(serial, str) and 0 < len(serial) <= 64 and serial.isascii() and
               serial.isprintable() and serial.strip(" 0") and serial.strip().lower() not in ("unknown", "none"))
    return Namespace(layout, serial if numeric or textual else None), layout.sector_size


def _nvme_receipt(output, lba, blocks, writing):
    return _receipt(output, lba, blocks, writing, memory="Nvme", storage=_namespace)


def _ufs_identity(payload):
    try:
        info = json.loads(payload, object_pairs_hook=_unique)["storage_info"]
        # The enclosing receipt requires a LUN 0 query and a LUN 0 transfer.
        layout = ufs_layout_from_probe(mem_type=info["mem_type"], lun=info.get("lun", 0),
                                       block_size=info["block_size"], total_blocks=info["total_blocks"])
        serial = info["serial_num"]
    except (KeyError, TypeError, ValueError, RecursionError):
        raise FirehoseError("Invalid UFS LUN 0 geometry") from None
    if type(serial) is not int or not 0 < serial < 1 << 63:
        raise FirehoseError("Missing UFS identity")
    return Namespace(layout, serial), layout.sector_size


def _ufs_receipt(output, lba, blocks, writing):
    return _receipt(output, lba, blocks, writing, memory="UFS", storage=_ufs_identity)


class ProbedFirehose(FirehoseSession):
    """Each transport selects its own device arguments and storage receipt parser."""

    def __enter__(self):
        session = super().__enter__()
        # The one-sector probe uses the base timeout and supplies the real sector size.
        self._sector_size = 0
        self._reset_sent = False
        return session

    def _check_device(self, *, reenumerated=False):
        # After a successful reset the board intentionally leaves EDL before unlock.
        if not self._reset_sent:
            super()._check_device(reenumerated=reenumerated)

    def reset(self):
        self._require_session()
        self._check_device()
        args = [self._edl, "--loader", self._loader, *self._memory_args,
                "--vid", "05c6", "--pid", "9008", "reset"]
        self._failed = True  # Reset ends the session, including when its outcome is uncertain.
        output = qcom_macos_edl._run(args, 60, pass_fds=(self._lock,))
        if re.search(rb"\[ERROR\]|DEVPRG LOG: ERROR|\bNA(?:C)?K(?:ed)?\b", output, re.I):
            raise FirehoseError("EDL reset failed after verified installation")
        self._reset_sent = True

    @property
    def namespace(self):
        self._require_session()
        if self._serial is None:
            raise FirehoseError("Probe storage before selecting a layout")
        return self._serial

    def _check_range(self, lba, blocks):
        # edl-ng 1.6.0 EdlManager.ValidateLbaRange limits both ends of
        # the request to uint32. Reject a truncated backup GPT up front.
        if type(lba) is not int or type(blocks) is not int or lba < 0 or blocks < 1:
            raise ValueError("Invalid storage LBA range")
        if self._serial is None:
            if lba or blocks != 1:
                raise FirehoseError("The first operation must probe sector zero")
            return
        if lba + blocks > min(1 << 32, self.namespace.layout.sector_count):
            raise ValueError("Transfer outside storage or edl-ng LBA range")

    def _transfer(self, lba, blocks, path, *, source_fd=None):
        if source_fd is not None:
            # FirehoseSession.write has pinned this descriptor. Compare it directly
            # with the file selected before the potentially slow identity probe.
            before = self._source_before_probe
            opened = os.fstat(source_fd)
            if (not os.path.samestat(before, opened) or before.st_size != opened.st_size
                    or before.st_mtime_ns != opened.st_mtime_ns or before.st_ctime_ns != opened.st_ctime_ns):
                raise FirehoseError("Source changed during storage identity probe")
        disk = super()._transfer(lba, blocks, path, source_fd=source_fd)
        self._sector_size = disk.layout.sector_size
        return disk

    def probe(self, directory: Path):
        """Read sector zero, verify size and bind geometry without logging the serial."""
        with tempfile.TemporaryDirectory(dir=directory) as scratch:
            self.read(0, 1, Path(scratch) / "sector")
        return self.namespace

    def write(self, lba, source):
        disk = self.namespace
        if self._location is None or disk.serial is None:
            raise FirehoseError("Writing requires an identified USB port and storage identity")
        if disk.layout.sector_count > 1 << 32:
            raise FirehoseError("This namespace exceeds the edl-ng 1.6.0 addressing limit")
        # Every edl-ng invocation opens the USB connection again. Re-read
        # identity before sending a program command, then check its receipt.
        before = source.lstat()
        if self.probe(source.parent) != disk:
            raise FirehoseError("Storage identity changed before Firehose write")
        self._source_before_probe = before
        try:
            super().write(lba, source)
        finally:
            del self._source_before_probe


class NvmeFirehose(ProbedFirehose):
    """Use the same cross-process USB lock as UFS. The target is always NVMe slot 0."""

    _memory_args = ("--memory", "Nvme", "--slot", "0")
    _parse_receipt = staticmethod(_nvme_receipt)


class UfsFirehose(ProbedFirehose):
    """Bind native transfers to the exact capacity reported for UFS LUN 0."""

    _memory_args = ("--memory", "UFS")
    _parse_receipt = staticmethod(_ufs_receipt)


@contextmanager
def deployment_session(storage, edl, loader, location, work):
    """Hold the USB lock from the read-only probe through the final successful reset."""
    if storage not in ("ufs", "nvme"):
        raise ValueError("Expected nvme or ufs")
    if location is None:
        location, _ = qcom_macos_edl._device(None)
    if sys.platform == "darwin" and isinstance(location, str):
        location = int(location, 0)
    transport = NvmeFirehose if storage == "nvme" else UfsFirehose
    with transport(edl, loader, location=location) as session:
        disk = session.probe(work)
        if disk.serial is None or disk.layout.sector_count > 1 << 32:
            raise FirehoseError("Missing storage identity or unreachable backup GPT")
        yield session
        session.reset()
