"""Reassemble Q8B APFS Data locally and extract only graphics diagnostics."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "third_party/UniXNU/drivers/DarwinBoot/Test"))
from packed_ramdisk import PAGE, regions, seed_identity  # noqa: E402

UI_PROCESSES = ("WindowServer", "loginwindow", "Language Chooser", "Setup Assistant",
                "Finder", "Dock", "SystemUIServer", "QcomMacosRender")
UI_EVENTS = re.compile(
    r"Q8B|XnuCpuMetal|q8b\.renderd|Metal device|compositor|renderer|GPU reset|"
    r"HID service|IOHID|Bluetooth Setup|keyboard (?!focus)|mouse|pointer device|"
    r"input device|setup assistant|SetupAssistant|Language Chooser|prelogin|"
    r"session start|session login|login complete|MiniBuddy|waiting for|"
    r"foreground connection|process creation:.*\((?:Dock|Finder|Setup Assistant)\)",
    re.I,
)

# Read the committed pages of the current APFS overlay from the Ubuntu side.
# The device-side script is fed constants and the expected SHA-256, never paths.
STREAM = """
import hashlib, sys, zlib
start, blocks = map(int, sys.argv[1:3])
source = open('/dev/sda3', 'rb', buffering=0)
source.seek(start * 4096)
header = source.read(blocks * 4096)
if len(header) != blocks * 4096 or hashlib.sha256(header).hexdigest() != sys.argv[3]:
    sys.exit("Overlay changed before read")
stream = zlib.compressobj(1)
bitmap = header[4096:]
for i in range(0, len(bitmap), 32):
    bits = bitmap[i:i+32]
    if not any(bits):
        continue
    source.seek((start + blocks + 8 * i) * 4096)
    data = source.read(len(bits) * 8 * 4096)
    if len(data) != len(bits) * 8 * 4096:
        sys.exit("Incomplete Data read")
    pages = []
    for byte, mask in enumerate(bits):
        if mask == 255:
            pages.append(data[byte*32768:(byte+1)*32768])
        elif mask:
            for bit in range(8):
                if mask & (1 << bit):
                    off = (byte * 8 + bit) * 4096
                    pages.append(data[off:off+4096])
    sys.stdout.buffer.write(stream.compress(b''.join(pages)))
sys.stdout.buffer.write(stream.flush())
"""


def pages(stream):
    decoder = zlib.decompressobj()
    carry = b""
    for chunk in iter(lambda: stream.read(65536), b""):
        data = carry + decoder.decompress(chunk)
        end = len(data) // PAGE * PAGE
        for start in range(0, end, PAGE):
            yield data[start:start+PAGE]
        carry = data[end:]
    if carry or not decoder.eof or decoder.unused_data or decoder.flush():
        raise ValueError("Invalid overlay stream")


def restore(image, seed, identity, header, adb, start):
    size, extents = regions(seed.read_bytes())
    if size != (len(header) - PAGE) * 8 * PAGE or seed_identity(size, extents) != identity:
        raise ValueError("The immutable seed does not match this board")
    command = shlex.join(["python3", "-c", STREAM, str(start), str(len(header) // PAGE),
                          hashlib.sha256(header).hexdigest()])
    with image.open("xb") as output, subprocess.Popen(adb + ["exec-out", command], stdout=subprocess.PIPE) as child:
        try:
            output.truncate(size)
            for offset, data in extents:
                output.seek(offset)
                output.write(data)
            received = pages(child.stdout)
            for byte, mask in enumerate(header[PAGE:]):
                if not mask:
                    continue
                for bit in range(8):
                    if mask & (1 << bit):
                        chunk = next(received, None)
                        if chunk is None:
                            raise ValueError("Missing committed APFS page")
                        output.seek((byte * 8 + bit) * PAGE)
                        output.write(chunk)
            if next(received, None) is not None or child.wait(timeout=10):
                raise ValueError("Unexpected APFS stream length")
        finally:
            if child.poll() is None:
                child.terminate()


@contextmanager
def volume(image):
    mount = image.parent / "data-ro"
    subprocess.run(["hdiutil", "attach", "-readonly", "-owners", "on", "-nobrowse", "-noautoopen", "-noverify",
                    "-noautofsck", "-mountpoint", mount, image], check=True, stdout=subprocess.DEVNULL)
    try:
        yield mount
    finally:
        subprocess.run(["hdiutil", "detach", mount], check=True, stdout=subprocess.DEVNULL)


def crashes(root):
    reports = root / "Library/Logs/DiagnosticReports"
    for f in sorted(reports.glob("*.ips")):
        if not f.name.startswith(tuple(name + "-" for name in UI_PROCESSES)):
            continue
        try:
            item = json.loads(f.read_text().split("\n", 1)[1])
            thread = item["threads"][item["faultingThread"]]
            images = item["usedImages"]
            stack = []
            for frame in thread["frames"][:12]:
                image = images[frame["imageIndex"]].get("name", "?")
                symbol = frame.get("symbol", hex(frame.get("imageOffset", 0)))
                stack.append(f"{image}.{symbol}")
            yield dict(process=item.get("procName"), pid=item.get("pid"),
                       boot=item.get("bootSessionUUID"), uptime=item.get("uptime"),
                       exception=item["exception"]["type"], stack=stack)
        except (IndexError, KeyError, ValueError, TypeError) as exc:
            print("Partial report", f.name, exc)


def diagnose(out, header, trial, adb, start, check_header):
    if sys.platform != "darwin":
        raise SystemExit("APFS and the unified log reader require macOS")
    if (out / "store.bin").read_bytes() != header:
        raise SystemExit("Board Data has advanced since this capture")
    seed = Path(os.environ.get("QCOM_MACOS_DATA_RAMDISK") or ROOT / "dl/q8b-data-seed/data.dbr")
    directory = ROOT / "build/cpu-metal"
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=directory) as work:
        image = Path(work) / "data.img"
        restore(image, seed, trial["seed_identity"], header, adb, start)
        if check_header() != header:
            raise SystemExit("Board Data changed during the capture")
        with volume(image) as root:
            reports = list(crashes(root))
            selected = ", ".join(json.dumps(name) for name in UI_PROCESSES)
            predicate = (f'process IN {{{selected}}} OR '
                         '(process == "launchd" AND eventMessage CONTAINS "q8b.renderd")')
            logs = subprocess.check_output([
                "/usr/bin/log", "show", "--directory", root / "private/var/db/diagnostics",
                "--style", "ndjson", "--info", "--predicate", predicate], timeout=120)
        events = []
        for line in logs.splitlines():
            event = json.loads(line)
            message = event.get("eventMessage", "")
            if not UI_EVENTS.search(message):
                continue
            events.append(dict(boot=event.get("bootUUID"), time=event.get("timestamp"),
                               process=Path(event.get("processImagePath") or "").name,
                               pid=event.get("processID"), message=message[:800]))
        result = out / "graphics-diagnostics.json"
        result.write_text(json.dumps(dict(tag=trial["tag"], reports=reports, events=events),
                                     indent=2, ensure_ascii=False) + "\n")
        print("Cumulative graphics reports grouped by boot UUID:", len(reports), "log events:", len(events))
        print(result)
