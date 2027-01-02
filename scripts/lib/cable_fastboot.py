"""USB Fastboot bootstrap and System handoff using Android platform-tools."""
from __future__ import annotations

import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import time

from nvme_layout import NvmeLayout
from recovery_content import CHUNK, SYSTEM_BYTES as SYSTEM_SIZE, SystemReader
from storage_geometry import ufs_layout_from_probe
from ufs_layout import BLOCK, EFI_BLOCKS

SERIAL = "Q8B-MACOS-01"
COUNT = (SYSTEM_SIZE + CHUNK - 1) // CHUNK
ESP_COUNT = EFI_BLOCKS * BLOCK // CHUNK
DIGEST_SIZE = hashlib.sha256().digest_size
TIMEOUT = 120


def _run(client, *args, timeout=TIMEOUT):
    try:
        result = subprocess.run([*client, *args], stdin=subprocess.DEVNULL,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                text=True, errors="replace", timeout=timeout)
    except subprocess.TimeoutExpired:
        raise TimeoutError(f"fastboot {args[0]} timed out") from None
    # Some platform-tools versions return zero for a failed getvar.
    if result.returncode or re.search(r"(?im)^\s*(?:FAILED\b|fastboot: error:)", result.stdout):
        raise RuntimeError(f"fastboot {args[0]} failed: {result.stdout.strip()}")
    return result.stdout


def _usb_target(client):
    # Linux may include a newline in the interface string before the path.
    devices = re.findall(r"(?im)^(\S+)[ \t]+fastboot\b(?:\s+(usb:\S+))?", _run(client, "-l", "devices", timeout=8))
    targets = [(serial, path) for serial, path in devices if not serial.startswith(("tcp:", "udp:"))]
    if len(targets) > 1:
        raise RuntimeError("Connect one Q8B USB Fastboot device")
    if not targets:
        return None
    serial, path = targets[0]
    if serial != SERIAL:
        raise RuntimeError("Unexpected USB Fastboot device")
    # A device path is local to one enumeration. USB 2 and USB 3 can use
    # different host paths. Match the staged session ID across the restart.
    return path or serial


def _get(client, key):
    response = _run(client, "getvar", key, timeout=10)
    values = re.findall(rf"(?m)^(?:\(bootloader\) )?{re.escape(key)}:[ \t]*(\S[^\n]*?)[ \t]*$", response)
    if len(values) != 1:
        raise RuntimeError(f"Missing or ambiguous Fastboot {key}")
    return values[0]


def _expect(client, key, value):
    if _get(client, key) != value:
        raise RuntimeError(f"Unexpected Fastboot {key}")


def _binary():
    binary = shutil.which(os.environ.get("FASTBOOT_BIN") or "fastboot")
    if not binary:
        raise ValueError("Install Android platform-tools or set FASTBOOT_BIN")
    return [binary]


def _connect(mode, timeout=TIMEOUT, *, fastboot: Path | str | None = None):
    client = _binary() if fastboot is None else [str(fastboot)]
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        path = _usb_target(client)
        if path:
            device = [*client, "-s", path]
            try:
                _expect(device, "product", "Q8B-SC8280XP")
                actual = _get(device, "Q8B-mode")
                if mode == actual:
                    if int(_get(device, "max-download-size"), 0) < CHUNK:
                        raise ValueError("Fastboot download buffer is smaller than 8 MiB")
                    return device
                if not (mode == "cable" and actual == "ram"):
                    raise RuntimeError(f"Expected {mode} Fastboot, found {actual}")
            except (TimeoutError, RuntimeError):
                # The departing EFI can still appear in `devices` after
                # acknowledging reboot. Only retry if that path went away.
                if _usb_target(client) == path:
                    raise
        time.sleep(0.5)
    raise TimeoutError(f"Waiting for Q8B {mode} Fastboot timed out")


def start_ram(application: Path, manifest: Path | None, *, location=None, dry_run=True):
    """Enter or attach to a RAM service. Never write a disk in this step."""
    if manifest:
        import ram_boot
        if not dry_run and _usb_target(_binary()):
            raise RuntimeError("A Fastboot session predates EDL, disconnect it first")
        ram_boot.launch(manifest, application, location=location, dry_run=dry_run)
    elif location is not None:
        raise ValueError("An EDL location requires a Q8B RAM boot manifest")
    elif dry_run:
        print("[plan] Attach to a running RadxaQ8BRamFastboot.efi over USB (no EDL launch)")
    elif sys.platform in ("darwin", "linux") and not _usb_target(_binary()):
        import qcom_macos_edl
        if any(pid == 0x9008 for pid, _, _ in qcom_macos_edl._usb_devices()):
            raise ValueError("当前为 EDL 9008。内存引导需要 --ram-manifest 和 Q8B 厂商无盘启动包。"
                             "已有 UEFI 启动介质时，可先运行 RadxaQ8BRamFastboot.efi。")
    if dry_run:
        return None
    print("[Fastboot] Waiting for RadxaQ8BRamFastboot.efi over USB…", flush=True)
    device = _connect("ram")
    _expect(device, "is-userspace", "no")
    print("[Fastboot] Q8B RAM service connected", flush=True)
    return device


def select_ram_disk(client, storage):
    """Read-only selection. Only the board computes the native GPT addresses."""
    if storage not in ("nvme", "ufs"):
        raise ValueError("Select nvme or ufs")
    _run(client, "oem", "select", storage)
    _expect(client, "Q8B-state", "selected")
    _expect(client, "Q8B-storage", storage)
    model = _get(client, "Q8B-model")
    sector = int(_get(client, "Q8B-sector"))
    count = int(_get(client, "Q8B-sectors"))
    fingerprint = _get(client, "Q8B-disk")
    if not re.fullmatch(r"[0-9a-f]{64}", fingerprint) or not int(fingerprint, 16):
        raise ValueError("Invalid disk fingerprint")
    if storage == "ufs":
        layout = ufs_layout_from_probe(mem_type="ufs", lun=0, block_size=sector, total_blocks=count)
    else:
        layout = NvmeLayout(sector, count)
    print(f"[Fastboot] {storage} {model}  {count} × {sector} B, Data {layout.data_bytes} B", flush=True)
    return bytes.fromhex(fingerprint)


def _flash(client, files):
    # One invocation can send several ordered raw transfers. Give each one
    # a stable filename until platform-tools has closed all descriptors.
    args = ["-S", str(CHUNK)]
    for name, file in files:
        args.extend(("flash", name, str(file)))
    _run(client, *args)


def _send_image(client, image, digests, prefix, work, identity, *, start=0):
    system = isinstance(image, SystemReader)
    size = image.size if system else os.fstat(image.fileno()).st_size
    count = len(digests) // DIGEST_SIZE
    retried = False
    while start < count:
        batch = []
        if not system:
            image.seek(start * CHUNK)
        for number in range(start, min(count, start + 8)):
            name = f"q8b-esp-{number:02d}" if prefix == "ESP" else f"q8b-{number:04d}"
            offset = number * DIGEST_SIZE
            digest = digests[offset:offset + DIGEST_SIZE]
            length = min(CHUNK, size - number * CHUNK)
            if system:
                data = image.read(number * CHUNK, length, digest=digest)
            else:
                data = image.read(length)
                if len(data) != length or hashlib.sha256(data).digest() != digest:
                    raise ValueError(f"{prefix} verification failed for {name}")
            payload = work / f"chunk-{len(batch)}.img"
            payload.write_bytes(data)
            batch.append((name, payload))
        try:
            _flash(client, batch)
            start += len(batch)
            retried = False
        except (RuntimeError, TimeoutError) as error:
            # USB speed renegotiation can change the path. Rebind before
            # reading the first uncommitted index, including after a lost ACK.
            previous = client
            client = _connect("ram" if prefix == "ESP" else "cable", fastboot=previous[0])
            key = "Q8B-disk" if prefix == "ESP" else "Q8B-session"
            _expect(client, key, identity)
            progress = int(_get(client, "Q8B-next"))
            if prefix == "ESP":
                _expect(client, "Q8B-state", "published" if progress == count else "receiving")
            if not start <= progress <= start + len(batch):
                raise RuntimeError(f"{prefix} transfer stopped at {start}: {error}") from error
            if progress == start:
                if retried or (client == previous and not isinstance(error, TimeoutError)):
                    raise
                retried = True
                continue
            retried = False
            start = progress
        if start % 64 == 0 or start == count:
            print(f"[Fastboot] {prefix} {start}/{count}", flush=True)
    return client


def publish_esp(client, storage, staged, work):
    fingerprint = select_ram_disk(client, storage)
    with staged.open("rb") as image:
        if os.fstat(image.fileno()).st_size != ESP_COUNT * CHUNK:
            raise ValueError("Invalid cable ESP size")
        hashes = b"".join(hashlib.sha256(image.read(CHUNK)).digest() for _ in range(ESP_COUNT))
        payload = work / "esp-chunk.img"
        payload.write_bytes(b"Q8BRAM01" + fingerprint + hashes)
        _flash(client, [("q8b-plan", payload)])
        _expect(client, "Q8B-state", "receiving")
        client = _send_image(client, image, hashes, "ESP", work, fingerprint.hex())
    _expect(client, "Q8B-state", "published")
    print("[Fastboot] ESP and both GPTs published. Restarting into the System writer.", flush=True)
    _run(client, "reboot")


def transfer(system: Path | SystemReader, index: Path, *, storage: str, session: str,
             fastboot: Path | None = None) -> None:
    """Write only to the System service started from this job's ESP."""
    if fastboot is not None and not fastboot.is_absolute():
        raise ValueError("Fastboot path must be absolute")
    image = system if isinstance(system, SystemReader) else SystemReader(system, size=SYSTEM_SIZE)
    digests = index.read_bytes()
    if image.size != SYSTEM_SIZE or len(digests) != COUNT * DIGEST_SIZE:
        raise ValueError("Invalid SHNGROOT image or index size")
    client = _connect("cable", fastboot=fastboot)
    _expect(client, "is-userspace", "yes")
    _expect(client, "Q8B-session", session)
    _expect(client, "Q8B-storage", storage)
    start = int(_get(client, "Q8B-next"))
    if not 0 <= start <= COUNT:
        raise ValueError("Invalid System writer progress")
    with tempfile.TemporaryDirectory(prefix="qcom-macos-fastboot-", dir=index.parent) as directory:
        client = _send_image(client, image, digests, "System", Path(directory), session, start=start)
    _expect(client, "Q8B-next", str(COUNT))
    _run(client, "reboot")
