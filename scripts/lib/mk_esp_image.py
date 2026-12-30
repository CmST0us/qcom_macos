#!/usr/bin/env python3
"""Build a standalone deterministic FAT32 (bps=512) ESP image for Radxa Dragon Q8B."""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

import resident_package_policy
from ufs_layout import ALIGN, BLOCK, EARLY_LOG, FULL

ADRENO_PAYLOAD = ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot",
              "kernel.macho.gpuaddon", "scratch-data.img", "BOOT_ARGS.TXT", "AUTO_BOOT.FLAG")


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


def validate_adreno_layout(cfg):
    expected = dict(Q8B_BOOT_PROFILE="adreno-metal", Q8B_TARGET_NAME="q8b-macos27-edl-adreno",
                    Q8B_FLASH_LAYOUT="standalone", Q8B_BOOT_MODE="auto", Q8B_FLASH_METHOD="edl",
                    Q8B_UFS_LAYOUT="2", Q8B_WANT_DATA_RAMDISK="1", Q8B_SECTOR_SIZE=str(BLOCK),
                    Q8B_LUN0_TOTAL_SECTORS=str(FULL.total), Q8B_BOOTLOG_BLOCKS=str(FULL.log_blocks),
                    Q8B_EARLYLOG_START_LBA=str(EARLY_LOG), Q8B_EARLYLOG_COUNT=str(ALIGN - EARLY_LOG),
                    Q8B_EFI_FIRST_LBA=str(ALIGN), Q8B_EFI_LAST_LBA=str(FULL.system_first - 1),
                    Q8B_ESP_SIZE_MIB=str(FULL.efi_blocks // ALIGN),
                    Q8B_USERDATA_FIRST_LBA=str(FULL.system_first), Q8B_USERDATA_LAST_LBA=str(FULL.total - ALIGN - 1),
                    Q8B_USERDATA_BLOCKS=str(FULL.total - ALIGN - FULL.system_first))
    if any(cfg.get(key) != value for key, value in expected.items()):
        raise SystemExit("M5 requires the standalone Q8B LUN 0 layout and auto boot")


def image_config(path, dpu_mode):
    cfg = parse_kv_config(path)
    native = cfg["Q8B_BOOT_PROFILE"] == "adreno-metal"
    resident_package_policy.validate_dpu_mode(dpu_mode, native=native)
    if dpu_mode and path.name != "q8b_macos27_edl_adreno_defconfig":
        raise SystemExit(f"DPU_MODE={dpu_mode} requires q8b_macos27_edl_adreno_defconfig")
    if native:
        validate_adreno_layout(cfg)
    return cfg


def adreno_metadata(payload, original_trust, data_uuid, *, usb_host, dpu_mode=0, video=False, legacy=False):
    """Validate the actual stage or FAT bytes before publishing their digests."""
    from stage_payload import memory_map_keys, seed_volume_uuid, validate_install_seed

    args = payload["BOOT_ARGS.TXT"].decode("ascii").removesuffix("\n")
    kernel = payload["kernel.macho"]
    seed = payload["scratch-data.img"]
    trust = payload["kernel.macho.trustcache"]
    addon = payload["kernel.macho.gpuaddon"]
    adt = payload["kernel.macho.adt"]
    vroot = payload["kernel.macho.vroot"]
    if payload["AUTO_BOOT.FLAG"] != b"1" or not vroot:
        raise SystemExit("Invalid M5 auto boot flag or root policies")
    resident_package_policy.validate_boot_args(args, usb_host=usb_host, gpu_mode=4, dpu_mode=dpu_mode, video=video, legacy=legacy)
    resident_package_policy.validate_kernel(kernel, usb_host=usb_host, gpu_mode=4, dpu_mode=dpu_mode, video=video, legacy=legacy)
    validate_install_seed(seed)
    if seed_volume_uuid(seed, full=not legacy) != data_uuid or data_uuid.encode("ascii") not in kernel:
        raise SystemExit("M5 Data volume UUID differs from the kernel or manifest")
    memory_map_keys(adt, resident_package_policy.ADRENO_MEMORY_MIB, native=True)
    count = resident_package_policy.validate_renderer(addon, trust, resident=True, gpu_mode=4, dpu_mode=dpu_mode)
    resident_package_policy.validate_original_trust(trust, original_trust)
    graphics = {
        "gpu_mode": 4, "memory_mib": resident_package_policy.ADRENO_MEMORY_MIB, "addon_files": count,
        "boot_args": args, "usb_host": usb_host,
        "addon_sha256": hashlib.sha256(addon).hexdigest(),
        "trustcache_sha256": hashlib.sha256(trust).hexdigest(),
        "original_trustcache_sha256": original_trust,
        "vroot_sha256": hashlib.sha256(vroot).hexdigest(),
        "adt_sha256": hashlib.sha256(adt).hexdigest(),
    }
    if dpu_mode:
        graphics["dpu_mode"] = dpu_mode
    if video:
        graphics["video"] = True
    return graphics


def adreno_stage_metadata(staged, manifest, *, usb_host, dpu_mode, video=False):
    if manifest.get("video", False) is not video:
        raise SystemExit("Inconsistent M5 stage video configuration")
    graphics = adreno_metadata(staged, manifest["original_trustcache"], manifest["data_volume_uuid"],
                           usb_host=usb_host, dpu_mode=dpu_mode, video=video)
    if (manifest["profile"] != "adreno-metal" or manifest["boot_mode"] != "auto"
            or manifest["flag_file"] != "AUTO_BOOT.FLAG" or manifest["boot_args"] != graphics["boot_args"]
            or sorted(manifest["adt_memory_map"]) != sorted(resident_package_policy.GRAPHICS_MEMORY_MAP)):
        raise SystemExit("Inconsistent standalone M5 manifest")
    for key in ("gpu_mode", "memory_mib", "addon_files", "dpu_mode"):
        if key in graphics or key in manifest:
            if type(manifest.get(key)) is not int or manifest[key] != graphics.get(key):
                raise SystemExit(f"Inconsistent M5 stage {key}")
    return graphics


def run_mtools(cmd: list[str], contents=None, *, binary=False):
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
    res = subprocess.run(cmd, env=env, capture_output=True, input=contents)
    if res.returncode != 0:
        output = res.stderr if binary else res.stdout + res.stderr
        raise RuntimeError(f"{' '.join(cmd)} failed:\n{output.decode(errors='replace')}")
    return res.stdout if binary else res.stdout.decode(errors="replace")


def read_adreno_esp(image, *, usb_fastboot=False):
    listing = run_mtools(["mdir", "-b", "-i", str(image), "::/EFI/Q8B/"])
    names = {line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()}
    flags = {name for name in names if name.endswith(".FLAG")}
    if flags != {"AUTO_BOOT.FLAG"} or "FBBOOT.LZ4" in names:
        raise SystemExit("M5 ESP requires the exclusive resident auto boot flag")
    usb = {"USB.EFI", "USB.DTB", "USB.CPIO.GZ"}
    if names & usb != (usb if usb_fastboot else set()):
        raise SystemExit("M5 ESP and USB Fastboot selection differ")
    return {name: run_mtools(["mcopy", "-i", str(image), f"::/EFI/Q8B/{name}", "-"], binary=True)
            for name in ADRENO_PAYLOAD}


def validate_staged_files(staged, files, *, native=False):
    if native and files.keys() != staged.keys():
        raise SystemExit("Unexpected M5 stage manifest entries")
    for name, contents in staged.items():
        if (name not in files or hashlib.sha256(contents).hexdigest() != files[name]["sha256"]
                or (native and len(contents) != files[name]["bytes"])):
            raise SystemExit(f"Missing or inconsistent staged file {name}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("--config", type=Path, required=True)
    ap.add_argument("--stage-dir", type=Path, required=True)
    ap.add_argument("--firmware-dir", type=Path, required=True)
    ap.add_argument("--usb-dir", type=Path)
    ap.add_argument("--usb-host", action="store_true")
    ap.add_argument("--out", type=Path, required=True)
    args = resident_package_policy.parse_standalone_args(ap)

    for tool in ("mformat", "mmd", "mcopy", "mdir"):
        if not shutil.which(tool):
            raise SystemExit(f"missing tool: {tool} (install mtools)")

    args.out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.out.parent) as work:
        return build_esp(args, Path(work))


def build_esp(args, work):
    cfg = image_config(args.config, args.dpu)
    profile = cfg["Q8B_BOOT_PROFILE"]
    resident = profile in resident_package_policy.RESIDENT_PROFILES
    native = profile == "adreno-metal"
    if args.video and not native:
        raise SystemExit("--video requires adreno-metal")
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
    if not native and any(word.partition(b"=")[0] in (b"q8b-dpu", b"vmm-hide")
                          for word in staged["BOOT_ARGS.TXT"].split()):
        raise SystemExit("DPU boot arguments require the adreno-metal standalone profile")
    if not native and b"[q8b-gpu]" in staged["kernel.macho"]:
        raise SystemExit("The Adreno kernel requires the adreno-metal standalone profile")
    if not native and "kernel.macho.gpuaddon" in staged:
        resident_package_policy.validate_sidecars(staged["kernel.macho.gpuaddon"], staged["kernel.macho.trustcache"])
    if args.usb_host and not resident:
        raise SystemExit("USB host requires a standalone graphics image")
    if resident and (not persistent or boot_mode != "auto" or cfg["Q8B_FLASH_LAYOUT"] != "standalone"):
        raise SystemExit("Resident graphics require standalone auto boot with persistent Data")
    if persistent:
        manifest = json.loads((args.stage_dir / "manifest.json").read_text())
        if not native and "dpu_mode" in manifest:
            raise SystemExit("DPU stage requires the adreno-metal standalone profile")
        if manifest["profile"] != cfg["Q8B_BOOT_PROFILE"] or manifest["boot_mode"] != boot_mode:
            raise SystemExit(f"Restage {cfg['Q8B_BOOT_PROFILE']} for {boot_mode} boot")
        files = manifest["files"]
        if native:
            if (args.stage_dir / "BOOT_XNU.FLAG").exists():
                raise SystemExit("M5 cannot include a one-shot request")
            staged["AUTO_BOOT.FLAG"] = (args.stage_dir / "AUTO_BOOT.FLAG").read_bytes()
        validate_staged_files(staged, files, native=native)
        boot_args = staged["BOOT_ARGS.TXT"].decode().removesuffix("\n")
        params = boot_args.split()
        reserve = FULL.log_reserve_mib if native else 1024
        if ("data-init-empty=1" not in params or f"log-reserve={reserve}" not in params
                or any(s.startswith("data-reset=") for s in params)):
            raise SystemExit("Restage with blank-only Data initialization")
        if native:
            graphics = adreno_stage_metadata(staged, manifest, usb_host=args.usb_host, dpu_mode=args.dpu, video=args.video)
        elif resident:
            if (manifest["flag_file"] != "AUTO_BOOT.FLAG" or manifest["boot_args"] != boot_args
                    or sorted(manifest["adt_memory_map"]) != sorted(resident_package_policy.GRAPHICS_MEMORY_MAP)):
                raise SystemExit("Inconsistent standalone graphics manifest")
            resident_package_policy.validate_boot_args(boot_args, usb_host=args.usb_host)
            if args.usb_host:
                resident_package_policy.validate_kernel(staged["kernel.macho"], usb_host=True)

    tmp_img = work / "esp.img"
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
    if flag_name not in staged:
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
    if native and read_adreno_esp(tmp_img, usb_fastboot=args.usb_dir is not None) != staged:
        raise SystemExit("M5 FAT payload differs from the verified stage")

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
        "sha256": sha256_file(tmp_img),
    }
    if persistent:
        meta["storage"] = {
            "data_volume_uuid": manifest["data_volume_uuid"],
            "data_sha256": files["scratch-data.img"]["sha256"],
            "kernel_sha256": files["kernel.macho"]["sha256"],
            "data_pages": struct.unpack_from("<Q", staged["scratch-data.img"], 16)[0] // BLOCK,
            "log_reserve_mib": reserve,
        }
    if native:
        from apfs_seed_layout import packed_ramdisk
        meta["storage"]["seed_identity"] = packed_ramdisk.seed_identity(*packed_ramdisk.regions(staged["scratch-data.img"]))
        meta["native_graphics"] = graphics
    elif resident:
        meta["cpu_graphics"] = {
            "boot_args": boot_args,
            "addon_sha256": files["kernel.macho.gpuaddon"]["sha256"],
            "trustcache_sha256": files["kernel.macho.trustcache"]["sha256"],
            "original_trustcache_sha256": manifest["original_trustcache"],
            "vroot_sha256": files["kernel.macho.vroot"]["sha256"],
        }
    tmp_meta = work / "esp.json"
    tmp_meta.write_text(json.dumps(meta, indent=2) + "\n", encoding="utf-8")
    tmp_img.replace(args.out)
    tmp_meta.replace(args.out.with_suffix(".json"))
    print(f"[esp] PASS: {args.out} ({esp_mib} MiB, bps={bps}, mode={boot_mode}, flag={flag_name}, sha256={meta['sha256'][:16]}...)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
