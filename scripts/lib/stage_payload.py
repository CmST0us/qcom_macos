#!/usr/bin/env python3
"""Stage bootable Q8B payload artifacts with strict ADT memory-map <-> sidecar parity verification."""
import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path
from types import SimpleNamespace

import resident_package_policy
from board_config import usb_device_ids
from artifact_publish import media_writer, publication, write_receipt
from ufs_layout import ALIGN, BLOCK, LOG_BLOCKS

REPO_ROOT = Path(__file__).resolve().parents[2]
UNIXNU_DIR = REPO_ROOT / "third_party" / "UniXNU"
BOARD_DIR = REPO_ROOT / "board"
UNIXNU_WORK = UNIXNU_DIR / "out" / "RadxaQ8B" / "macos-27.3-26C5035r" / "RadxaQ8B_macos"
IPSW_DIR = UNIXNU_DIR / "out" / "ipsw" / "26C5035r"
VIDEO_VARIANTS = {
    name + suffix: (name, suffix)
    for name in ("video", "video-radio", "video-radio-h4")
    for suffix in resident_package_policy.VIDEO_ARGUMENTS
}
NATIVE_VARIANTS = {"auth", "motion", "radio", "radio-h4"} | VIDEO_VARIANTS.keys()
OPTIONAL_SIDECARS = ("scratch-data.img", "kernel.macho.gpuaddon", "kernel.macho.trustcache.json",
                     "AUTO_BOOT.FLAG", "BOOT_XNU.FLAG")

sys.path.insert(0, str(UNIXNU_DIR / "scripts"))
from unixnu import config, devicetree  # noqa: E402


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def trial_gpu_runtime(args, kernel):
    # All four trials use the Adreno kernel. Modes 3 and 4 also switch renderers.
    adreno_build = REPO_ROOT / "build/adreno"
    adreno = args.unixnu_out.resolve() == (adreno_build / "unixnu").resolve()
    runtime = args.mount_runtime.resolve()
    mode = 0
    if runtime == (adreno_build / "turnip-runtime/auth").resolve():
        mode = 3
    elif runtime.parent == (adreno_build / "native-runtime").resolve() and runtime.name in NATIVE_VARIANTS:
        mode = 4
    if adreno != (b"[q8b-gpu]" in kernel) or (mode and not adreno):
        raise SystemExit("GPU_MODE runtime, UniXNU tree and kernel marker [q8b-gpu] must match")
    if adreno and (args.profile != "data-resume" or args.boot_mode != "oneshot"
                   or not args.trial_auth or args.memory_mib != 12256):
        raise SystemExit("GPU_MODE requires one-shot data-resume auth with 12256 MiB")
    return mode


def validate_adreno_inputs(unixnu_out, files):
    # The kernel and root policy have independent build receipts. The graphics
    # runtime is checked against the signed addon and original IPSW modules.
    work = unixnu_out / UNIXNU_WORK.relative_to(UNIXNU_DIR / "out")
    kernel = json.loads((work / "kernel/kernel.json").read_bytes())
    policies = json.loads((work / "tree/build/sheng-source-storage/report.json").read_bytes())
    expected = {
        "kernel.macho": kernel["candidate_sha256"],
        "kernel.macho.vroot": policies["policy_bundle_sha256"],
    }
    for name, digest in expected.items():
        if files[name]["sha256"] != digest:
            raise SystemExit(f"Adreno UniXNU build SHA-256 mismatch for {name}")


def validate_install_seed(seed):
    # make-macos-data-seed.py writes these files/record keys only for a
    # configured account, automatic login, or a skipped Setup Assistant.
    if any(marker in seed for marker in (b".AppleSetupDone", b".skipbuddy", b"ShadowHashData",
                                         b"SkipSetupItems", b"kcpassword", b"autoLoginUser")):
        raise SystemExit("Legacy first-install Data seed must be unconfigured")


def seed_volume_uuid(seed):
    from unixnu.runtime import seed_uuid

    size = 10 << 30
    if seed[:24] != struct.pack("<8sIIQ", b"DBRDISK1", 1, BLOCK, size):
        raise SystemExit(f"Data seed must be a {size}-byte DBRDISK1 with 4 KiB pages")
    return seed_uuid(UNIXNU_DIR, SimpleNamespace(read_bytes=lambda: seed))


def stage_packed_data(args, out_dir, kernel):
    if not args.data_ramdisk:
        raise SystemExit(f"{args.profile} requires a packed Data seed")
    if args.data_ramdisk.stat().st_size > 256 * 1024**2:
        raise SystemExit("Packed Data exceeds the DarwinBoot input limit")
    seed = args.data_ramdisk.read_bytes()
    volume = seed_volume_uuid(seed)
    if volume.encode() not in kernel:
        raise SystemExit("Kernel was built for a different Data volume")
    if args.profile != "data-resume" and b"data-init-empty" not in kernel:
        raise SystemExit("Run make data-kernel to build the blank-only Data initializer")
    (out_dir / "scratch-data.img").write_bytes(seed)
    return volume


def parse_adt_node(buf: bytes, off: int = 0, depth=0):
    if off + 8 > len(buf) or depth > 64:
        raise RuntimeError("Truncated or excessively nested ADT node")
    nprops, nchildren = struct.unpack_from("<II", buf, off)
    off += 8
    props = {}
    for _ in range(nprops):
        if off + 36 > len(buf):
            raise RuntimeError("Truncated ADT property header")
        name, terminator, _ = buf[off:off + 32].partition(b"\0")
        if not terminator:
            raise RuntimeError("Unterminated ADT property name")
        key = name.decode()
        plen, = struct.unpack_from("<I", buf, off + 32)
        if key in props or off + 36 + plen > len(buf):
            raise RuntimeError("Duplicate or truncated ADT property")
        val = buf[off + 36:off + 36 + plen]
        off += 36 + ((plen + 3) & ~3)
        props[key] = val
    children = []
    for _ in range(nchildren):
        child, off = parse_adt_node(buf, off, depth + 1)
        children.append(child)
    return (props, children), off


WLAN_NODE = ({"name": b"wlan\0", "compatible": b"radxa,q8b-wlan\0"}, [])
# This node describes the host-facing H4 bridge. USB enumerates the card.
BLUETOOTH_NODE = ({"name": b"bluetooth\0", "device_type": b"bluetooth\0",
                   "compatible": b"radxa,q8b-bt-h4\0",
                   "transport-encoding": struct.pack("<I", 1),
                   "transport-speed": struct.pack("<I", 115200)}, [])


def bluetooth_options(tree):
    """Configure external HCI discovery in the disposable DarwinBoot CHRP bank."""
    chosen = [props for props, _ in tree[1] if props.get("name") == b"chosen\0"]
    proxy = dict(devicetree.empty_nvram_proxy())
    if len(chosen) != 1 or any(chosen[0].get(key) != value for key, value in proxy.items()):
        raise SystemExit("BT_MODE=auto requires an empty volatile NVRAM proxy")
    bank = bytearray(proxy["nvram-proxy-data"])
    # The pinned UniXNU image starts its common partition at byte 32.
    # XNU's CHRP v1 encodes a run of n zero bytes as 0xff n.
    # There is no built-in Bluetooth part or previous selection in this RAM boot.
    entries = (b"bluetoothHostControllerSwitchBehavior=always\0"
               b"bluetoothInternalControllerInfo=\xff\x0e\0"
               b"bluetoothExternalDongleFailed=\xff\x01\0")
    if (len(bank) != 8192 or bank[36:48].rstrip(b"\0") != b"common" or
            struct.unpack_from("<H", bank, 34)[0] != 129 or any(bank[48:2096])):
        raise SystemExit("Unexpected CHRP common partition layout")
    bank[48:48 + len(entries)] = entries
    struct.pack_into("<I", bank, 16, zlib.adler32(bank[20:]))
    chosen[0]["nvram-proxy-data"] = bytes(bank)


def radio_adt(adt, *, wlan, h4, auto_usb=False):
    """Publish the Wi-Fi service and, for H4 builds, the Bluetooth endpoint."""
    if not (wlan or h4 or auto_usb):
        return adt
    if auto_usb and h4:
        raise SystemExit("Automatic USB selection conflicts with H4")
    tree, end = parse_adt_node(adt)
    buses = [node for node in tree[1] if node[0].get("name") == b"arm-io\0"]
    if end != len(adt) or len(buses) != 1:
        raise SystemExit("Q8B radio requires a single arm-io bus in the staged device tree")
    children = buses[0][1]
    existing = [node for node in children if node[0].get("name") in (b"wlan\0", b"bluetooth\0")]
    wanted = []
    if wlan:
        wanted.append(WLAN_NODE)
    if h4:
        wanted.append(BLUETOOTH_NODE)
    # A commissioning copy may already carry either or both nodes.
    if existing and not (wlan and h4 and existing in ([WLAN_NODE], [BLUETOOTH_NODE])):
        raise SystemExit("Q8B radio found a conflicting arm-io radio node")

    def encode(node):
        props, nested = node
        name = props["name"].removesuffix(b"\0").decode()
        fields = [(key, value) for key, value in props.items() if key != "name"]
        return devicetree.node(name, fields, [encode(child) for child in nested])

    if encode(tree) != adt:
        raise SystemExit("Cannot reproduce the staged device tree before adding radio nodes")
    if auto_usb:
        bluetooth_options(tree)
    children.extend(node for node in wanted if node not in existing)
    return encode(tree)


def memory_map_keys(adt_bytes: bytes, memory_mib=None, *, native=False, legacy=False, network=False,
                    bluetooth=False) -> set[str]:
    tree, end = parse_adt_node(adt_bytes)
    if end != len(adt_bytes):
        raise RuntimeError(f"ADT trailing bytes: parsed {end}, total {len(adt_bytes)}")
    if network or bluetooth:
        buses = [children for props, children in tree[1] if props.get("name") == b"arm-io\0"]
        if len(buses) != 1:
            raise RuntimeError("Missing unique arm-io bus")
        for enabled, required in ((network, WLAN_NODE), (bluetooth, BLUETOOTH_NODE)):
            name = required[0]["name"]
            if enabled and [node for node in buses[0] if node[0].get("name") == name] != [required]:
                raise RuntimeError(f"Expected a unique /arm-io/{name[:-1].decode()} node")
    chosen = [node for node in tree[1] if node[0].get("name") == b"chosen\0"]
    if len(chosen) != 1:
        raise RuntimeError("ADT requires a unique /chosen node")
    props, children = chosen[0]
    maps = [p for p, _ in children if p.get("name") == b"memory-map\0"]
    if len(maps) != 1:
        raise RuntimeError("ADT requires a unique /chosen/memory-map")
    if memory_mib and (props.get("darwinboot-memory-size") != struct.pack("<Q", memory_mib << 20)
                       or props.get("darwinboot-memory-excluded") != bytes(64 * 16)):
        raise RuntimeError("ADT memory span or EFI exclusion table mismatch")
    keys = maps[0].keys() - {"name"}
    if native:
        # The board DTS describes the low 2 GiB bank. EFI selects the actual
        # contiguous kernel window and fills these empty tables at handoff.
        expected = resident_package_policy.RAM_GRAPHICS_MEMORY_MAP if legacy else resident_package_policy.GRAPHICS_MEMORY_MAP
        if (memory_mib != resident_package_policy.ADRENO_MEMORY_MIB or keys != expected
                or props.get("dram-base") != struct.pack("<Q", 0x80000000)
                or props.get("dram-size") != struct.pack("<Q", 0x80000000)
                or props.get("darwinboot-memory-outside") != bytes(64 * 16)
                or props.get("darwinboot-loader-inputs") != bytes(64)
                or {"darwinboot-memory-floor", "darwinboot-memory-outside-kept", "ephemeral-storage"} & props.keys()
                or any(maps[0][key] != bytes(16) for key in keys)):
            raise RuntimeError("Invalid Adreno ADT DRAM range or loader memory map")
    return keys


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    ap.add_argument("--profile", required=True,
                    choices=("single", "smp", "data-init", "data-resume", *resident_package_policy.RESIDENT_PROFILES))
    ap.add_argument("--boot-args", required=True)
    ap.add_argument("--boot-mode", default="oneshot", choices=("auto", "oneshot"))
    ap.add_argument("--kernel", type=Path, default=UNIXNU_WORK / "kernel" / "kernel.macho")
    ap.add_argument("--vroot", type=Path, default=UNIXNU_WORK / "tree" / "build" / "sheng-source-storage" / "root-policies.bin")
    ap.add_argument("--trust-cache", type=Path, default=None, help="Pre-built trustcache bundle; omit to bundle IPSW trust caches")
    ap.add_argument("--data-ramdisk", type=Path, default=None, help="Data ramdisk for development profiles")
    ap.add_argument("--mount-runtime", type=Path, help="Q8B APFS helper and its matching trust bundle")
    ap.add_argument("--usb-host", action="store_true", help="Enable USB-A on the standalone graphics desktop")
    ap.add_argument("--network", action="store_true", help="Enable native Wi-Fi and the two TC9563 ports")
    ap.add_argument("--bluetooth", action="store_true", help="Enable USB Bluetooth and the native H4 bridge")
    ap.add_argument("--typec", action="store_true", help="Require the USB-C connector manager")
    ap.add_argument("--usb-device-id", type=usb_device_ids, metavar="VVVV:PPPP",
                    help="Board owner USB peripheral VID and PID")
    ap.add_argument("--display-audio", action="store_true", help="Install the HDMI and USB-C audio HAL")
    diagnostic = ap.add_mutually_exclusive_group()
    diagnostic.add_argument("--trial-bootlog", action="store_true", help="Stage the one-shot RAM log collector")
    diagnostic.add_argument("--trial-account", action="store_true", help="Stage the one-shot RAM account observer")
    diagnostic.add_argument("--trial-auth", action="store_true", help="Stage one-shot account and login log observers")
    ap.add_argument("--unixnu-out", type=Path, default=UNIXNU_DIR / "out")
    ap.add_argument("--unique-chip-id", default="00000001")
    ap.add_argument("--memory-mib", choices=(6144, 12256), type=int, help="Fixed Q8B memory span")
    ap.add_argument("--out-dir", type=Path, default=None)
    args = resident_package_policy.parse_standalone_args(ap)

    resident = args.profile in resident_package_policy.RESIDENT_PROFILES
    native = args.profile == "adreno-metal"
    if native and args.data_ramdisk is not None:
        raise SystemExit("adreno-metal uses native APFS Data and rejects --data-ramdisk")
    if not native and any(word.partition("=")[0] == "q8b-apfs" for word in args.boot_args.split()):
        raise SystemExit("q8b-apfs requires the resident adreno-metal profile")
    if args.video and not native:
        raise SystemExit("--video requires the resident adreno-metal profile")
    if (args.typec or args.display_audio) and not resident:
        raise SystemExit("Board connector and audio capabilities require a desktop payload")
    if args.usb_device_id and not args.typec:
        raise SystemExit("--usb-device-id requires --typec")
    if args.bluetooth and not args.usb_host:
        raise SystemExit("--bluetooth requires --usb-host")
    if args.network or args.bluetooth or args.display_audio:
        if args.mount_runtime is None:
            raise SystemExit("Missing resident service runtime")
        args.mount_runtime /= resident_package_policy.resident_runtime_name(args.network, args.bluetooth,
                                                                                  args.display_audio)
    resident_package_policy.validate_dpu_mode(args.dpu, native=native)
    stage_name = args.profile
    if args.usb_host and (args.dpu or args.video):
        stage_name += "-host"
    if args.dpu:
        stage_name += f"-dpu{args.dpu}"
    if args.video:
        stage_name += "-vpu"
    out_dir = args.out_dir or (REPO_ROOT / "build" / "stage" / stage_name)
    if out_dir.is_symlink():
        raise SystemExit(f"Expected a stage directory, got a symlink: {out_dir}")
    with media_writer(out_dir), publication(out_dir, commit_last=("manifest.json",),
                                            optional=OPTIONAL_SIDECARS) as staged:
        mm_keys = build_stage(args, staged, resident=resident, native=native)
    print(f"[stage] PASS: {out_dir} (memory-map={sorted(mm_keys)})")
    return 0


def build_stage(args, out_dir, *, resident, native):
    if not args.kernel.is_file():
        raise SystemExit(f"missing kernel: {args.kernel}")
    if not args.vroot.is_file():
        raise SystemExit(f"missing vroot bundle: {args.vroot}")
    if "armcpu-spi-ipi=1" in args.boot_args.split():
        raise SystemExit("REFUSED: armcpu-spi-ipi=1 is invalid on SC8280XP (max_intid=992)")
    if "native-ufs-coherent=0" not in args.boot_args.split():
        raise SystemExit("REFUSED: native-ufs-coherent=0 is required to keep CB[0] bypass read-only")
    selectors = resident_package_policy.SCANOUT_SELECTORS | resident_package_policy.RADIO_SELECTORS | {"q8b-gpu", "q8b-metal", "q8b-usb", "q8v"}
    if any(word.partition("=")[0] in selectors for word in args.boot_args.split()):
        raise SystemExit("Display, USB and radio selectors must come from the graphics profile or one-shot packer")

    if args.usb_host and not resident:
        raise SystemExit("USB_HOST=1 requires a resident graphics profile")
    if (args.trial_bootlog or args.trial_account or args.trial_auth) and (
            args.profile != "data-resume" or args.boot_mode != "oneshot"):
        raise SystemExit("Diagnostic jobs require a one-shot data-resume trial")
    persistent = args.profile in ("data-init", "data-resume") or resident
    if resident and args.boot_mode != "auto":
        raise SystemExit("Standalone graphics profiles require auto boot")
    if native:
        if args.memory_mib not in (None, resident_package_policy.ADRENO_MEMORY_MIB):
            raise SystemExit("adreno-metal requires a fixed 12256 MiB window")
        args.memory_mib = resident_package_policy.ADRENO_MEMORY_MIB
    if persistent:
        if not args.mount_runtime or args.trust_cache:
            raise SystemExit("Persistent Data requires the mount runtime and its own trust cache")
        kernel = args.kernel.read_bytes()
        if args.typec and resident_package_policy.TYPEC_MARKER not in kernel:
            raise SystemExit("The selected board requires the Type-C connector manager")
        if args.display_audio and resident_package_policy.DISPLAY_AUDIO_MARKER not in kernel:
            raise SystemExit("The selected board requires the display audio service")
        if not native:
            data_uuid = stage_packed_data(args, out_dir, kernel)
        gpu_mode = resident_package_policy.RESIDENT_PROFILES[args.profile] if resident else trial_gpu_runtime(args, kernel)
        variant = args.mount_runtime.resolve().name if gpu_mode == 4 and not resident else ""
        video = variant in VIDEO_VARIANTS
        variant, suffix = VIDEO_VARIANTS.get(variant, (variant, ""))
        video_4k60 = suffix.startswith(resident_package_policy.VIDEO_4K60_SUFFIX)
        video_hdr10 = suffix == resident_package_policy.VIDEO_HDR10_SUFFIX
        motion = variant == "motion"
        if video:
            resident_package_policy.validate_video_kernel(kernel, video_4k60=video_4k60, video_hdr10=video_hdr10)
        radio_h4 = variant in ("radio-h4", "video-radio-h4")
        radio = radio_h4 or variant in ("radio", "video-radio")
        if radio:
            resident_package_policy.validate_radio_kernel(kernel, h4=radio_h4)
        if args.trial_auth:
            resident_package_policy.validate_auth_kernel(kernel)
        if any(a.startswith(("data-reset=", "log-reserve=")) for a in args.boot_args.split()):
            raise SystemExit("Data reset and log reserve overrides are forbidden")
        reserve = LOG_BLOCKS // ALIGN if native else 1024
        args.boot_args += f" log-reserve={reserve} apfs-boot-shim=1"
        if resident:
            resident_package_policy.validate_kernel(kernel, usb_host=args.usb_host, gpu_mode=gpu_mode,
                                          dpu_mode=args.dpu, video=args.video)
            # Leave the GOP exclusively to the compositor.
            args.boot_args = args.boot_args.replace("vc-text=1", "vc-text=0")
            if native:
                args.boot_args = " ".join(word for word in args.boot_args.split() if word != "serial=3")
            args.boot_args += " " + resident_package_policy.graphics_args(gpu_mode, args.dpu, bluetooth=args.bluetooth)
            if args.usb_host:
                args.boot_args += " q8b-usb=1"
            if args.video:
                args.boot_args += " q8v=1"
            if args.network or args.bluetooth:
                # Use BootWatchdogPolicy and NativeLegacyDisplay defaults to leave
                # room for the firmware's disk identity and boot receipt.
                omit = {"acm_fastsim=1", "kernel_stack_pages=2", "-enable_kprintf_spam",
                        "offline-legacy-pm=1", "offline-legacy-validate=1"}
                words = [word for word in args.boot_args.split() if word not in omit]
                if args.network:
                    words.extend(resident_package_policy.NETWORK_ARGS)
                if args.bluetooth:
                    resident_package_policy.validate_h4_kernel(kernel)
                    words.extend(resident_package_policy.BLUETOOTH_ARGS)
                args.boot_args = " ".join(words)
            resident_package_policy.validate_boot_args(args.boot_args, usb_host=args.usb_host, gpu_mode=gpu_mode,
                                             dpu_mode=args.dpu, video=args.video)
    elif args.mount_runtime:
        raise SystemExit("The APFS runtime requires a persistent Data profile")

    if persistent:
        (out_dir / "kernel.macho").write_bytes(kernel)
        del kernel
    else:
        shutil.copyfile(args.kernel, out_dir / "kernel.macho")
    shutil.copyfile(args.vroot, out_dir / "kernel.macho.vroot")

    trust_out = out_dir / "kernel.macho.trustcache"
    runtime = args.mount_runtime
    if runtime:
        args.trust_cache = runtime / trust_out.name
        addon = "kernel.macho.gpuaddon"
        if resident:
            # Desktop commands are available on demand, independent of GPU and network drivers.
            subprocess.run([sys.executable, "-B", UNIXNU_DIR / "scripts/addon-add-dir.py",
                            runtime / addon, out_dir / addon, "Library/Scripts", BOARD_DIR / "runtime/desktop"],
                           check=True)
        else:
            shutil.copyfile(runtime / addon, out_dir / addon)
    if args.trust_cache is not None:
        if not args.trust_cache.is_file():
            raise SystemExit(f"missing trust cache: {args.trust_cache}")
        shutil.copyfile(args.trust_cache, trust_out)
        if resident:
            original_trust = resident_package_policy.validate_runtime(out_dir, runtime / "original.trustcache",
                                                            gpu_mode=gpu_mode, dpu_mode=args.dpu, network=args.network,
                                                            bluetooth=args.bluetooth, display_audio=args.display_audio)
        elif runtime:
            original_trust = sha256_file(runtime / "original.trustcache")
            trust = trust_out.read_bytes()
            resident_package_policy.validate_sidecars((out_dir / "kernel.macho.gpuaddon").read_bytes(), trust,
                                            motion=motion, radio=radio, video=video, video_4k60=video_4k60,
                                            video_hdr10=video_hdr10, bt="h4" if radio_h4 else "probe",
                                            activation=args.trial_bootlog, login=args.trial_account,
                                            auth=args.trial_auth, gpu_mode=gpu_mode)
            if gpu_mode:
                resident_package_policy.validate_original_trust(trust, original_trust)
    else:
        ipsw_tcs = [
            IPSW_DIR / "141-22106-021.dmg.trustcache",
            IPSW_DIR / "141-22145-021.dmg.aea.trustcache",
            IPSW_DIR / "141-22233-021.dmg.aea.trustcache",
        ]
        for tc in ipsw_tcs:
            if not tc.is_file():
                raise SystemExit(f"missing IPSW trust cache: {tc}")
        subprocess.run(
            [sys.executable, str(UNIXNU_DIR / "scripts" / "bundle-ipsw-trust.py"), str(trust_out), *[str(p) for p in ipsw_tcs]],
            check=True,
        )

    has_ramdisk = args.data_ramdisk is not None
    if has_ramdisk and not persistent:
        if not args.data_ramdisk.is_file():
            raise SystemExit(f"missing data ramdisk: {args.data_ramdisk}")
        shutil.copyfile(args.data_ramdisk, out_dir / "scratch-data.img")

    ctx_args = SimpleNamespace(
        command="payload",
        config=None,
        device=str(BOARD_DIR),
        out=str(args.unixnu_out.resolve()),
        target=None,
        jobs=None,
        os=None,
        local_module=None,
        local=None,
    )
    ctx = config.Context(ctx_args)
    if args.usb_device_id:
        vendor, product = args.usb_device_id
        chosen = ctx.board["adt"]["chosen"]["u32"]
        chosen["usb-device-vendor-id"] = vendor
        chosen["usb-device-product-id"] = product
    if args.memory_mib:
        # The tested 16 GiB board has a separate bank at 0x800000000.
        # Use only the lower contiguous window. DarwinBoot constructs the
        # exclusion list from the final EFI map after allocating the image.
        adt_config = ctx.board["payload"]["adt"]
        if ((not native and (args.profile != "data-resume" or args.boot_mode != "oneshot")) or
                "window-auto=0" not in args.boot_args.split() or
                adt_config.get("owned_memory_excluded_ranges") != 64):
            raise SystemExit("Fixed memory requires Adreno auto or one-shot resume with EFI range exclusions")
        adt_config["owned_memory_size"] = hex(args.memory_mib << 20)
    dtb = devicetree.compile_hardware(ctx)
    adt = devicetree.generate(
        dtb,
        ctx.board,
        unique_chip_id=args.unique_chip_id,
        data=has_ramdisk,
        trust=True,
        addon=bool(runtime),
        root_policies=True,
    )
    if args.network or args.bluetooth:
        adt = radio_adt(adt, wlan=args.network, h4=args.bluetooth)
    adt_path = out_dir / "kernel.macho.adt"
    adt_path.write_bytes(adt)

    # Verify AdtSidecarConsistency invariant (BootPipelineLifecycle.tla)
    mm_keys = memory_map_keys(adt, args.memory_mib, native=native, network=args.network, bluetooth=args.bluetooth)
    expected_keys = {"TrustCache", "RootPolicies"}
    if runtime:
        expected_keys.add("GpuAddon")
    if has_ramdisk:
        expected_keys.add("PackedRAMDisk" if ctx.board["payload"]["adt"].get("packed_data_ramdisk") else "RAMDisk")
    if mm_keys != expected_keys:
        raise SystemExit(f"ADT memory-map mismatch: got {sorted(mm_keys)}, expected {sorted(expected_keys)}")
    if (out_dir / "kernel.macho.gpuaddon").exists() != ("GpuAddon" in mm_keys):
        raise SystemExit("ADT GpuAddon sidecar parity violated")
    if (out_dir / "scratch-data.img").exists() != has_ramdisk:
        raise SystemExit("ADT Data sidecar parity violated")

    (out_dir / "BOOT_ARGS.TXT").write_text(args.boot_args.strip() + "\n", encoding="utf-8")
    flag_name = "AUTO_BOOT.FLAG" if args.boot_mode == "auto" else "BOOT_XNU.FLAG"
    (out_dir / flag_name).write_text("1", encoding="utf-8")

    files = {}
    for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot", "BOOT_ARGS.TXT", flag_name):
        p = out_dir / name
        files[name] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}
    if has_ramdisk:
        p = out_dir / "scratch-data.img"
        files["scratch-data.img"] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}
    if runtime:
        p = out_dir / "kernel.macho.gpuaddon"
        files[p.name] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}

    manifest = {
        "profile": args.profile,
        "boot_mode": args.boot_mode,
        "flag_file": flag_name,
        "boot_args": args.boot_args.strip(),
        "adt_memory_map": sorted(mm_keys),
        "unique_chip_id": args.unique_chip_id,
        "files": files,
    }
    if runtime:
        manifest["original_trustcache"] = original_trust
        if not native:
            manifest["data_volume_uuid"] = data_uuid
        if motion:
            manifest["motion_test"] = True
        if video_hdr10:
            manifest.update(resident_package_policy.VIDEO_HDR10)
        elif video_4k60:
            manifest.update(resident_package_policy.VIDEO_4K60)
        elif video:
            manifest["video_test"] = True
        if radio:
            manifest["radio_test"] = True
        if radio_h4:
            manifest["radio_h4_userland"] = True
    if args.memory_mib:
        manifest["memory_mib"] = args.memory_mib
    if native:
        validate_adreno_inputs(args.unixnu_out, files)
        manifest.update(gpu_mode=gpu_mode,
                        addon_files=resident_package_policy.resident_file_count(args.network, args.bluetooth,
                                                                                args.display_audio))
        if args.dpu:
            manifest["dpu_mode"] = args.dpu
        if args.video:
            manifest["video"] = True
    if args.typec:
        manifest["typec"] = True
    if args.display_audio:
        manifest["display_audio"] = True
    write_receipt(out_dir / "manifest.json", json.dumps(manifest, indent=2) + "\n")
    return mm_keys


if __name__ == "__main__":
    raise SystemExit(main())
