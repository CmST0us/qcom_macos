#!/usr/bin/env python3
"""Build a standalone deterministic FAT32 (bps=512) ESP image for Radxa Dragon Q8B."""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

import m4_standalone


def parse_kv_config(path: Path) -> dict[str, str]:
    cfg: dict[str, str] = {}
    for raw in path.read_text(encoding="utf-8").splitlines():
        line = raw.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        cfg[k.strip()] = v.strip()
    return cfg


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def run_mtools(cmd: list[str], contents=None):
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
    res = subprocess.run(cmd, env=env, capture_output=True, input=contents)
    if res.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)} failed:\n{res.stdout.decode(errors='replace')}\n"
                           f"{res.stderr.decode(errors='replace')}")
    return res.stdout.decode(errors="replace")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--config", type=Path, required=True)
    ap.add_argument("--stage-dir", type=Path, required=True)
    ap.add_argument("--firmware-dir", type=Path, required=True)
    ap.add_argument("--usb-dir", type=Path)
    ap.add_argument("--usb-host", action="store_true")
    ap.add_argument("--out", type=Path, required=True)
    args = ap.parse_args()

    for tool in ("mformat", "mmd", "mcopy", "mdir"):
        if not shutil.which(tool):
            raise SystemExit(f"missing tool: {tool} (install mtools)")

    cfg = parse_kv_config(args.config)
    esp_mib = int(cfg["Q8B_ESP_SIZE_MIB"])
    boot_mode = cfg["Q8B_BOOT_MODE"]
    sector_size = int(cfg.get("Q8B_SECTOR_SIZE", "4096"))
    esp_bytes = esp_mib * 1024 * 1024
    if esp_bytes % sector_size != 0:
        raise SystemExit(f"ESP size {esp_bytes} not aligned to {sector_size}")

    q8b_start = args.firmware_dir / "Q8BStart.efi"
    darwin_boot = args.firmware_dir / "DarwinBoot.efi"
    if not q8b_start.is_file():
        raise SystemExit(f"missing {q8b_start}")
    if not darwin_boot.is_file():
        raise SystemExit(f"missing {darwin_boot}")
    required_stage = ["kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot", "BOOT_ARGS.TXT"]
    persistent = cfg.get("Q8B_WANT_DATA_RAMDISK") == "1"
    if persistent or (args.stage_dir / "kernel.macho.gpuaddon").is_file():
        required_stage.append("kernel.macho.gpuaddon")
    if persistent or (args.stage_dir / "scratch-data.img").is_file():
        required_stage.append("scratch-data.img")
    for name in required_stage:
        if not (args.stage_dir / name).is_file():
            raise SystemExit(f"missing staged file: {args.stage_dir / name}")
    # Capture one immutable payload for manifest validation and FAT writes.
    # In particular a second build may replace the shared stage as we run.
    staged = {name: (args.stage_dir / name).read_bytes() for name in required_stage}
    if "kernel.macho.gpuaddon" in staged:
        m4_standalone.validate_sidecars(staged["kernel.macho.gpuaddon"], staged["kernel.macho.trustcache"])
    m4 = cfg["Q8B_BOOT_PROFILE"] == "m4-init"
    if args.usb_host and not m4:
        raise SystemExit("USB host requires a standalone M4 image")
    if m4 and (not persistent or boot_mode != "auto" or cfg["Q8B_FLASH_LAYOUT"] != "standalone"):
        raise SystemExit("M4 requires standalone auto boot with persistent Data")
    if persistent:
        manifest = json.loads((args.stage_dir / "manifest.json").read_text())
        if manifest["profile"] != cfg["Q8B_BOOT_PROFILE"] or manifest["boot_mode"] != boot_mode:
            raise SystemExit(f"Restage {cfg['Q8B_BOOT_PROFILE']} for {boot_mode} boot")
        files = manifest["files"]
        for name, contents in staged.items():
            if name not in files or hashlib.sha256(contents).hexdigest() != files[name]["sha256"]:
                raise SystemExit(f"Missing or inconsistent staged file {name}")
        boot_args = staged["BOOT_ARGS.TXT"].decode().removesuffix("\n")
        params = boot_args.split()
        if ("data-init-empty=1" not in params or "log-reserve=1024" not in params
                or any(s.startswith("data-reset=") for s in params)):
            raise SystemExit("Restage with blank-only Data initialization")
        if m4:
            if (manifest["flag_file"] != "AUTO_BOOT.FLAG" or manifest["boot_args"] != boot_args
                    or set(manifest["adt_memory_map"]) != {"PackedRAMDisk", "TrustCache", "RootPolicies", "GpuAddon"}):
                raise SystemExit("Inconsistent standalone M4 manifest")
            m4_standalone.validate_boot_args(boot_args, usb_host=args.usb_host)
            if args.usb_host:
                m4_standalone.validate_kernel(staged["kernel.macho"], usb_host=True)

    args.out.parent.mkdir(parents=True, exist_ok=True)
    tmp_img = args.out.with_suffix(".img.tmp")
    tmp_img.unlink(missing_ok=True)
    # Allocate zeroed raw image of exact ESP byte length
    with tmp_img.open("wb") as fh:
        fh.truncate(esp_bytes)

    run_mtools(["mformat", "-F", "-v", "Q8BESP", "-N", "51384245", "-i", str(tmp_img), "::"])
    run_mtools(["mmd", "-i", str(tmp_img), "::/EFI", "::/EFI/BOOT", "::/EFI/UniXNU", "::/EFI/UniXNU/Drivers", "::/EFI/Q8B"])

    # In standalone auto mode, Q8BStart.efi IS \EFI\BOOT\BOOTAA64.EFI
    if boot_mode == "auto":
        run_mtools(["mcopy", "-i", str(tmp_img), str(q8b_start), "::/EFI/BOOT/BOOTAA64.EFI"])
    q8b_fastboot = args.firmware_dir / "Q8BFastboot.efi"
    if cfg.get("Q8B_FLASH_LAYOUT") == "standalone" and not q8b_fastboot.is_file():
        raise SystemExit(f"missing required standalone fastboot image: {q8b_fastboot}")

    run_mtools(["mcopy", "-i", str(tmp_img), str(q8b_start), "::/EFI/Q8B/Q8BStart.efi"])
    if args.usb_dir:
        for name in ("usb.efi", "usb.dtb", "usb.cpio.gz"):
            run_mtools(["mcopy", "-i", str(tmp_img), str(args.usb_dir / name), f"::/EFI/Q8B/{name}"])
    for opt_efi in ("Q8BFastboot.efi", "Q8BProbe.efi", "Q8BUfsProbe.efi", "Q8BRamTest.efi"):
        p = args.firmware_dir / opt_efi
        if p.is_file():
            run_mtools(["mcopy", "-i", str(tmp_img), str(p), f"::/EFI/Q8B/{opt_efi}"])

    run_mtools(["mcopy", "-i", str(tmp_img), str(darwin_boot), "::/EFI/UniXNU/Drivers/DarwinBoot.efi"])
    for name, contents in staged.items():
        run_mtools(["mcopy", "-i", str(tmp_img), "-", f"::/EFI/Q8B/{name}"], contents)

    flag_name = "AUTO_BOOT.FLAG" if boot_mode == "auto" else "BOOT_XNU.FLAG"
    run_mtools(["mcopy", "-i", str(tmp_img), "-", f"::/EFI/Q8B/{flag_name}"], b"1")

    # Verify FAT32 BPB bytes-per-sector == 512 (required by Q8B Qualcomm UEFI)
    with tmp_img.open("rb") as fh:
        bpb = fh.read(512)
    bps, = struct.unpack_from("<H", bpb, 11)
    if bps != 512:
        raise SystemExit(f"ESP FAT32 bps={bps}, expected 512")

    listing = run_mtools(["mdir", "-/", "-i", str(tmp_img)])
    if flag_name not in listing or "kernel.macho" not in listing:
        raise SystemExit("ESP verification failed: missing expected files in mdir")

    tmp_img.replace(args.out)
    meta = {
        "image": str(args.out.name),
        "bytes": esp_bytes,
        "mib": esp_mib,
        "sectors_4k": esp_bytes // sector_size,
        "fat_bps": bps,
        "boot_mode": boot_mode,
        "flag_file": flag_name,
        "has_data_ramdisk": "scratch-data.img" in staged,
        "usb_fastboot": args.usb_dir is not None,
        "sha256": sha256_file(args.out),
    }
    if persistent:
        meta["m3b"] = {
            "data_volume_uuid": manifest["data_volume_uuid"],
            "data_sha256": files["scratch-data.img"]["sha256"],
            "kernel_sha256": files["kernel.macho"]["sha256"],
            "data_pages": 10 * 1024**3 // 4096,
            "log_reserve_mib": 1024,
        }
    if m4:
        meta["m4"] = {
            "boot_args": boot_args,
            "addon_sha256": files["kernel.macho.gpuaddon"]["sha256"],
            "trustcache_sha256": files["kernel.macho.trustcache"]["sha256"],
            "original_trustcache_sha256": manifest["original_trustcache"],
            "vroot_sha256": files["kernel.macho.vroot"]["sha256"],
        }
    args.out.with_suffix(".json").write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    print(f"[esp] PASS: {args.out} ({esp_mib} MiB, bps={bps}, mode={boot_mode}, flag={flag_name}, sha256={meta['sha256'][:16]}...)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
