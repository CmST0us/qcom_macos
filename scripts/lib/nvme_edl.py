"""Single-board Q8B J3 transport. Commands and offsets use native namespace LBAs."""
from dataclasses import dataclass, field
import json
import os
from pathlib import Path
import tempfile

from nvme_layout import NvmeLayout
from q8b_edl import Firehose, FirehoseError, _receipt, _unique


@dataclass(frozen=True)
class Namespace:
    layout: NvmeLayout
    serial: object = field(repr=False)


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


class NvmeFirehose(Firehose):
    """Use the same cross-process USB lock as UFS. The target is always NVMe slot 0."""

    @property
    def namespace(self):
        self._require_session()
        if self._serial is None:
            raise FirehoseError("Probe J3 before selecting a layout")
        return self._serial

    def _check_range(self, lba, blocks):
        # edl-ng 1.6.0 EdlManager.ValidateLbaRange limits both ends of
        # the request to uint32. Reject a truncated backup GPT up front.
        if type(lba) is not int or type(blocks) is not int or lba < 0 or blocks < 1:
            raise ValueError("Invalid NVMe LBA range")
        if self._serial is None:
            if lba or blocks != 1:
                raise FirehoseError("The first operation must probe NVMe sector zero")
            return
        if lba + blocks > min(1 << 32, self.namespace.layout.sector_count):
            raise ValueError("NVMe transfer outside namespace or edl-ng LBA range")

    def _transfer(self, lba, blocks, path, *, source_fd=None):
        if source_fd is not None:
            # Firehose.write has pinned this descriptor. Compare it directly
            # with the file selected before the potentially slow identity probe.
            before = self._source_before_probe
            opened = os.fstat(source_fd)
            if (not os.path.samestat(before, opened) or before.st_size != opened.st_size
                    or before.st_mtime_ns != opened.st_mtime_ns or before.st_ctime_ns != opened.st_ctime_ns):
                raise FirehoseError("Source changed during NVMe identity probe")
        args = [self._edl, "--loader", self._loader, "--memory", "Nvme", "--slot", "0"]
        disk = self._exchange(args, lba, blocks, path, source_fd, _nvme_receipt)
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
            raise FirehoseError("NVMe writing requires an identified USB port and storage identity")
        if disk.layout.sector_count > 1 << 32:
            raise FirehoseError("This namespace exceeds the edl-ng 1.6.0 addressing limit")
        # Every edl-ng invocation opens the USB connection again. Re-read
        # identity before sending a program command, then check its receipt.
        before = source.lstat()
        if self.probe(source.parent) != disk:
            raise FirehoseError("NVMe namespace changed before Firehose write")
        self._source_before_probe = before
        try:
            super().write(lba, source)
        finally:
            del self._source_before_probe
