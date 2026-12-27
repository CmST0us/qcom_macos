#!/usr/bin/env python3
"""Back up, arm or inspect a single M3b trial on the Q8B development layout."""
import argparse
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
import time
import zlib

TOP = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOP / "scripts/lib"))
import power  # noqa: E402
from m3b_trial import BACKUPS, TRIAL, trial_lock  # noqa: E402
from m4_activation import handoff_arguments, uses_trial_clock  # noqa: E402
from m4_graphics import (EXPORT_BLOCKS, FRAME_BLOCKS, FRAME_BYTES, LOG_BLOCKS,
                         check_export, large_trial_args_match)  # noqa: E402
from m4_ram import configured_seed  # noqa: E402

START = TOP / "build/firmware/Q8BStart.efi"
INITIAL = BACKUPS / "initial"
ADB = ["adb", "-s", os.environ.get("Q8B_ADB_SERIAL") or "0123456789ABCDEF"]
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
    return subprocess.check_output(ADB + ["shell", "-T", command], timeout=timeout, text=True).strip()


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


def check_fixed(backup=False):
    for name, (first, blocks) in FIXED.items():
        data = read_blocks(first, blocks)
        if name == "root":
            require(data[:12] == b"SHNGROOT\x02\x00\x00\x00", "Expected SHNGROOT v2")
            size, = struct.unpack_from("<Q", data, 16)
            require(0 < size <= (STORE - USER_FIRST - 1024) * BLOCK, "Data overlaps SHNGROOT")
        path = INITIAL / (name + ".bin")
        if backup and not path.exists():
            with path.open("xb") as snapshot:
                snapshot.write(data)
        require(path.is_file(), "Run make m3b-backup before deploying a trial")
        require(path.read_bytes() == data, f"Changed {name} on LUN 0")


def store_state(info, data):
    configured = configured_seed(info)
    if not any(data[:BLOCK]):
        require(not configured, "A configured RAM trial requires an initialized store")
        return "m3b-init"
    magic, version, length, pages, seed, generation, crc = struct.unpack_from("<8sIIQ32sII", data)
    require((magic, version, length, pages) == (b"SHNGDATA", 1, 64, PAGES)
            and crc == zlib.crc32(data[:60]), "Unknown or damaged Data header")
    require(generation and seed.hex() == info["seed_identity"], "Data generation or seed mismatch")
    present = int.from_bytes(data[BLOCK:], "little").bit_count()
    require(present, "Empty Data store bitmap")
    print(f"SHNGDATA generation={generation} present={present} pages={pages}")
    return "m3b-resume"


def store_digest():
    # Complete the entire read on the board. Reject a short read even if
    # the hashing process itself would have returned success.
    print("Checking all persistent Data blocks", flush=True)
    program = """
import hashlib, sys
offset, remaining = map(int, sys.argv[1:])
digest = hashlib.sha256()
with open('/dev/sda3', 'rb', buffering=0) as device:
    device.seek(offset)
    while remaining:
        data = device.read(min(4 << 20, remaining))
        if not data:
            sys.exit('Short Data read')
        digest.update(data)
        remaining -= len(data)
print(digest.hexdigest())
"""
    cmd = shlex.join(["python3", "-c", program, str((STORE - USER_FIRST) * BLOCK), str(STORE_BLOCKS * BLOCK)])
    digest = shell(cmd, 240)
    require(re.fullmatch(r"[0-9a-f]{64}", digest), "Invalid Data digest")
    return digest


def backup_store(create=False):
    with tempfile.TemporaryDirectory(dir=INITIAL) as tmp:
        image = STORE_IMAGE
        if not image.exists():
            require(create, "Run make m3b-backup before the initial boot")
            print(f"Backing up LBA {STORE}..{STORE_LIMIT - 1}", flush=True)
            image = Path(tmp) / "window.gz"
            with image.open("xb") as output:
                subprocess.run(ADB + ["shell", "-T", STORE_READ + " | gzip -1c"],
                               stdout=output, check=True, timeout=1200)
        with gzip.open(image, "rb") as stream:
            digest = hashlib.file_digest(stream, "sha256")
            require(stream.tell() == STORE_BLOCKS * BLOCK, "Wrong Data backup length")
        require(store_digest() == digest.hexdigest(),
                "Current Data extent differs from its backup")
        if image != STORE_IMAGE:
            os.link(image, STORE_IMAGE)
    print(f"Verified original Data extent {digest.hexdigest()}")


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
        original = TOP / "build/m3b/m3b-resume/scratch-data.img"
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
        require(b"q8b-login-trace=1" in loader, "Rebuild Q8BStart with the login trial clock reader")
    require(b"M3B_ONESHOT" in loader and "kernel.macho.gpuaddon".encode("utf-16-le") in loader,
            "Build QFB2-capable Q8BStart.efi first")
    files = [START, flag]
    sums = f"{info['loader_sha256']}  {START.name}\n{info['sha256']}  {flag.name}\n"
    stage = shell("mktemp -d /run/q8b-m3b.XXXXXXXX")
    require(re.fullmatch(r"/run/q8b-m3b\.[A-Za-z0-9]+", stage), "Invalid staging path")
    try:
        subprocess.run(ADB + ["push", *files, stage + "/"], check=True, timeout=90)
        subprocess.run(ADB + ["shell", "-T", f"cat > {stage}/SHA256SUMS"],
                       text=True, input=sums, check=True)
        args = [stage, esp, hashlib.sha256(header).hexdigest(), info["trustcache"], info["vroot"],
                hashlib.sha256((START.parent / "DarwinBoot.efi").read_bytes()).hexdigest(),
                "verify" if dry_run else "arm"]
        require(all(re.fullmatch("[0-9a-f]{64}", s) for s in args[1:-1]), "Invalid SHA256")
        with Path(__file__).with_name("m3b-publish.sh").open() as script:
            subprocess.run(ADB + ["shell", "-T", "sh", "-se", "--", *args],
                           stdin=script, check=True, timeout=90)
    finally:
        shell(f"cd {stage} && rm -f Q8BStart.efi BOOT_XNU.FLAG SHA256SUMS && rmdir {stage}")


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


def capture(armed, boot, header):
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
    sha = esp_backup()
    before = esp_files(armed["esp_before"])
    after = esp_files(sha, out)
    changed = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
    if armed.get("ram_trial"):
        armed["store_after"] = store_digest()
        require(armed["store_after"] == armed["store_before"], "Persistent Data changed during RAM trial")
        print("Persistent Data identical before and after RAM trial", armed["store_after"])
    armed.update(boot_after=boot, boot_id_after=boot_id, esp_after=sha, changed=changed)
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
    require(store_state(armed, header) == "m3b-resume", "No persisted Data header after boot")
    if "store_generation" in armed:
        generation, = struct.unpack_from("<I", header, 56)
        require(generation == armed["store_generation"], "Unexpected Data generation after boot")
    if armed.get("base_sha256"):
        require(armed.get("delta_format", "QFD2") + " restored kernel " in log,
                "Missing delta baseline recovery event")
    if armed.get("display"):
        capture_display(out, armed, window)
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
    port = int(os.environ.get("Q8B_POWER_PORT", "3"))
    url, sid = power.connect(os.environ.get("IONBRIDGE_SKILL_PATH", power.DEFAULT_SKILL_PATH))
    ports = json.loads(power.call_tool(url, sid, 10, "get_port_details", {}))["ports"]
    require(any(p["port"] == port and p["connected"] and p["vout_mv"] >= 19000 for p in ports),
            "Expected the Q8B supply at 20 V")
    return url, sid, port, locations[0]


def cold_boot(info, url, sid, port, location):
    require(shell("cat /proc/sys/kernel/random/boot_id") == info["boot_id"], "Ubuntu boot changed")
    require(shell("efibootmgr | grep '^BootNext:'") == "BootNext: 000A", "BootNext changed")
    require(not shell("losetup -j /dev/sda1") and not shell("lsblk -no MOUNTPOINT /dev/sda1 /dev/sda3"),
            "Trial volumes still mounted")
    require(not shell("who") and not shell("systemctl list-jobs --no-pager --no-legend"),
            "Ubuntu became busy before shutdown")
    print("Waiting for Ubuntu poweroff and USB disconnect", flush=True)
    shell("sync && systemctl --no-block poweroff")
    deadline = time.monotonic() + 150
    while location in usb_devices():
        require(time.monotonic() < deadline, "Linux gadget still attached, supply retained")
        time.sleep(0.5)
    time.sleep(3)
    require(location not in usb_devices() and
            subprocess.run(ADB + ["get-state"], capture_output=True, timeout=5).stdout.strip() != b"device",
            "Q8B still attached, supply retained")
    power.cycle(url, sid, port, 5)
    start = time.monotonic()
    interval = int(re.search(r"\bautoreset=(\d+)\b", info["boot_args"])[1])
    while time.monotonic() - start < interval + 120:
        device = usb_devices().get(location, {})
        require(device.get("idVendor") != 0x05c6, "Qualcomm diagnostic USB mode, inspect the board")
        if device.get("USB Serial Number") == ADB[-1]:
            state = subprocess.run(ADB + ["get-state"], capture_output=True, timeout=5)
            if state.stdout.strip() == b"device":
                print(f"ADB returned after {time.monotonic() - start:.1f}s")
                return
        time.sleep(1)
    raise SystemExit("Ubuntu did not return in the trial window, inspect USB and power")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=["baseline", "diagnose", "backup", "check", "arm", "capture", "run"])
    action = parser.parse_args().action
    os.umask(0o077)
    if action == "baseline":
        inspect_board()
        check_fixed()
        sha = esp_backup()
        image = BACKUPS / (sha + ".img")
        dest = TOP / "build/m4/firmware-base.macho"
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
    require(re.fullmatch(r"m3b-[0-9a-f]{8}", info["tag"]), "Invalid trial tag")
    boot = inspect_board()
    INITIAL.mkdir(parents=True, exist_ok=True)
    check_fixed(action == "backup")
    header = read_blocks(STORE, 1 + BITMAP)
    if action == "diagnose":
        from m4_diagnostics import diagnose
        out = TOP / "out/hardware-captures" / info["tag"]
        trial = json.loads((out / "trial.json").read_text())
        require(not trial.get("ram_trial"), "RAM Data was released at reboot, use the captured BootLog")
        require(trial["tag"] == info["tag"] and trial.get("display")
                and trial["boot_id_after"] == shell("cat /proc/sys/kernel/random/boot_id"),
                "Capture the current graphics trial before reading diagnostics")
        require(store_state(trial, header) == "m3b-resume", "Expected committed APFS Data")
        diagnose(out, header, trial, ADB, STORE - USER_FIRST, lambda: read_blocks(STORE, 1 + BITMAP))
        return
    if action == "capture":
        capture(info, boot, header)
        return
    if info.get("display"):
        backup_display()
    profile = store_state(info, header)
    print(info["tag"], "device requires", profile, flush=True)
    if action == "backup":
        if profile == "m3b-init":
            backup_store(True)
        esp_backup()
        return
    require(info["profile"] == profile, f"Repack using {profile}")
    if info.get("memory_mib", 6144) != 6144:
        total = int(shell("awk '/^MemTotal:/ {print $2}' /proc/meminfo"))
        require(info["memory_mib"] == 12256 and total >= 15_000_000
                and info.get("ram_trial") == "setup" and info.get("display") and info.get("base_sha256")
                and info.get("ram_policy") == 3 and large_trial_args_match(info["boot_args"].split()),
                "The large fixed memory span requires the 16 GiB Q8B development target")
    if info.get("ram_trial"):
        args = info["boot_args"].split()
        require(profile == "m3b-resume" and info.get("display") and info.get("base_sha256")
                and [a for a in args if a.startswith("data-persist=")] == ["data-persist=0"]
                and [a for a in args if a.startswith("q8b-ram=")] == ["q8b-ram=1"]
                and [a for a in args if a.startswith("vm_compressor=")] == ["vm_compressor=2"]
                and not any(a.startswith(("data-reset=", "data-init-empty=")) for a in args),
                "RAM trial requires the original store with persistence disabled")
    if profile == "m3b-init":
        backup_store()
    sha = esp_backup()
    info.update(esp_before=sha, boot_before=boot, boot_id=shell("cat /proc/sys/kernel/random/boot_id"),
                store_generation=struct.unpack_from("<I", header, 56)[0] or 1,
                loader_sha256=hashlib.sha256(START.read_bytes()).hexdigest())
    if action in ("arm", "run"):
        require(not (TOP / "out/hardware-captures" / info["tag"]).exists(), "Repack to obtain a fresh trial tag")
        if info.get("ram_trial"):
            info["store_before"] = store_digest()
        if action == "run":
            supply = prepare_power()
        if uses_trial_clock(info):
            info["host_utc_before"] = int(time.time())
        prior = TRIAL / "armed.json"
        if prior.exists():
            old = json.loads(prior.read_text())
            if old["sha256"] == info["sha256"] and old["boot_id"] == info["boot_id"]:
                info = old
        temp = TRIAL / "armed.tmp"
        temp.write_text(json.dumps(info, indent=2) + "\n")
        temp.replace(prior)
    publish(info, sha, header, action == "check")
    if action == "run":
        cold_boot(info, *supply)
        boot = inspect_board()
        check_fixed()
        capture(info, boot, read_blocks(STORE, 1 + BITMAP))
        subprocess.run([sys.executable, TOP / "scripts/50-verify/m3b-logs.py",
                        "--tag", info["tag"]], check=True)


if __name__ == "__main__":
    with trial_lock(TRIAL):
        main()
