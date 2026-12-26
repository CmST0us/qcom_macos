#!/usr/bin/env python3
"""Back up, arm or inspect a single M3b trial on the Q8B development layout."""
import argparse
import fcntl
import gzip
import hashlib
import json
import os
from pathlib import Path
import plistlib
import re
import struct
import subprocess
import sys
import tempfile
import time
import zlib

TOP = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(TOP / "scripts/lib"))
import power  # noqa: E402

TRIAL = TOP / "build/m3b/trial"
START = TOP / "build/firmware/Q8BStart.efi"
BACKUPS = TOP / "backups/m3b"
INITIAL = BACKUPS / "initial"
ADB = ["adb", "-s", os.environ.get("Q8B_ADB_SERIAL") or "0123456789ABCDEF"]
BLOCK = 4096
USER_FIRST, USER_LIMIT = 23658752, 31246080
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
    if not any(data[:BLOCK]):
        return "m3b-init"
    magic, version, length, pages, seed, generation, crc = struct.unpack_from("<8sIIQ32sII", data)
    require((magic, version, length, pages) == (b"SHNGDATA", 1, 64, PAGES)
            and crc == zlib.crc32(data[:60]), "Unknown or damaged Data header")
    require(generation and seed.hex() == info["seed_identity"], "Data generation or seed mismatch")
    present = int.from_bytes(data[BLOCK:], "little").bit_count()
    print(f"SHNGDATA generation={generation} present={present} pages={pages}")
    return "m3b-resume"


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
        require(shell(STORE_READ + " | sha256sum", 240).split()[0] == digest.hexdigest(),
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
    require(hashlib.sha256(flag.read_bytes()).hexdigest() == info["sha256"], "Trial payload changed")
    loader = START.read_bytes()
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


def capture(armed, boot, header):
    boot_id = shell("cat /proc/sys/kernel/random/boot_id")
    require(boot_id != armed["boot_id"], "Still in the original Ubuntu boot")
    out = TOP / "out/hardware-captures" / armed["tag"]
    out.mkdir(parents=True, exist_ok=True)
    early = read_blocks(16, 240)
    (out / "early.bin").write_bytes(early)
    if early.startswith(b"Q8BLOG01\n"):
        match = re.search(rb"\ntotal_bytes=(\d+)\n", early[:BLOCK])
        if match and int(match[1]) <= len(early) - BLOCK:
            (out / "early.log").write_bytes(early[BLOCK:BLOCK + int(match[1])])
    (out / "logwin.bin").write_bytes(read_blocks(USER_LIMIT - 8192, 8192))
    (out / "store.bin").write_bytes(header)
    sha = esp_backup()
    before = esp_files(armed["esp_before"])
    after = esp_files(sha, out)
    changed = sorted(k for k in before.keys() | after.keys() if before.get(k) != after.get(k))
    armed.update(boot_after=boot, boot_id_after=boot_id, esp_after=sha, changed=changed)
    (out / "trial.json").write_text(json.dumps(armed, indent=2) + "\n")
    print("Changed ESP files:", changed)
    require(boot == armed["boot_before"], "BootCurrent or BootOrder changed")
    require(set(changed) <= {"efi/q8b/q8bstart.efi", "efi/q8b/xnu_preboot.log"}
            and after.get("efi/q8b/q8bstart.efi") == armed["loader_sha256"],
            "Unexpected ESP files after trial")
    log = (out / "XNU_PREBOOT.LOG").read_text()
    require("QFB2 id=0x" + armed["tag"][4:] in log and "Verified QFB2 crc32=0x" + armed["crc32"] in log
            and "BootArgs: " + armed["boot_args"] in log, "UEFI log does not match the armed trial")
    require(store_state(armed, header) == "m3b-resume", "No persisted Data header after boot")
    if "store_generation" in armed:
        generation, = struct.unpack_from("<I", header, 56)
        require(generation == armed["store_generation"], "Unexpected Data generation after boot")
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
    parser.add_argument("action", choices=["backup", "check", "arm", "capture", "run"])
    action = parser.parse_args().action
    os.umask(0o077)
    metadata = TRIAL / ("armed.json" if action == "capture" else "trial.json")
    require(metadata.is_file(), f"Missing {metadata.name} for {action}")
    info = json.loads(metadata.read_text())
    require(re.fullmatch(r"m3b-[0-9a-f]{8}", info["tag"]), "Invalid trial tag")
    boot = inspect_board()
    INITIAL.mkdir(parents=True, exist_ok=True)
    check_fixed(action == "backup")
    header = read_blocks(STORE, 1 + BITMAP)
    if action == "capture":
        capture(info, boot, header)
        return
    profile = store_state(info, header)
    print(info["tag"], "device requires", profile, flush=True)
    if action == "backup":
        if profile == "m3b-init":
            backup_store(True)
        esp_backup()
        return
    require(info["profile"] == profile, f"Repack using {profile}")
    if profile == "m3b-init":
        backup_store()
    sha = esp_backup()
    info.update(esp_before=sha, boot_before=boot, boot_id=shell("cat /proc/sys/kernel/random/boot_id"),
                store_generation=struct.unpack_from("<I", header, 56)[0] or 1,
                loader_sha256=hashlib.sha256(START.read_bytes()).hexdigest())
    if action in ("arm", "run"):
        require(not (TOP / "out/hardware-captures" / info["tag"]).exists(), "Repack to obtain a fresh trial tag")
        if action == "run":
            supply = prepare_power()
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
    BACKUPS.mkdir(parents=True, exist_ok=True)
    with (BACKUPS / ".lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        main()
