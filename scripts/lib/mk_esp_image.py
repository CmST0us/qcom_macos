#!/usr/bin/env python3
"""Build a standalone deterministic FAT32 (bps=512) ESP image for Radxa Dragon Q8B."""
import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
from pathlib import Path

import resident_package_policy
from release_names import ESP_APPLICATIONS
from artifact_publish import media_writer, publication, write_receipt
from board_config import LEGACY_RESIDENT, RESIDENT, RESIDENT_NAME, parse_kv_config
from ufs_layout import ALIGN, BLOCK, DATA_IMAGE, EARLY_LOG, LAYOUT_VERSION, OVERLAY_FIELDS

KERNEL_FILES = ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot")
ADRENO_PAYLOAD = (*KERNEL_FILES, "kernel.macho.gpuaddon", "BOOT_ARGS.TXT", "AUTO_BOOT.FLAG")
AUTO_STORAGE_MARKER = b"[Q8BStart] storage=auto"
USB_RESCUE = ("usb.efi", "usb.dtb", "usb.cpio.gz")
NVME_LICENSE = Path(__file__).resolve().parents[2] / "board/package/LICENSE.NvmeHost"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def validate_adreno_layout(cfg):
    if cfg.get("QCOM_MACOS_TARGET_NAME") == RESIDENT_NAME:
        expected = dict(QCOM_MACOS_TARGET_NAME=RESIDENT_NAME, QCOM_MACOS_FLASH_LAYOUT="standalone",
                        QCOM_MACOS_BOOT_PROFILE="adreno-metal", QCOM_MACOS_BOOT_MODE="auto",
                        QCOM_MACOS_ESP_SIZE_MIB="512", QCOM_MACOS_WANT_DATA_RAMDISK="0")
        if any(cfg.get(key) != value for key, value in expected.items()):
            raise SystemExit("The resident Adreno profile requires a standalone 512 MiB ESP and native APFS")
        return
    from legacy_ufs import FULL
    expected = dict(QCOM_MACOS_BOOT_PROFILE="adreno-metal", QCOM_MACOS_TARGET_NAME="radxa-q8b-macos27-edl-adreno",
                    QCOM_MACOS_FLASH_LAYOUT="standalone", QCOM_MACOS_BOOT_MODE="auto", QCOM_MACOS_FLASH_METHOD="edl",
                    QCOM_MACOS_UFS_LAYOUT=str(LAYOUT_VERSION), QCOM_MACOS_WANT_DATA_RAMDISK="0", QCOM_MACOS_SECTOR_SIZE=str(BLOCK),
                    QCOM_MACOS_LUN0_TOTAL_SECTORS=str(FULL.total), QCOM_MACOS_BOOTLOG_BLOCKS=str(FULL.log_blocks),
                    QCOM_MACOS_EARLYLOG_START_LBA=str(EARLY_LOG), QCOM_MACOS_EARLYLOG_COUNT=str(ALIGN - EARLY_LOG),
                    QCOM_MACOS_EFI_FIRST_LBA=str(ALIGN), QCOM_MACOS_EFI_LAST_LBA=str(FULL.system_first - 1),
                    QCOM_MACOS_ESP_SIZE_MIB=str(FULL.efi_blocks // ALIGN),
                    QCOM_MACOS_USERDATA_FIRST_LBA=str(FULL.system_first), QCOM_MACOS_USERDATA_LAST_LBA=str(FULL.total - ALIGN - 1),
                    QCOM_MACOS_USERDATA_BLOCKS=str(FULL.total - ALIGN - FULL.system_first))
    if any(cfg.get(key) != value for key, value in expected.items()):
        raise SystemExit("adreno-metal requires the standalone Q8B LUN 0 APFS layout and auto boot")


def image_config(path, dpu_mode):
    cfg = parse_kv_config(path)
    native = cfg["QCOM_MACOS_BOOT_PROFILE"] == "adreno-metal"
    resident_package_policy.validate_dpu_mode(dpu_mode, native=native)
    if dpu_mode and path.name not in (RESIDENT, LEGACY_RESIDENT):
        raise SystemExit(f"DPU_MODE={dpu_mode} requires {RESIDENT} or {LEGACY_RESIDENT}")
    if native:
        validate_adreno_layout(cfg)
    return cfg


def adreno_metadata(payload, original_trust, data_uuid, *, usb_host, dpu_mode=0, video=False, legacy=False,
                    nvme=False, auto=False):
    """Validate the actual stage or FAT bytes before publishing their digests."""
    from stage_payload import memory_map_keys

    args = payload["BOOT_ARGS.TXT"].decode("ascii").removesuffix("\n")
    kernel = payload["kernel.macho"]
    trust = payload["kernel.macho.trustcache"]
    addon = payload["kernel.macho.gpuaddon"]
    adt = payload["kernel.macho.adt"]
    vroot = payload["kernel.macho.vroot"]
    if payload["AUTO_BOOT.FLAG"] != b"1" or not vroot:
        raise SystemExit("Invalid Adreno auto boot flag or root policies")
    resident_package_policy.validate_boot_args(args, usb_host=usb_host, gpu_mode=4, dpu_mode=dpu_mode,
                                               video=video, legacy=legacy, nvme=nvme, auto=auto)
    network = "q8b-radio=1" in args.split()
    bluetooth = "bt-transport-override=1" in args.split()
    if bluetooth:
        resident_package_policy.validate_h4_kernel(kernel)
    if network:
        resident_package_policy.validate_radio_kernel(kernel, wlan=True, lan=True)
        if b"AX210-PCIe" not in kernel:
            raise SystemExit("Resident network requires the Intel AX210 driver")
    if (nvme or auto) and any(tag not in kernel for tag in resident_package_policy.NVME_MARKERS):
        raise SystemExit("Rebuild the kernel with the Q8B PCIe and NVMe drivers")
    resident_package_policy.validate_kernel(kernel, usb_host=usb_host, gpu_mode=4, dpu_mode=dpu_mode, video=video, legacy=legacy)
    if legacy:
        from stage_payload import seed_volume_uuid, validate_install_seed

        seed = payload.get("scratch-data.img")
        if not seed or not data_uuid:
            raise SystemExit("Legacy ESP requires a packed Data seed and its volume UUID")
        validate_install_seed(seed)
        if seed_volume_uuid(seed) != data_uuid or data_uuid.encode("ascii") not in kernel:
            raise SystemExit("Legacy Data volume UUID differs from the kernel or manifest")
        memory_map_keys(adt, resident_package_policy.ADRENO_MEMORY_MIB, native=True, legacy=True)
    else:
        if data_uuid is not None or "scratch-data.img" in payload:
            raise SystemExit("Native APFS Data rejects a volume UUID or ramdisk")
        memory_map_keys(adt, resident_package_policy.ADRENO_MEMORY_MIB, native=True,
                        network=network, bluetooth=bluetooth)
    display_audio = resident_package_policy.DISPLAY_AUDIO_MARKER in kernel
    count = resident_package_policy.validate_renderer(addon, trust, resident=True, gpu_mode=4,
                                                      dpu_mode=dpu_mode, network=network,
                                                      bt="h4" if bluetooth else "probe", display_audio=display_audio)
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
    if resident_package_policy.TYPEC_MARKER in kernel:
        graphics["typec"] = True
    if display_audio:
        graphics["display_audio"] = True
    if dpu_mode:
        graphics["dpu_mode"] = dpu_mode
    if video:
        graphics["video"] = True
    return graphics


def adreno_stage_metadata(staged, manifest, *, usb_host, dpu_mode, video=False):
    if manifest.get("video", False) is not video:
        raise SystemExit("Inconsistent Adreno stage video configuration")
    if OVERLAY_FIELDS.intersection(manifest):
        raise SystemExit("Native APFS stage contains legacy Data metadata")
    graphics = adreno_metadata(staged, manifest["original_trustcache"], data_uuid=None,
                               usb_host=usb_host, dpu_mode=dpu_mode, video=video)
    if (manifest["profile"] != "adreno-metal" or manifest["boot_mode"] != "auto"
            or manifest["flag_file"] != "AUTO_BOOT.FLAG" or manifest["boot_args"] != graphics["boot_args"]
            or sorted(manifest["adt_memory_map"]) != sorted(resident_package_policy.GRAPHICS_MEMORY_MAP)):
        raise SystemExit("Inconsistent standalone Adreno manifest")
    for key in ("typec", "display_audio"):
        if manifest.get(key, False) is not graphics.get(key, False):
            raise SystemExit(f"Inconsistent board capability {key}")
    for key in ("gpu_mode", "memory_mib", "addon_files", "dpu_mode"):
        if key in graphics or key in manifest:
            if type(manifest.get(key)) is not int or manifest[key] != graphics.get(key):
                raise SystemExit(f"Inconsistent Adreno stage {key}")
    return graphics


def run_mtools(cmd: list[str], contents=None, *, binary=False):
    env = dict(os.environ, MTOOLS_SKIP_CHECK="1", TZ="UTC")
    res = subprocess.run(cmd, env=env, capture_output=True, input=contents)
    if res.returncode != 0:
        output = res.stderr if binary else res.stdout + res.stderr
        raise RuntimeError(f"{' '.join(cmd)} failed:\n{output.decode(errors='replace')}")
    return res.stdout if binary else res.stdout.decode(errors="replace")


def read_adreno_esp(image, *, usb_fastboot=False):
    """Read native APFS and historical RAM payloads using the ESP's own Data selector."""
    listing = run_mtools(["mdir", "-a", "-b", "-i", str(image), "::/EFI/Q8B/"])
    names = {line.rsplit("/", 1)[-1].upper() for line in listing.splitlines()}
    flags = {name for name in names if name.endswith(".FLAG")}
    if flags != {"AUTO_BOOT.FLAG"} or "FBBOOT.LZ4" in names:
        raise SystemExit("Adreno ESP requires the exclusive resident auto boot flag")
    usb = {name.upper() for name in USB_RESCUE}
    if names & usb != (usb if usb_fastboot else set()):
        raise SystemExit("Adreno ESP and USB Fastboot selection differ")
    if DATA_IMAGE.upper() in names:
        raise SystemExit(f"{DATA_IMAGE} belongs only in the first-install package")

    def read(name):
        return run_mtools(["mcopy", "-i", str(image), f"::/EFI/Q8B/{name}", "-"], binary=True)

    payload = {name: read(name) for name in ADRENO_PAYLOAD}
    selectors = [word for word in payload["BOOT_ARGS.TXT"].split()
                 if word.partition(b"=")[0] in (b"q8b-apfs", b"data-init-empty")]
    has_ramdisk = "SCRATCH-DATA.IMG" in names
    if selectors == [b"q8b-apfs=1"] and not has_ramdisk:
        return payload
    if selectors == [b"data-init-empty=1"] and has_ramdisk:
        payload["scratch-data.img"] = read("scratch-data.img")
        return payload
    raise SystemExit("ESP Data selector and scratch-data.img disagree")


def validate_staged_files(staged, files, *, native=False):
    if not isinstance(files, dict) or (native and files.keys() != staged.keys()):
        raise SystemExit("Unexpected stage manifest entries")
    if native and staged.keys() != set(ADRENO_PAYLOAD):
        raise SystemExit("Unexpected native APFS stage files")
    for name, contents in staged.items():
        entry = files.get(name)
        if (not isinstance(entry, dict) or hashlib.sha256(contents).hexdigest() != entry.get("sha256")
                or ((native or "bytes" in entry) and entry.get("bytes") != len(contents))):
            raise SystemExit(f"Missing or inconsistent staged file {name}")


def read_stage(directory, profile, boot_mode, *, persistent, native):
    """Capture one checked generation before making any FAT writes."""
    flag_name = "AUTO_BOOT.FLAG" if boot_mode == "auto" else "BOOT_XNU.FLAG"
    other_flag = "BOOT_XNU.FLAG" if boot_mode == "auto" else "AUTO_BOOT.FLAG"
    receipt = directory / "manifest.json"
    required = [*KERNEL_FILES, "BOOT_ARGS.TXT"]
    if native or persistent or os.path.lexists(directory / "kernel.macho.gpuaddon"):
        required.append("kernel.macho.gpuaddon")
    has_ramdisk = os.path.lexists(directory / "scratch-data.img")
    if native and has_ramdisk:
        raise SystemExit("Unexpected scratch-data.img in native APFS stage")
    if has_ramdisk or (persistent and not native):
        required.append("scratch-data.img")

    # A legacy loose payload has neither a receipt nor a managed stage flag.
    # A missing receipt during a multi-file replacement must fail closed.
    manifest = None
    if os.path.lexists(directory / other_flag):
        raise SystemExit(f"Unexpected staged boot flag: {other_flag}")
    if native or persistent or os.path.lexists(receipt) or os.path.lexists(directory / flag_name):
        if receipt.is_symlink() or not receipt.is_file():
            raise SystemExit("Expected a regular stage manifest")
        try:
            manifest = json.loads(receipt.read_bytes())
        except ValueError as error:
            raise SystemExit("Invalid stage manifest") from error
        if (not isinstance(manifest, dict) or manifest.get("profile") != profile
                or manifest.get("boot_mode") != boot_mode or manifest.get("flag_file") != flag_name):
            raise SystemExit(f"Restage {profile} for {boot_mode} boot")
        if not native and "dpu_mode" in manifest:
            raise SystemExit("DPU stage requires the adreno-metal standalone profile")
        required.append(flag_name)

    staged = {}
    for name in required:
        path = directory / name
        if path.is_symlink() or not path.is_file():
            raise SystemExit(f"Missing or linked staged file: {path}")
        staged[name] = path.read_bytes()
    if manifest is not None:
        files = manifest.get("files")
        validate_staged_files(staged, files, native=native)
        if (files.keys() != staged.keys() or staged[flag_name] != b"1"
                or manifest.get("boot_args") != staged["BOOT_ARGS.TXT"].decode().removesuffix("\n")):
            raise SystemExit("Inconsistent stage manifest or boot flag")
    return staged, manifest, flag_name


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("--config", type=Path, required=True)
    ap.add_argument("--stage-dir", type=Path, required=True)
    ap.add_argument("--firmware-dir", type=Path, required=True)
    ap.add_argument("--usb-dir", type=Path)
    storage = ap.add_mutually_exclusive_group()
    storage.add_argument("--auto-storage", action="store_true", help="Select UFS or NVMe from the boot ESP's parent")
    storage.add_argument("--nvme", action="store_true", help="Boot directly from an NVMe namespace")
    ap.add_argument("--usb-host", action="store_true")
    ap.add_argument("--out", type=Path, required=True)
    args = resident_package_policy.parse_standalone_args(ap)

    for tool in ("mformat", "mmd", "mcopy", "mdir"):
        if not shutil.which(tool):
            raise SystemExit(f"missing tool: {tool} (install mtools)")

    return build_esp(args)


def build_esp(args, work=None):
    # Legacy callers pass a shared scratch directory. Always assemble in a
    # private workspace on the destination filesystem, even for direct calls.
    receipt = args.out.with_suffix(".json")
    if args.out.name.casefold() == receipt.name.casefold():
        raise SystemExit("ESP image and metadata need distinct output names")
    if args.out.parent.is_symlink():
        raise SystemExit(f"Expected an ESP directory, got a symlink: {args.out.parent}")
    with media_writer(args.out.parent), publication(args.out.parent, commit_last=(receipt.name,)) as staged:
        meta = assemble_esp(args, staged)
        if args.out.name != "esp.img":
            (staged / "esp.img").replace(staged / args.out.name)
        write_receipt(staged / receipt.name, json.dumps(meta, indent=2) + "\n")
    print(f"[esp] PASS: {args.out} ({meta['mib']} MiB, bps={meta['fat_bps']}, mode={meta['boot_mode']}, "
          f"flag={meta['flag_file']}, sha256={meta['sha256'][:16]}...)")
    return 0


def assemble_esp(args, work):
    cfg = image_config(args.config, args.dpu)
    profile = cfg["QCOM_MACOS_BOOT_PROFILE"]
    resident = profile in resident_package_policy.RESIDENT_PROFILES
    native = profile == "adreno-metal"
    nvme = getattr(args, "nvme", False)
    auto = cfg.get("QCOM_MACOS_TARGET_NAME") == RESIDENT_NAME or getattr(args, "auto_storage", False)
    if auto and nvme:
        raise SystemExit("The resident board selects storage from the ESP at boot")
    if (auto or nvme) and not native:
        raise SystemExit("Automatic storage and NVMe require the standalone Adreno and native APFS profile")
    if auto and not args.usb_dir:
        raise SystemExit("--auto-storage requires USB Fastboot rescue files via --usb-dir")
    if args.video and not native:
        raise SystemExit("--video requires adreno-metal")
    esp_mib = int(cfg["QCOM_MACOS_ESP_SIZE_MIB"])
    boot_mode = cfg["QCOM_MACOS_BOOT_MODE"]
    sector_size = int(cfg.get("QCOM_MACOS_SECTOR_SIZE", BLOCK))
    esp_bytes = esp_mib * 1024 * 1024
    if esp_bytes % sector_size != 0:
        raise SystemExit(f"ESP size {esp_bytes} not aligned to {sector_size}")

    qcom_macos_start = args.firmware_dir / "QcomMacosStart.efi"
    darwin_boot = args.firmware_dir / "DarwinBoot.efi"
    if not qcom_macos_start.is_file():
        raise SystemExit(f"missing {qcom_macos_start}")
    if not darwin_boot.is_file():
        raise SystemExit(f"missing {darwin_boot}")
    persistent = native or cfg.get("QCOM_MACOS_WANT_DATA_RAMDISK") == "1"
    staged, manifest, flag_name = read_stage(args.stage_dir, profile, boot_mode, persistent=persistent, native=native)
    if not native and any(word.partition(b"=")[0] in (b"q8b-dpu", b"vmm-hide", b"q8b-apfs",
                                                     b"q8b-disk", b"q8b-nvme", b"q8b-nsid")
                          for word in staged["BOOT_ARGS.TXT"].split()):
        raise SystemExit("DPU and native APFS boot arguments require the adreno-metal standalone profile")
    if not native and b"[q8b-gpu]" in staged["kernel.macho"]:
        raise SystemExit("The Adreno kernel requires the adreno-metal standalone profile")
    if not native and "kernel.macho.gpuaddon" in staged:
        resident_package_policy.validate_sidecars(
            staged["kernel.macho.gpuaddon"], staged["kernel.macho.trustcache"],
            resident=profile == "cpu-metal", display_audio=manifest.get("display_audio", False))
    if args.usb_host and not resident:
        raise SystemExit("USB host requires a standalone graphics image")
    if resident and (not persistent or boot_mode != "auto" or cfg["QCOM_MACOS_FLASH_LAYOUT"] != "standalone"):
        raise SystemExit("Resident graphics require standalone auto boot with persistent Data")
    if native:
        graphics = adreno_stage_metadata(staged, manifest, usb_host=args.usb_host, dpu_mode=args.dpu, video=args.video)
        if auto or nvme:
            marker = AUTO_STORAGE_MARKER if auto else b"[Q8BStart] NVMe nsid="
            if marker not in qcom_macos_start.read_bytes():
                raise SystemExit(f"Rebuild Q8BStart with support for {marker.decode()}")
            # The shared stage has no transport selector. Bind only the private FAT copy.
            selector = resident_package_policy.AUTO_DISK_ARG if auto else resident_package_policy.NVME_ARG
            staged["BOOT_ARGS.TXT"] = f"{graphics['boot_args']} {selector}\n".encode("ascii")
            graphics = adreno_metadata(staged, manifest["original_trustcache"], None,
                                       usb_host=args.usb_host, dpu_mode=args.dpu, video=args.video, nvme=nvme, auto=auto)
    elif persistent:
        files = manifest["files"]
        boot_args = staged["BOOT_ARGS.TXT"].decode().removesuffix("\n")
        params = boot_args.split()
        reserve = 1024
        if ("data-init-empty=1" not in params or f"log-reserve={reserve}" not in params
                or any(s.startswith("data-reset=") for s in params)):
            raise SystemExit("Restage with blank-only Data initialization")
        if resident:
            if (manifest["flag_file"] != "AUTO_BOOT.FLAG" or manifest["boot_args"] != boot_args
                    or sorted(manifest["adt_memory_map"]) != sorted(resident_package_policy.RAM_GRAPHICS_MEMORY_MAP)):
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
        run_mtools(["mcopy", "-i", str(tmp_img), str(qcom_macos_start), "::/EFI/BOOT/BOOTAA64.EFI"])
    qcom_macos_fastboot = args.firmware_dir / "QcomMacosFastboot.efi"
    if cfg.get("QCOM_MACOS_FLASH_LAYOUT") == "standalone" and (not qcom_macos_fastboot.is_file() or not qcom_macos_fastboot.stat().st_size):
        raise SystemExit(f"missing required standalone fastboot image: {qcom_macos_fastboot}")

    if args.usb_dir:
        for name in USB_RESCUE:
            source = args.usb_dir / name
            if not source.is_file() or not source.stat().st_size:
                raise SystemExit(f"Missing or empty USB Fastboot rescue file: {source}")
            run_mtools(["mcopy", "-i", str(tmp_img), str(source), f"::/EFI/Q8B/{name}"])
    for host_name, opt_efi in ESP_APPLICATIONS.items():
        p = args.firmware_dir / host_name
        if p.is_file():
            run_mtools(["mcopy", "-i", str(tmp_img), str(p), f"::/EFI/Q8B/{opt_efi}"])

    run_mtools(["mcopy", "-i", str(tmp_img), str(darwin_boot), "::/EFI/UniXNU/Drivers/DarwinBoot.efi"])
    if b"Q8B NVMe layout v3" in staged["kernel.macho"]:
        notice = "::/EFI/Q8B/NVME-LICENSE.TXT"
        run_mtools(["mcopy", "-i", str(tmp_img), str(NVME_LICENSE), notice])
        license_bytes = run_mtools(["mcopy", "-i", str(tmp_img), notice, "-"], binary=True)
        if not license_bytes or license_bytes != NVME_LICENSE.read_bytes():
            raise SystemExit("NVME-LICENSE.TXT differs from the NVMe controller license")
    for name, contents in staged.items():
        run_mtools(["mcopy", "-i", str(tmp_img), "-", f"::/EFI/Q8B/{name}"], contents)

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
        raise SystemExit("Adreno FAT payload differs from the verified stage")
    if auto or nvme:
        start = run_mtools(["mcopy", "-i", str(tmp_img), "::/EFI/Q8B/Q8BStart.efi", "-"], binary=True)
        fallback = run_mtools(["mcopy", "-i", str(tmp_img), "::/EFI/BOOT/BOOTAA64.EFI", "-"], binary=True)
        if start != fallback or marker not in start:
            raise SystemExit("ESP loader copies differ or lack the requested Q8BStart storage support")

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
    if native:
        meta["layout_version"] = LAYOUT_VERSION
        if auto or nvme:
            storage = {"transport": "auto" if auto else "nvme", "data_mode": "native-apfs"}
        else:
            from legacy_ufs import FULL
            storage = FULL.store()
        meta["storage"] = {**storage, "kernel_sha256": manifest["files"]["kernel.macho"]["sha256"]}
        meta["native_graphics"] = graphics
    elif persistent:
        meta["storage"] = {
            "data_volume_uuid": manifest["data_volume_uuid"],
            "data_sha256": files["scratch-data.img"]["sha256"],
            "kernel_sha256": files["kernel.macho"]["sha256"],
            "data_pages": struct.unpack_from("<Q", staged["scratch-data.img"], 16)[0] // BLOCK,
            "log_reserve_mib": reserve,
        }
    if profile == "cpu-metal":
        meta["cpu_graphics"] = {
            "boot_args": boot_args,
            "addon_sha256": files["kernel.macho.gpuaddon"]["sha256"],
            "trustcache_sha256": files["kernel.macho.trustcache"]["sha256"],
            "original_trustcache_sha256": manifest["original_trustcache"],
            "vroot_sha256": files["kernel.macho.vroot"]["sha256"],
        }
    return meta


if __name__ == "__main__":
    raise SystemExit(main())
