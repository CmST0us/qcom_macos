"""QcomMacos USB ownership, edl-ng exchanges and the archived UFS installer transport."""
import fcntl
import json
import os
from pathlib import Path
import plistlib
import re
import stat
import subprocess
import sys
import tempfile
import threading
from xml.parsers.expat import ExpatError


_SYSFS = Path(os.sep, "sys", "bus", "usb", "devices")
# All copies of the installer must contend on the same inode, even with different TMPDIRs.
_LOCK = Path(os.sep, "tmp", "q8b-edl.lock")
_PORT = re.compile(r"[1-9][0-9]*-[1-9][0-9]*(?:\.[1-9][0-9]*)*")


class FirehoseError(RuntimeError):
    """A transport failure. Never include device identifiers or raw tool output."""


def _check_nvme_open(output):
    # edl-ng can report an unavailable namespace before exiting, or continue
    # with a guessed sector size. Surface the device error in either case.
    if b"Failed to open the NVME Device slot 0 partition 0 error 50331650" in output:
        raise FirehoseError(
            "EDL connected, but Firehose could not open NVMe (50331650). "
            "Check that the SSD is directly attached to J3 near microSD. "
            "For an ASM1182 adapter use UEFI Recovery."
        )


def _run(args, timeout, *, pass_fds=()):
    try:
        result = subprocess.run(args, stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                stderr=subprocess.STDOUT, pass_fds=pass_fds, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise FirehoseError("QcomMacos host command timed out") from None
    except OSError:
        raise FirehoseError("Cannot start QcomMacos host command") from None
    if "Nvme" in args:
        _check_nvme_open(result.stdout)
    if result.returncode:
        raise FirehoseError(f"QcomMacos host command failed (exit {result.returncode})")
    return result.stdout


def _usb_devices():
    if sys.platform == "darwin":
        ioreg = Path(os.sep, "usr", "sbin", "ioreg")
        raw = _run([ioreg, "-a", "-r", "-c", "IOUSBHostDevice", "-d", "1"], 8)
        for dev in plistlib.loads(raw):
            if dev.get("idVendor") == 0x05C6 and dev["idProduct"] in (0x9008, 0x900E):
                yield dev["idProduct"], dev["locationID"], dev["IORegistryEntryID"]
    elif sys.platform == "linux":
        for port in _SYSFS.iterdir():
            if _PORT.fullmatch(port.name) and (port / "idVendor").read_text().strip().lower() == "05c6":
                product = int((port / "idProduct").read_text(), 16)
                if product in (0x9008, 0x900E):
                    yield product, port.name, int((port / "devnum").read_text())
    else:
        raise FirehoseError("EDL requires macOS or Linux")


def _device(location):
    # libusb selects by VID/PID only. A requested port cannot disambiguate two boards.
    try:
        devices = list(_usb_devices())
    except (OSError, ValueError, TypeError, KeyError, AttributeError, ExpatError, plistlib.InvalidFileException):
        raise FirehoseError("Cannot verify USB inventory") from None
    if len(devices) != 1 or devices[0][0] != 0x9008:
        raise FirehoseError("Expected exactly one 05c6:9008 device and no 05c6:900e")
    _, port, instance = devices[0]
    if (sys.platform == "darwin" and (type(port) is not int or not 0 < port <= 0xffffffff)
            or type(instance) is not int or instance <= 0):
        raise FirehoseError("Missing USB port or connection identity")
    if location is not None and (type(location) is not type(port) or location != port):
        raise FirehoseError("Unexpected USB port")
    return port, instance


def _unique(pairs):
    result = dict(pairs)
    if len(result) != len(pairs):
        raise ValueError("Duplicate JSON key")
    return result


_DEBUG = re.compile(r"(?:[0-9]{2}:[0-9]{2}:[0-9]{2}\.[0-9]{3} )?\[DEBUG\] (.*)")
_STORAGE = "DEVPRG LOG: INFO: "
_CONFIG_ACK = "Configure command ACKed."
_READ_ACK = "Final ACK received for Read operation."
_WRITE_ACK = "Program operation successful (final ACK received)."
_READ_RAW = "Read command ACKed, raw mode enabled."
_WRITE_RAW = "Program command ACKed, raw mode enabled."
_REENUMERATED = "Connecting to re-enumerated device in Firehose mode..."


def _receipt(output, lba, blocks, writing, *, memory, storage):
    # edl-ng may exit successfully after a missing read ACK or a geometry fallback.
    # Accept only the library's own ordered debug records, never a DEVPRG echo.
    events = []
    serial = None
    sector_size = None
    reenumerated = False
    try:
        lines = output.decode("utf-8").splitlines()
    except UnicodeDecodeError:
        raise FirehoseError("Invalid edl-ng debug output") from None
    for line in lines:
        if ("[ERROR]" in line or "DEVPRG LOG: ERROR" in line
                or re.search(r"\b(?:NAK|NACK)(?:ed)?\b", line, re.I)
                or "using default sector size" in line or "Using defaults." in line
                or "Failed to get the block size" in line):
            raise FirehoseError("edl-ng reported an error, NAK or storage fallback")
        match = _DEBUG.fullmatch(line)
        if not match:
            continue
        message = match[1]
        if message == _REENUMERATED:
            if events or reenumerated:
                raise FirehoseError("Unexpected USB re-enumeration")
            reenumerated = True
        elif message == _CONFIG_ACK:
            events.append("configured")
        elif message.startswith("Getting Storage Info for LUN "):
            if message.lower() != f"getting storage info for lun 0 (storagetype: {memory.lower()}, slot: 0)":
                raise FirehoseError("Unexpected storage target")
            events.append("query")
        elif message.startswith(_STORAGE) and '"storage_info"' in message:
            serial, sector_size = storage(message[len(_STORAGE):])
            events.append("geometry")
        elif message.startswith(("ReadToStream:", "PROGRAM (from stream):")):
            if not sector_size:
                raise FirehoseError("Transfer started before reading storage geometry")
            if writing:
                expected = (f"PROGRAM (from stream): LUN0, Slot: 0, StartSector: {lba}, "
                            f"numSectorsForXml: {blocks}, TotalBytesToStream: {blocks * sector_size}, "
                            f"SectorSize: {sector_size}, File: ")
                valid = message.startswith(expected)
            else:
                valid = message == (f"ReadToStream: LUN0, Slot: 0, FirstSector: {lba}, "
                                    f"LastSector: {lba + blocks - 1}, SectorSize: {sector_size}")
            if not valid:
                raise FirehoseError("Firehose transfer range mismatch")
            events.append("range")
        elif message in (_READ_RAW, _WRITE_RAW, _READ_ACK, _WRITE_ACK):
            events.append(message)
    raw, final = (_WRITE_RAW, _WRITE_ACK) if writing else (_READ_RAW, _READ_ACK)
    if events[:4] != ["configured", "query", "geometry", "range"]:
        raise FirehoseError("Missing or unexpected Firehose configuration, geometry or range")
    if events[4:] != [raw, final]:
        raise FirehoseError("Missing or unexpected Firehose ACK sequence")
    return serial, reenumerated


class FirehoseSession:
    """One exclusive USB connection. The selected transport supplies native bounds and receipts."""

    def __init__(self, edl: Path, loader: Path, *, location=None):
        self._edl = edl.absolute()
        self._loader = loader.absolute()
        self._location = location
        self._lock = None

    def __enter__(self):
        if self._lock is not None:
            raise FirehoseError("Firehose context already open")
        fd = os.open(_LOCK, os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW | os.O_NONBLOCK, 0o600)
        try:
            if not stat.S_ISREG(os.fstat(fd).st_mode):
                raise FirehoseError("Invalid QcomMacos host lock")
            try:
                fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                raise FirehoseError("Another Q8B transfer is active") from None
            self._port, self._instance = _device(self._location)
        except BaseException:
            os.close(fd)
            raise
        self._lock = fd
        self._owner = (os.getpid(), threading.get_ident())
        self._serial = None
        self._failed = False
        return self

    def __exit__(self, exc_type, exc, tb):
        try:
            self._check_device()
        except FirehoseError:
            if exc_type is None:
                raise
        finally:
            self._serial = None
            os.close(self._lock)
            self._lock = None

    def _check_device(self, *, reenumerated=False):
        try:
            same_lock = os.path.samestat(os.fstat(self._lock), _LOCK.lstat())
        except OSError:
            same_lock = False
        if not same_lock:
            raise FirehoseError("QcomMacos host lock changed during EDL session")
        _, instance = _device(self._port)
        # Only the first read can start in Sahara and return with a new USB address.
        if reenumerated and self._serial is None:
            self._instance = instance
        elif reenumerated or instance != self._instance:
            raise FirehoseError("USB connection changed during EDL session")

    def _require_session(self):
        if self._lock is None or self._owner != (os.getpid(), threading.get_ident()) or self._failed:
            raise FirehoseError("A valid exclusive Firehose context is required")

    def _transfer(self, lba, blocks, path, *, source_fd=None):
        args = [self._edl, "--loader", self._loader, *self._memory_args]
        self._failed = True
        self._check_device()
        writing = source_fd is not None
        if writing and os.fstat(source_fd).st_size != blocks * self._sector_size:
            raise FirehoseError("Source length changed before Firehose write")
        command = ["write-sector", str(lba)] if writing else ["read-sector", str(lba), str(blocks)]
        # Inherit the lock so an orphaned transfer still excludes another installer.
        fds = (self._lock, source_fd) if writing else (self._lock,)
        output = _run([*args, "--vid", "05c6", "--pid", "9008", "--loglevel", "Debug",
                       *command, path.absolute(), "--lun", "0"],
                      120 + blocks * self._sector_size // (1 << 20), pass_fds=fds)
        serial, reenumerated = self._parse_receipt(output, lba, blocks, writing)
        self._check_device(reenumerated=reenumerated)
        if self._serial is not None and serial != self._serial:
            raise FirehoseError("Storage identity changed during EDL session")
        return serial

    def read(self, lba: int, blocks: int, dest: Path):
        self._require_session()
        self._check_range(lba, blocks)
        if os.path.lexists(dest):
            raise FileExistsError("Read destination must be unused")
        # Keep partial bytes private. link() also refuses a racing file or dangling symlink.
        with tempfile.TemporaryDirectory(dir=dest.parent) as work:
            part = Path(work) / "read.bin"
            serial = self._transfer(lba, blocks, part)
            try:
                info = part.lstat()
            except FileNotFoundError:
                raise FirehoseError("Missing Firehose readback file") from None
            if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_size != blocks * self._sector_size:
                raise FirehoseError("Invalid Firehose readback file or length")
            part.chmod(0o600)
            os.link(part, dest, follow_symlinks=False)
        self._serial = serial
        self._failed = False

    def write(self, lba: int, source: Path):
        self._require_session()
        if self._serial is None:
            raise FirehoseError("Verify LUN 0 with a successful read before writing")
        before = source.lstat()
        if not stat.S_ISREG(before.st_mode) or before.st_size % self._sector_size:
            raise ValueError(f"Expected a regular {self._sector_size}-byte aligned source")
        blocks = before.st_size // self._sector_size
        self._check_range(lba, blocks)
        # Give the child the validated inode, even if another publisher replaces the path.
        fd = os.open(source, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        try:
            opened = os.fstat(fd)
            if not os.path.samestat(before, opened) or opened.st_size != before.st_size:
                raise FirehoseError("Source changed before Firehose write")
            self._transfer(lba, blocks, Path(os.sep, "dev", "fd", str(fd)), source_fd=fd)
        finally:
            os.close(fd)
        after = source.lstat()
        if (not os.path.samestat(before, after) or before.st_size != after.st_size
                or before.st_ctime_ns != after.st_ctime_ns or before.st_mtime_ns != after.st_mtime_ns):
            raise FirehoseError("Source changed during Firehose write")
        self._failed = False


class Firehose(FirehoseSession):
    """Compatibility entry point for install-ufs.py and its fixed-layout XML archive."""

    _sector_size = 4096
    _memory_args = ("--memory", "UFS")

    @staticmethod
    def _check_range(lba, blocks):
        from legacy_ufs import FULL

        if (type(lba) is not int or type(blocks) is not int or lba < 0 or blocks <= 0
                or lba + blocks > FULL.total):
            raise ValueError("Invalid UFS LUN 0 sector range")

    @classmethod
    def _storage(cls, payload):
        from legacy_ufs import FULL

        try:
            info = json.loads(payload, object_pairs_hook=_unique)["storage_info"]
            size, count = info["block_size"], info["total_blocks"]
            serial = info["serial_num"]
            memory = info["mem_type"]
            lun = info.get("lun", 0)
        except (ValueError, TypeError, KeyError, RecursionError):
            raise FirehoseError("Invalid Firehose storage_info") from None
        if (type(size) is not int or size != cls._sector_size or type(count) is not int or count != FULL.total
                or type(lun) is not int or lun != 0 or not isinstance(memory, str) or memory.upper() != "UFS"):
            raise FirehoseError("UFS LUN 0 geometry differs from the archived installation layout")
        if type(serial) is not int or not 0 < serial < (1 << 63):
            raise FirehoseError("Missing UFS identity")
        return serial, size

    @classmethod
    def _parse_receipt(cls, output, lba, blocks, writing):
        return _receipt(output, lba, blocks, writing, memory="UFS", storage=cls._storage)
