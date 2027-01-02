#!/usr/bin/env python3
"""Back up, arm or inspect a single M3b trial on the Q8B development layout."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import gzip
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import runpy
import shlex
import struct
import subprocess
import sys
import tempfile
from threading import Event
import time
import zlib

TOP = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOP / "scripts/lib"))
import power  # noqa: E402
from trial_lock import BACKUPS, TRIAL, trial_lock  # noqa: E402
from activation_diagnostics import handoff_arguments, uses_trial_clock  # noqa: E402
from display_log_decoder import (EXPORT_BLOCKS, FRAME_BLOCKS, FRAME_BYTES, LOG_BLOCKS,
                         check_export, large_trial_args_match)  # noqa: E402
from ram_trial_binding import configured_seed, snapshot_mode  # noqa: E402
from persistent_signin_check import persistent_login  # noqa: E402
from ram_snapshot_device import EXTENTS, snapshot_after, snapshot_before  # noqa: E402
from adreno_gpu_log import capture_gpu_stop  # noqa: E402
from dpu_scanout_log import capture_dpu_stop  # noqa: E402

START = TOP / "build/firmware/QcomMacosStart.efi"
INITIAL = BACKUPS / "initial"
BENCH_SERIAL = "0123456789ABCDEF"
ADB = ["adb", "-s", os.environ.get("RADXA_Q8B_ADB_SERIAL") or BENCH_SERIAL]
BLOCK = 4096
USER_FIRST, USER_LIMIT = 23658752, 31246080
EXPORT_FIRST = USER_LIMIT - LOG_BLOCKS - EXPORT_BLOCKS
PAGES = 10 * 1024**3 // BLOCK
BITMAP = (PAGES + BLOCK * 8 - 1) // (BLOCK * 8)
STORE_BLOCKS = 1 + BITMAP + PAGES
STORE_LIMIT = USER_LIMIT - 1024 * 256
STORE = STORE_LIMIT - STORE_BLOCKS
STORE_IMAGE = INITIAL / f"sda3-store-{STORE}-{STORE_LIMIT - 1}.img.gz"
STORE_READ = (f"dd if=/dev/sda3 iflag=skip_bytes,count_bytes bs=1048576 "
              f"skip={(STORE - USER_FIRST) * BLOCK} count={STORE_BLOCKS * BLOCK} status=none")
FIXED = {"primary": (0, 6), "backup": (31246331, 5), "root": (USER_FIRST, 256)}


def require(ok, message):
    if not ok:
        raise SystemExit(message)


def shell(command, timeout=20):
    return subprocess.check_output(ADB + ["shell", "-T", command], stdin=subprocess.DEVNULL,
                                   timeout=timeout, text=True).strip()


def read_blocks(first, count):
    data = subprocess.check_output(ADB + ["exec-out", "dd", "if=/dev/sda", "bs=4096",
                                          f"skip={first}", f"count={count}", "status=none"], timeout=45)
    require(len(data) == count * BLOCK, f"Short read at LBA {first}")
    return data


def inspect_board():
    subprocess.run(ADB + ["shell", "-T", "sh", "-se"], input=r"""
test "$(tr -d '\000' </proc/device-tree/model)" = "Radxa Dragon Q8B"
test "$(findmnt -n -o SOURCE /)" = /dev/sda2
test "$(blockdev --getss /dev/sda)" = 4096
test "$(blockdev --getsize64 /dev/sda)" = 127984992256
test "$(blockdev --getsize64 /dev/sda1)" = 268435456
test "$(blockdev --getsize64 /dev/sda3)" = 31077695488
test "$(cat /sys/class/block/sda3/start)" = "$((23658752 * 8))"
grep -qx PARTUUID=b8a21cc3-ff53-4af4-adb3-672415b8dbda /sys/class/block/sda1/uevent
grep -qx PARTUUID=124c6960-40fe-4d48-8d66-274c51e59cea /sys/class/block/sda3/uevent
test -z "$(losetup -j /dev/sda1)"
test -z "$(losetup -j /dev/sda3)"
test -z "$(lsblk -no MOUNTPOINT /dev/sda1 /dev/sda3 | tr -d '[:space:]')"
efibootmgr | grep -F 'Boot000A* Q8BStart' | grep -F 'File(\EFI\Q8B\Q8BStart.efi)'
sgdisk --verify /dev/sda | grep -F 'No problems found.'
""", text=True, check=True, timeout=30)
    boot = shell("efibootmgr | grep -E '^Boot(Current|Order|Next):'")
    require("BootNext:" not in boot, "BootNext in use")
    print(boot)
    return boot


def check_fixed(backup=False, *, snapshot=False):
    for name, (first, blocks) in FIXED.items():
        data = read_blocks(first, blocks)
        if name == "root":
            require(data[:12] == b"SHNGROOT\x02\x00\x00\x00", "Expected SHNGROOT v2")
            size, = struct.unpack_from("<Q", data, 16)
            require(0 < size <= (STORE - USER_FIRST - 1024) * BLOCK, "Data overlaps SHNGROOT")
            if snapshot:
                require(size == 4297728 * BLOCK and USER_FIRST + 4297728 + 1024 <= EXTENTS[0][0],
                        "Unexpected SHNGROOT size or snapshot guard")
        path = INITIAL / (name + ".bin")
        if backup and not path.exists():
            with path.open("xb") as output:
                output.write(data)
        require(path.is_file(), "Run make dualboot-backup before deploying a trial")
        require(path.read_bytes() == data, f"Changed {name} on LUN 0")


def store_state(info, data):
    configured = configured_seed(info)
    require(len(data) == (1 + BITMAP) * BLOCK, "Incomplete Data header or bitmap")
    if not any(data[:BLOCK]):
        require(not configured and not info.get("persistent_login"), "This trial requires an initialized store")
        require(not any(data[BLOCK:]), "Blank Data header with committed pages, keep the store for recovery")
        return "data-init"
    magic, version, length, pages, seed, generation, crc = struct.unpack_from("<8sIIQ32sII", data)
    require((magic, version, length, pages) == (b"SHNGDATA", 1, 64, PAGES)
            and crc == zlib.crc32(data[:60]), "Unknown or damaged Data header")
    require(generation and seed.hex() == info["seed_identity"], "Data generation or seed mismatch")
    present = int.from_bytes(data[BLOCK:], "little").bit_count()
    require(present, "Empty Data store bitmap")
    print(f"SHNGDATA generation={generation} present={present} pages={pages}")
    return "data-resume"


def store_digest():
    # Complete the entire read on the board. Reject a short read even if
    # the hashing process itself would have returned success.
    print("Checking all persistent Data blocks", flush=True)
    # Overlap the next read with SHA-256, keeping at most one read in flight.
    # Only this thread updates the digest, in the original byte order.
    program = """
import hashlib, sys
from concurrent.futures import ThreadPoolExecutor
offset, remaining = map(int, sys.argv[1:])
digest = hashlib.sha256()
with open('/dev/sda3', 'rb', buffering=0) as device, ThreadPoolExecutor(max_workers=1) as reader:
    device.seek(offset)
    chunk = 4 << 20
    pending = reader.submit(device.read, min(chunk, remaining))
    while remaining:
        data = pending.result()
        if not data:
            sys.exit("Short Data read")
        remaining -= len(data)
        if remaining:
            pending = reader.submit(device.read, min(chunk, remaining))
        digest.update(data)
print(digest.hexdigest())
"""
    cmd = shlex.join(["python3", "-c", program, str((STORE - USER_FIRST) * BLOCK), str(STORE_BLOCKS * BLOCK)])
    digest = shell(cmd, 240)
    require(re.fullmatch(r"[0-9a-f]{64}", digest), "Invalid Data digest")
    return digest


def store_binding(info, header):
    """Scope a preflight read to this package, Ubuntu boot, ESP and Data map."""
    return (info["tag"], info["sha256"], info["boot_id"], info["esp_before"],
            hashlib.sha256(header).digest(), info.get("snapshot_before"))


def before_digest(info, header, prefetched):
    if prefetched is None:
        return store_digest()
    binding, digest = prefetched
    require(binding == store_binding(info, header), "Board or payload changed during preflight")
    require(re.fullmatch(r"[0-9a-f]{64}", digest), "Invalid preflight Data digest")
    return digest


def backup_store(create=False, *, resume=False):
    expected = store_digest() if resume else None
    destination = BACKUPS / f"resume-{expected}.img.gz" if resume else STORE_IMAGE
    with tempfile.TemporaryDirectory(dir=INITIAL) as tmp:
        image = destination
        if not image.exists():
            require(create, "Run make dualboot-backup before the initial boot")
            print(f"Backing up LBA {STORE}..{STORE_LIMIT - 1}", flush=True)
            image = Path(tmp) / "window.gz"
            with image.open("xb") as output:
                subprocess.run(ADB + ["shell", "-T", STORE_READ + " | gzip -1c"],
                               stdout=output, check=True, timeout=1200)
                output.flush()
                os.fsync(output.fileno())
        with gzip.open(image, "rb") as stream:
            digest = hashlib.file_digest(stream, "sha256")
            require(stream.tell() == STORE_BLOCKS * BLOCK, "Wrong Data backup length")
        require((expected or store_digest()) == digest.hexdigest(),
                "Current Data extent differs from its backup")
        if image != destination:
            os.link(image, destination)
    print(f"Verified Data extent {digest.hexdigest()} in {destination.name}")


def esp_backup():
    sha = shell("sha256sum /dev/sda1").split()[0]
    require(re.fullmatch("[0-9a-f]{64}", sha), "Invalid ESP SHA256")
    dest = BACKUPS / (sha + ".img")
    if not dest.exists():
        with tempfile.NamedTemporaryFile(dir=BACKUPS) as tmp:
            subprocess.run(ADB + ["exec-out", "cat /dev/sda1"], stdout=tmp, check=True, timeout=90)
            tmp.seek(0)
            require(hashlib.file_digest(tmp, "sha256").hexdigest() == sha, "ESP backup mismatch")
            os.link(tmp.name, dest)
    else:
        with dest.open("rb") as image:
            require(hashlib.file_digest(image, "sha256").hexdigest() == sha, "Damaged ESP backup")
    print(f"ESP SHA256 {sha}")
    return sha


def publish(info, esp, header, dry_run):
    flag = TRIAL / "BOOT_XNU.FLAG"
    if configured_seed(info):
        # The original DBR remains in staging. The disposable volume must
        # never become the expected identity for the live UFS store.
        original = TOP / "build/data-boot/data-resume/scratch-data.img"
        require(hashlib.sha256(original.read_bytes()).hexdigest() == info["store_seed_sha256"],
                "Restaged Data seed differs from the original volume")
    require(hashlib.sha256(flag.read_bytes()).hexdigest() == info["sha256"], "Trial payload changed")
    with flag.open("rb") as stream:
        magic = stream.read(4)
    if info.get("base_sha256"):
        require(magic in (b"QFD2", b"QFD3") and magic.decode() == info.get("delta_format", "QFD2"),
                "Trial delta format mismatch")
        require(esp_files(esp).get("efi/q8b/kernel.macho") == info["base_sha256"],
                "The live ESP baseline differs from the Metal package")
        require(magic + b" restored kernel" in START.read_bytes(), "Rebuild Q8BStart with delta support")
    else:
        require(magic == b"QFB2", "Trial format mismatch")
    loader = START.read_bytes()
    if uses_trial_clock(info):
        require(b"Q8B RTC:" in loader, "Rebuild Q8BStart with the trial clock reader")
    if info.get("login_trace"):
        selector = b"q8b-login-trace=2" if persistent_login(info) else b"q8b-login-trace=1"
        require(selector in loader, "Rebuild Q8BStart with the login trial clock reader")
    require(b"ONESHOT_BUNDLE" in loader and "kernel.macho.gpuaddon".encode("utf-16-le") in loader,
            "Build QFB2-capable Q8BStart.efi first")
    files = [START, flag]
    sums = f"{info['loader_sha256']}  Q8BStart.efi\n{info['sha256']}  {flag.name}\n"
    stage = shell("mktemp -d /run/q8b-data-seed.XXXXXXXX")
    require(re.fullmatch(r"/run/q8b-data-seed\.[A-Za-z0-9]+", stage), "Invalid staging path")
    try:
        subprocess.run(ADB + ["push", *files, stage + "/"], check=True, timeout=90)
        shell(f"mv {stage}/{START.name} {stage}/Q8BStart.efi")
        subprocess.run(ADB + ["shell", "-T", f"cat > {stage}/SHA256SUMS"],
                       text=True, input=sums, check=True, timeout=90)
        args = [stage, esp, hashlib.sha256(header).hexdigest(), info["trustcache"], info["vroot"],
                hashlib.sha256((START.parent / "DarwinBoot.efi").read_bytes()).hexdigest(),
                "verify" if dry_run else "arm"]
        require(all(re.fullmatch("[0-9a-f]{64}", s) for s in args[1:-1]), "Invalid SHA256")
        with Path(__file__).with_name("publish-oneshot-flag.sh").open() as script:
            subprocess.run(ADB + ["shell", "-T", "sh", "-se", "--", *args],
                           stdin=script, check=True, timeout=90)
    finally:
        shell(f"cd {stage} && rm -f Q8BStart.efi {START.name} BOOT_XNU.FLAG SHA256SUMS && rmdir {stage}")


def esp_files(sha, out=None):
    require(re.fullmatch("[0-9a-f]{64}", sha), "Invalid ESP snapshot name")
    image = BACKUPS / (sha + ".img")
    require(hashlib.sha256(image.read_bytes()).hexdigest() == sha, "ESP snapshot changed")
    with tempfile.TemporaryDirectory(dir=BACKUPS) as tmp:
        subprocess.run(["mcopy", "-s", "-i", image, "::/EFI", tmp], check=True,
                       env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
        files = {}
        for path in Path(tmp).rglob("*"):
            if path.is_file():
                key = path.relative_to(tmp).as_posix().lower()
                files[key] = hashlib.sha256(path.read_bytes()).hexdigest()
                if out and key == "efi/q8b/xnu_preboot.log":
                    (out / "XNU_PREBOOT.LOG").write_bytes(path.read_bytes())
        return files


def backup_display():
    for offset in (0, EXPORT_BLOCKS // 2):
        first = EXPORT_FIRST + offset
        path = INITIAL / f"export-{first}-{first + FRAME_BLOCKS - 1}.bin"
        if not path.exists():
            data = read_blocks(first, FRAME_BLOCKS)
            with tempfile.NamedTemporaryFile(dir=INITIAL, delete=False) as out:
                out.write(data)
            Path(out.name).replace(path)
            require(path.read_bytes() == data, "Export backup readback failed")
        require(path.stat().st_size == FRAME_BLOCKS * BLOCK, "Short export backup")


def capture_display(out, armed, window):
    reader = runpy.run_path(str(TOP / "third_party/UniXNU-sheng/scripts/read-sheng-log.py"))
    h = reader["header"](window)
    require(h["magic"] == b"SHLOG001" and h["tag"].split(b"\0", 1)[0].decode() == armed["tag"],
            "Stale display log")
    if not h.get("export_bytes"):
        print("Q8B graphics trial produced no exported frame")
        return
    check_export(h, USER_LIMIT)
    frame = read_blocks(EXPORT_FIRST + h["export_first"], FRAME_BLOCKS)
    (out / "display.bin").write_bytes(frame[:FRAME_BYTES])
    print("Captured GOP generation", h["export_generation"], "from", EXPORT_FIRST + h["export_first"])


def capture_early(out, early):
    (out / "early.bin").write_bytes(early)
    if not early.startswith(b"Q8BLOG01\n") or len(early) != 240 * BLOCK:
        return
    match = re.search(rb"\ntotal_bytes=(\d+)\n", early[:BLOCK])
    if not match or int(match[1]) > len(early) - BLOCK:
        return
    end = BLOCK + int(match[1])
    (out / "early.log").write_bytes(early[BLOCK:end])
    # Newlines flush the current sector before the next header checkpoint.
    # Retain a panic from that sector separately. Never attribute later
    # sectors (possibly from another boot) to the current trial.
    tail = early[end:end + (-end % BLOCK)].split(b"\0", 1)[0]
    panic = re.search(rb"(?m)^panic\(cpu [^\r\n]+", tail)
    if panic:
        (out / "early-tail.log").write_bytes(tail)
        print("Early panic after last checkpoint:", panic[0].decode(errors="replace")[:384])


def notify(progress, stage, *args):
    # The observer is optional. A broken terminal or malformed early timeline
    # must never strand a published boot or interrupt the recovery reads.
    if progress is None:
        return
    try:
        progress(stage, *args)
    except Exception as error:
        try:
            print(f"[Trial] {stage} 诊断失败，继续回收 ({type(error).__name__})", file=sys.stderr)
        except OSError:
            pass


def capture(armed, boot, header, *, progress=None):
    if uses_trial_clock(armed):
        armed["host_utc_after"] = int(time.time())
    boot_id = shell("cat /proc/sys/kernel/random/boot_id")
    require(boot_id != armed["boot_id"], "Still in the original Ubuntu boot")
    out = TOP / "out/hardware-captures" / armed["tag"]
    out.mkdir(parents=True, exist_ok=True)
    capture_early(out, read_blocks(16, 240))
    window = read_blocks(USER_LIMIT - LOG_BLOCKS, LOG_BLOCKS)
    (out / "logwin.bin").write_bytes(window)
    (out / "store.bin").write_bytes(header)
    notify(progress, "log", armed, window)
    # Both readers operate on fixed, disjoint, unmounted partitions. Join
    # them before publishing the capture or running any other board action.
    digest = None
    try:
        with ThreadPoolExecutor(max_workers=1) as pool:
            if armed.get("ram_trial") or persistent_login(armed):
                digest = pool.submit(store_digest)
            sha = esp_backup()
            before = esp_files(armed["esp_before"])
            after = esp_files(sha, out)
            notify(progress, "esp_read")
    except (Exception, SystemExit) as error:
        if digest is not None and digest.exception() is not None:
            raise error from digest.exception()
        raise
    if digest is not None:
        armed["store_after"] = digest.result()
    changed = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
    if armed.get("ram_trial"):
        require(armed["store_after"] == armed["store_before"], "Persistent Data changed during RAM trial")
        print("Persistent Data identical before and after RAM trial", armed["store_after"])
    elif armed.get("persistent_login"):
        print("Persistent Data after login trial", armed["store_after"])
    if digest is not None:
        notify(progress, "data_checked")
    armed.update(boot_after=boot, boot_id_after=boot_id, esp_after=sha, changed=changed)
    mode = snapshot_mode(armed)
    if not mode:
        (out / "trial.json").write_text(json.dumps(armed, indent=2) + "\n")
    print("Changed ESP files:", changed)
    require(boot == armed["boot_before"], "BootCurrent or BootOrder changed")
    require(set(changed) <= {"efi/q8b/q8bstart.efi", "efi/q8b/xnu_preboot.log"}
            and after.get("efi/q8b/q8bstart.efi") == armed["loader_sha256"],
            "Unexpected ESP files after trial")
    log = (out / "XNU_PREBOOT.LOG").read_text()
    lines = log.splitlines()
    expected_args = handoff_arguments(armed, lines)
    require("QFB2 id=0x" + armed["tag"][4:] in log and "Verified QFB2 crc32=0x" + armed["crc32"] in log
            and [line for line in lines if line.startswith("BootArgs:")] == ["BootArgs: " + expected_args],
            "UEFI log does not match the armed trial")
    require(store_state(armed, header) == "data-resume", "No persisted Data header after boot")
    if "store_generation" in armed:
        generation, = struct.unpack_from("<I", header, 56)
        require(generation == armed["store_generation"], "Unexpected Data generation after boot")
    if armed.get("base_sha256"):
        require(armed.get("delta_format", "QFD2") + " restored kernel " in log,
                "Missing delta baseline recovery event")
    if armed.get("display"):
        capture_display(out, armed, window)
        capture_gpu_stop(armed, TRIAL / armed["tag"] / "boot.log", out)
        capture_dpu_stop(armed, TRIAL / armed["tag"] / "boot.log", out)
        if armed.get("radio_test"):
            markers = {"radio-stop.log": "[q8b-radio] stage=8 "}
            if armed.get("radio_lan"):
                markers["lan-stop.log"] = "[q8b-lan] stop="
            for name, marker in markers.items():
                prefix = f"Q8B {armed['tag']} {marker}".encode()
                with (TRIAL / armed["tag"] / "boot.log").open("rb") as stream:
                    reports = {line.strip() for line in stream if line.startswith(prefix)}
                (out / name).write_bytes(b"\n".join(sorted(reports)) + b"\n")
    if mode:
        # Keep the raw logs on failure. Only a fully recovered save can
        # authorize a later restore, so publish its manifest last.
        armed["snapshot_result"] = snapshot_after(shell, armed)
        captured = armed.copy()
        del captured["snapshot_before"]
        with tempfile.TemporaryDirectory(dir=out) as temp:
            manifest = Path(temp) / "trial.json"
            manifest.write_text(json.dumps(captured, indent=2) + "\n")
            manifest.replace(out / "trial.json")
    print(f"Verified Ubuntu recovery, GPT, SHNGROOT, ESP and UEFI request in {out.relative_to(TOP)}")


def usb_devices():
    raw = subprocess.check_output(["ioreg", "-a", "-r", "-c", "IOUSBHostDevice", "-d", "1"], timeout=8)
    return {d["locationID"]: d for d in plistlib.loads(raw) if d.get("locationID")}


def prepare_power():
    require(sys.platform == "darwin", "The automatic C2 bench cycle uses macOS IORegistry")
    locations = [loc for loc, d in usb_devices().items()
                 if (d.get("idVendor"), d.get("idProduct"), d.get("USB Serial Number")) == (0x1d6b, 6, ADB[-1])]
    require(len(locations) == 1, "Expected the selected Q8B on one local USB port")
    require(not shell("who") and not shell("systemctl list-jobs --no-pager --no-legend"),
            "Wait for Ubuntu jobs and interactive sessions to finish")
    port = int(os.environ.get("RADXA_Q8B_POWER_PORT", "3"))
    url, sid = power.connect(os.environ.get("IONBRIDGE_SKILL_PATH", power.DEFAULT_SKILL_PATH))
    ports = json.loads(power.call_tool(url, sid, 10, "get_port_details", {}))["ports"]
    require(any(p["port"] == port and p["connected"] and p["vout_mv"] >= 19000 for p in ports),
            "Expected the Q8B supply at 20 V")
    return url, sid, port, locations[0]


class BenchShutdown:
    """One UART-bound Ubuntu shutdown, owned by the M4 console and device worker."""
    def __init__(self, record):
        self.record = record
        self.tag = None
        self.ready = Event()
        self.requested = Event()
        self.usb_settled = Event()
        self.powered_down = Event()
        self.restarted = Event()

    def observe(self, event):
        # Report the observation before it can wake an awaiting worker.
        notify(self.record, event)
        if event == "bench_ready":
            self.ready.set()
        if self.requested.is_set():
            if event in ("usb_stopped", "usb_stop_failed"):
                self.usb_settled.set()
            elif event == "kernel_poweroff" and self.usb_settled.is_set():
                self.powered_down.set()
            elif event == "firmware_restart":
                self.restarted.set()

    def check_link(self, tag):
        require(re.fullmatch(r"q8b-[0-9a-f]{8}", tag), "Invalid console link tag")
        require(shell("cat /sys/class/tty/console/active") == "ttyMSM0",
                "Expected the Q8B Ubuntu serial console")
        shell("command -v systemd-run >/dev/null && systemctl is-active --quiet usbmoded.service")
        self.ready.clear()
        shell(f"printf '\\nQ8B {tag} BENCH READY\\n' > /dev/ttyMSM0")
        require(self.ready.wait(4), "Tag not received over the Q8B UART, boot request withheld")
        self.tag = tag

    def request(self, tag):
        require(tag == self.tag and self.ready.is_set() and not self.requested.is_set(), "Invalid shutdown handshake")
        # usbmoded lacks a shutdown.target dependency on the lab image. Let
        # PID 1 stop it while its control socket and the journal still work.
        # A transient timer outlives adb. Always continue normal poweroff,
        # even if the service has already stopped or returns an error.
        script = ("if systemctl stop usbmoded.service; then "
                  f"printf '\\nQ8B {tag} BENCH USB STOPPED\\n' > /dev/ttyMSM0; else "
                  f"printf '\\nQ8B {tag} BENCH USB FAILED\\n' > /dev/ttyMSM0; fi; "
                  "exec systemctl --no-block poweroff")
        command = shlex.join(["systemd-run", "--quiet", "--collect", "--unit=q8b-" + tag,
                              "--on-active=1s", "--timer-property=AccuracySec=50ms", "/bin/sh", "-c", script])
        self.requested.set()
        shell("sync && " + command)

    def needs_power_cycle(self, location, deadline):
        require(self.powered_down.wait(max(0, deadline - time.monotonic())),
                "Missing final kernel poweroff over UART, supply retained")
        # Some Q8B boards immediately boot again on an attached supply.
        # Keep that boot running and apply the same tag and recovery checks.
        if self.restarted.is_set():
            return False
        self.check_offline(location)
        if self.restarted.wait(5):
            return False
        self.check_offline(location)
        return not self.restarted.is_set()

    def check_offline(self, location):
        # A failed ADB query is inconclusive. Require a successful inventory.
        result = subprocess.run(["adb", "devices"], capture_output=True, timeout=5, check=True)
        lines = result.stdout.decode().splitlines()
        require(lines and lines[0].strip() == "List of devices attached"
                and all(len(line.split()) >= 2 and line.split()[0] != ADB[-1]
                        for line in lines[1:] if line.strip()), "Q8B ADB still attached, supply retained")
        require(location not in usb_devices(), "Q8B reappeared during shutdown, supply retained")


def cold_boot(info, url, sid, port, location, *, progress=None, shutdown=None):
    require(shell("cat /proc/sys/kernel/random/boot_id") == info["boot_id"], "Ubuntu boot changed")
    require(shell("efibootmgr | grep '^BootNext:'") == "BootNext: 000A", "BootNext changed")
    require(not shell("losetup -j /dev/sda1") and not shell("lsblk -no MOUNTPOINT /dev/sda1 /dev/sda3"),
            "Trial volumes still mounted")
    require(not shell("who") and not shell("systemctl list-jobs --no-pager --no-legend"),
            "Ubuntu became busy before shutdown")
    print("Waiting for Ubuntu poweroff and USB disconnect", flush=True)
    notify(progress, "poweroff")
    if shutdown:
        shutdown.request(info["tag"])
    else:
        shell("sync && systemctl --no-block poweroff")
    notify(progress, "poweroff_returned")
    deadline = time.monotonic() + 150
    while location in usb_devices():
        require(time.monotonic() < deadline, "Linux gadget still attached, supply retained")
        time.sleep(0.5)
    notify(progress, "usb_gone")
    if shutdown:
        cycle_supply = shutdown.needs_power_cycle(location, deadline)
    else:
        time.sleep(3)
        require(location not in usb_devices() and
                subprocess.run(ADB + ["get-state"], capture_output=True, timeout=5).stdout.strip() != b"device",
                "Q8B still attached, supply retained")
        cycle_supply = True
    if cycle_supply:
        power.cycle(url, sid, port, 5)
    start = time.monotonic()
    notify(progress, "power_on" if cycle_supply else "auto_boot")
    interval = int(re.search(r"\bautoreset=(\d+)\b", info["boot_args"])[1])
    while time.monotonic() - start < interval + 120:
        device = usb_devices().get(location, {})
        require(device.get("idVendor") != 0x05c6, "Qualcomm diagnostic USB mode, inspect the board")
        if device.get("USB Serial Number") == ADB[-1]:
            state = subprocess.run(ADB + ["get-state"], capture_output=True, timeout=5)
            if state.stdout.strip() == b"device":
                print(f"ADB returned after {time.monotonic() - start:.1f}s")
                notify(progress, "adb")
                return
        time.sleep(1)
    raise SystemExit("Ubuntu did not return in the trial window, inspect USB and power")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["baseline", "diagnose", "backup", "check", "arm", "capture", "run"])
    execute(parser.parse_args().action)


def execute(action, *, progress=None, prefetched=None, shutdown=None):
    """Run one action under the caller's trial_lock, including full recovery."""
    require(action in ("baseline", "diagnose", "backup", "check", "arm", "capture", "run"),
            "Unknown M3b operation")
    os.umask(0o077)
    if action == "baseline":
        inspect_board()
        check_fixed()
        sha = esp_backup()
        image = BACKUPS / (sha + ".img")
        dest = TOP / "build/cpu-metal/firmware-base.macho"
        dest.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.TemporaryDirectory(dir=dest.parent) as tmp:
            actual = Path(tmp) / dest.name
            subprocess.run(["mcopy", "-i", image, "::/EFI/Q8B/kernel.macho", actual], check=True,
                           env=dict(os.environ, MTOOLS_SKIP_CHECK="1"))
            require(actual.stat().st_size == 142950400, "Unexpected development ESP kernel size")
            print(f"Delta baseline SHA256 {hashlib.sha256(actual.read_bytes()).hexdigest()}")
            actual.replace(dest)
        return
    metadata = TRIAL / ("armed.json" if action in ("capture", "diagnose") else "trial.json")
    require(metadata.is_file(), f"Missing {metadata.name} for {action}")
    info = json.loads(metadata.read_text())
    require(re.fullmatch(r"q8b-[0-9a-f]{8}", info["tag"]), "Invalid trial tag")
    boot = inspect_board()
    INITIAL.mkdir(parents=True, exist_ok=True)
    check_fixed(action == "backup", snapshot="snapshot" in info)
    header = read_blocks(STORE, 1 + BITMAP)
    if action == "diagnose":
        from apfs_data_forensics import diagnose
        out = TOP / "out/hardware-captures" / info["tag"]
        trial = json.loads((out / "trial.json").read_text())
        require(not trial.get("ram_trial"), "RAM Data was released at reboot, use the captured BootLog")
        require(trial["tag"] == info["tag"] and trial.get("display")
                and trial["boot_id_after"] == shell("cat /proc/sys/kernel/random/boot_id"),
                "Capture the current graphics trial before reading diagnostics")
        require(store_state(trial, header) == "data-resume", "Expected committed APFS Data")
        diagnose(out, header, trial, ADB, STORE - USER_FIRST, lambda: read_blocks(STORE, 1 + BITMAP))
        return
    if action == "capture":
        capture(info, boot, header)
        return
    if info.get("display"):
        backup_display()
    profile = store_state(info, header)
    signin = persistent_login(info)
    if signin:
        require(profile == "data-resume", "Persistent login needs an initialized Data volume")
    print(info["tag"], "device requires", profile, flush=True)
    if action == "backup":
        if profile == "data-init":
            backup_store(True)
        elif signin:
            backup_store(True, resume=True)
        esp_backup()
        return
    require(info["profile"] == profile, f"Repack using {profile}")
    mode = snapshot_mode(info)
    require("snapshot_before" not in info and "snapshot_result" not in info,
            "Packed trial contains snapshot recovery metadata")
    if info.get("memory_mib", 6144) != 6144:
        total = int(shell("awk '/^MemTotal:/ {print $2}' /proc/meminfo"))
        require(info["memory_mib"] == 12256 and total >= 15_000_000
                and info.get("display") and info.get("base_sha256")
                and (signin or (info.get("ram_trial") == "setup" and info.get("ram_policy") == 3))
                and large_trial_args_match(info["boot_args"].split()),
                "The large fixed memory span requires the 16 GiB Q8B development target")
    if info.get("ram_trial"):
        args = info["boot_args"].split()
        require(profile == "data-resume" and info.get("display") and info.get("base_sha256")
                and [a for a in args if a.startswith("data-persist=")] == ["data-persist=0"]
                and [a for a in args if a.startswith("q8b-ram=")] == ["q8b-ram=1"]
                and [a for a in args if a.startswith("vm_compressor=")] == ["vm_compressor=2"]
                and not any(a.startswith(("data-reset=", "data-init-empty=")) for a in args),
                "RAM trial requires the original store with persistence disabled")
    if mode:
        info["snapshot_before"] = snapshot_before(shell, info, TOP / "out/hardware-captures")
    if profile == "data-init":
        backup_store()
    sha = esp_backup()
    info.update(esp_before=sha, boot_before=boot, boot_id=shell("cat /proc/sys/kernel/random/boot_id"),
                store_generation=struct.unpack_from("<I", header, 56)[0] or 1,
                loader_sha256=hashlib.sha256(START.read_bytes()).hexdigest())
    if action in ("arm", "run"):
        require(not (TOP / "out/hardware-captures" / info["tag"]).exists(), "Repack to obtain a fresh trial tag")
        if info.get("ram_trial") or signin:
            info["store_before"] = before_digest(info, header, prefetched)
            if mode == "restore":
                require(info["store_before"] == info["snapshot_before"]["store"],
                        "Persistent Data changed since snapshot save")
            notify(progress, "data_read")
            print("Persistent Data before trial", info["store_before"])
        if action == "run":
            supply = prepare_power()
            if shutdown:
                shutdown.check_link(info["tag"])
        if uses_trial_clock(info):
            info["host_utc_before"] = int(time.time())
        prior = TRIAL / "armed.json"
        if prior.exists():
            old = json.loads(prior.read_text())
            require(re.fullmatch(r"(?:q8b|m3b)-[0-9a-f]{8}", old["tag"]), "Invalid previous tag")
            if old["sha256"] == info["sha256"] and old["boot_id"] == info["boot_id"]:
                require(old["tag"] == info["tag"], "Prior recovery tag does not match")
                require(old.get("store_before") == info.get("store_before"), "Data changed after arming")
                require(snapshot_mode(old) == mode and old.get("snapshot_before") == info.get("snapshot_before"),
                        "Snapshot changed after arming")
                info = old
            elif not (TOP / "out/hardware-captures" / old["tag"] / "trial.json").is_file():
                # Retain the previous recovery metadata even if it never
                # produced a complete capture. Keep armed.json as the pointer.
                archive = TRIAL / old["tag"]
                archive.mkdir(mode=0o700, exist_ok=True)
                require(not archive.is_symlink(), "Unexpected recovery directory")
                saved = archive / "armed.json"
                if not saved.exists():
                    with saved.open("xb") as output:
                        output.write(prior.read_bytes())
                require(not saved.is_symlink() and saved.read_bytes() == prior.read_bytes(),
                        "Prior recovery record does not match")
        temp = TRIAL / "armed.tmp"
        temp.write_text(json.dumps(info, indent=2) + "\n")
        temp.replace(prior)
    publish(info, sha, header, action == "check")
    if action == "check":
        return store_binding(info, header)
    if action == "run":
        notify(progress, "published")
        cold_boot(info, *supply, progress=progress, shutdown=shutdown)
        boot = inspect_board()
        check_fixed(snapshot=bool(mode))
        capture(info, boot, read_blocks(STORE, 1 + BITMAP), progress=progress)
        notify(progress, "saved")
        subprocess.run([sys.executable, TOP / "scripts/50-verify/verify-boot-logs.py",
                        "--tag", info["tag"]], check=True)


if __name__ == "__main__":
    with trial_lock(TRIAL):
        main()
