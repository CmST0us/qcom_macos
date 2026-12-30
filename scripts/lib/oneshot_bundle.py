#!/usr/bin/env python3
"""Pack the dual-boot Q8B trial as one consumable BOOT_XNU.FLAG."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import secrets
import struct
import subprocess
import sys
from types import SimpleNamespace
import zlib

from trial_lock import TRIAL, pending_trial
from display_log_decoder import FIXED_WINDOW_ARGS
from ram_trial_binding import configured_seed, snapshot_mode
from persistent_signin_check import persistent_login
from resident_package_policy import (METAL_CONTENTS, RADIO_BT, RADIO_PRELOAD, RADIO_SELECTORS, SCANOUT_SELECTORS, radio_trial, scanout_args,
                           validate_auth_kernel, validate_dpu_kernel, validate_dpu_mode,
                           validate_gpu_addon as validate_gpu_addon, validate_original_trust,
                           validate_radio_kernel, validate_renderer, validate_sidecars, validate_video_kernel,
                           video_4k60_profile, video_hdr10_profile, video_trial)

TOP = Path(__file__).resolve().parents[2]
UNIXNU = TOP / "third_party/UniXNU"
LZ4 = TOP / "third_party/lz4/lib"
sys.path.insert(0, str(UNIXNU / "drivers/DarwinBoot/Test"))
sys.path.insert(0, str(UNIXNU / "scripts"))
import packed_ramdisk  # noqa: E402
from unixnu import devicetree  # noqa: E402
from unixnu.runtime import seed_uuid  # noqa: E402


def ram_volume_uuid(original, candidate, extents, first_install, metadata=None):
    # A scan for distinct UUIDs alone misses two active slots with the same
    # UUID. Check the active mapping even for apparent single-volume trials.
    nx = extents[0][1] if extents and extents[0][0] == 0 else b""
    multiple = nx[32:36] == b"NXSB" and sum(bool(oid) for oid in struct.unpack_from("<100Q", nx, 184)) > 1
    if multiple and not first_install:
        raise SystemExit("Multiple APFS volumes require a first-install RAM trial")
    if not first_install:
        return seed_uuid(UNIXNU, SimpleNamespace(read_bytes=lambda: candidate))
    from apfs_seed_layout import trial_layout
    try:
        volume, layout = trial_layout(original, candidate, allow_sibling=True, allow_group=True, allow_role=True)
    except ValueError as error:
        raise SystemExit(f"Invalid first-install APFS layout: {error}") from error
    if metadata is not None:
        metadata["ram_layout"] = layout
    return volume


def compress(data, directory):
    # Use the same pinned source as the loader. A single HC block leaves
    # enough room for the Data seed on the 256 MiB development ESP.
    libpath = directory / "libq8b-lz4.so"
    subprocess.run([os.getenv("CC", "cc"), "-O2", "-fPIC",
                    "-dynamiclib" if sys.platform == "darwin" else "-shared",
                    LZ4 / "lz4.c", LZ4 / "lz4hc.c", "-o", libpath], check=True)
    lib = ctypes.CDLL(str(libpath))
    args = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    lib.LZ4_compress_HC.argtypes = args + [ctypes.c_int]
    lib.LZ4_decompress_safe.argtypes = args
    buffer = ctypes.create_string_buffer(lib.LZ4_compressBound(len(data)))
    n = lib.LZ4_compress_HC(data, buffer, len(data), len(buffer), 9)
    if n <= 0:
        raise SystemExit("LZ4 compression failed")
    check = ctypes.create_string_buffer(len(data))
    if lib.LZ4_decompress_safe(buffer, check, n, len(check)) != len(data) or check.raw != data:
        raise SystemExit("LZ4 round trip failed")
    return buffer[:n]


def pack(stage, out, seconds, display=False, delta_base=None, session="persistent", uart=False, trace=False,
         ram_seed=None, *, first_install=False, snapshot=None, usb=False, gpu=0, dpu=0, bt="probe", wlan=False,
         lan=False):
    with pending_trial(out) as work:
        build_payload(stage, work, seconds, display, delta_base, session, uart, trace, ram_seed,
                      first_install, snapshot, usb=usb, gpu=gpu, dpu=dpu, bt=bt, wlan=wlan, lan=lan)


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
    """Describe only the MT7925 services exported by this one-shot kernel."""
    if not (wlan or h4 or auto_usb):
        return adt
    if auto_usb and h4:
        raise SystemExit("M6 automatic USB selection conflicts with H4")
    from stage_payload import parse_adt_node

    tree, end = parse_adt_node(adt)
    buses = [node for node in tree[1] if node[0].get("name") == b"arm-io\0"]
    if end != len(adt) or len(buses) != 1:
        raise SystemExit("M6 radio requires a single arm-io bus in the staged device tree")
    children = buses[0][1]
    if any(props.get("name") in (b"wlan\0", b"bluetooth\0") for props, _ in children):
        raise SystemExit("M6 radio found a conflicting arm-io radio node")

    def encode(node):
        props, nested = node
        name = props["name"].removesuffix(b"\0").decode()
        fields = [(key, value) for key, value in props.items() if key != "name"]
        return devicetree.node(name, fields, [encode(child) for child in nested])

    if encode(tree) != adt:
        raise SystemExit("Cannot reproduce the staged device tree before adding radio nodes")
    if auto_usb:
        bluetooth_options(tree)
    if wlan:
        children.append(({"name": b"wlan\0", "compatible": b"mediatek,mt7925\0"}, []))
    if h4:
        # The host-facing serial endpoint defaults to 115200. The physical
        # transport behind the existing USB hub still operates at USB speed.
        children.append(({"name": b"bluetooth\0", "device_type": b"bluetooth\0",
                          "compatible": b"mediatek,mt7925-bt\0",
                          "transport-encoding": struct.pack("<I", 1),
                          "transport-speed": struct.pack("<I", 115200)}, []))
    return encode(tree)


def build_payload(stage, work, seconds, display, delta_base, session, uart, trace, ram_seed, first_install=False,
                  snapshot=None, *, usb=False, gpu=0, dpu=0, bt="probe", wlan=False, lan=False):
    if type(gpu) is not int or gpu not in range(5):
        raise SystemExit("GPU_MODE must be 0, 1, 2, 3 or 4")
    validate_dpu_mode(dpu, native=gpu == 4, trial=True)
    meta = json.loads((stage / "manifest.json").read_text())
    motion = meta.get("motion_test", False)
    if type(motion) is not bool or (motion and (gpu != 4 or dpu not in (2, 3) or not ram_seed
                                                or first_install or snapshot or session != "setup")):
        raise SystemExit("Motion requires direct scanout and a configured, transient RAM desktop")
    radio = meta.get("radio_test", False)
    video = meta.get("video_test", False)
    if type(video) is not bool or (video and (gpu != 4 or motion or snapshot or session != "setup")):
        raise SystemExit("VIDEO_CODEC requires native Metal and an independent RAM trial")
    try:
        video_4k60 = video_4k60_profile(meta)
        video_hdr10 = video_hdr10_profile(meta)
    except ValueError as error:
        raise SystemExit(str(error)) from error
    radio_h4 = meta.get("radio_h4_userland", False)
    if type(radio) is not bool or (radio and (gpu != 4 or not usb or motion)):
        raise SystemExit("RADIO_TRIAL requires GPU_MODE=4 and USB_HOST=1 without motion")
    if type(radio_h4) is not bool or (radio_h4 and not radio):
        raise SystemExit("radio-h4 runtime requires a staged RADIO_TRIAL trial")
    if bt not in RADIO_BT or type(wlan) is not bool:
        raise SystemExit("BT_MODE must be probe, usb, load, auto or h4 and WLAN_PROBE must be a boolean")
    if radio and radio_h4 != (bt == "h4"):
        raise SystemExit("BT_MODE=h4 requires the radio-h4 runtime and cannot be used with other BT_MODE modes")
    if type(lan) is not bool:
        raise SystemExit("LAN_PROBE must be a boolean")
    usb_bt = RADIO_BT[bt] is not None
    if (usb_bt or wlan or lan) and not radio:
        raise SystemExit("BT_MODE hardware modes, WLAN_PROBE=1 and LAN_PROBE=1 require a staged RADIO_TRIAL trial")
    if meta["profile"] not in ("data-init", "data-resume") or "PackedRAMDisk" not in meta["adt_memory_map"]:
        raise SystemExit("Stage an M3b profile with a packed Data seed")
    # Another invocation can restage the same directory while a pack is running.
    # Only consume the bytes that passed this invocation's manifest check.
    staged = {}
    for name, entry in meta["files"].items():
        payload = (stage / name).read_bytes()
        if hashlib.sha256(payload).hexdigest() != entry["sha256"]:
            raise SystemExit(f"Staging checksum mismatch for {name}")
        staged[name] = payload
    kernel = staged["kernel.macho"]
    validate_dpu_kernel(kernel, dpu)
    kernel_target = "adreno-kernel" if gpu else "data-kernel"
    if (usb or gpu) and (meta.get("boot_mode") != "oneshot" or session != "setup" or not uart
                         or not display or not delta_base or snapshot):
        raise SystemExit("USB_HOST and GPU_MODE require one-shot RAM graphics with UART and no snapshot")
    if usb and b"[q8b-usb]" not in kernel:
        raise SystemExit(f"Rebuild {kernel_target} with USB host support (missing [q8b-usb])")
    if radio:
        validate_radio_kernel(kernel, wlan=wlan, h4=bt == "h4", lan=lan)
        if bt == "auto" and b"[q8b-bt] match=external" not in kernel:
            raise SystemExit("Rebuild radio-kernel for automatic MT7925 discovery")
    if gpu and (trace != "auth" or meta.get("memory_mib") != 12256 or meta["profile"] != "data-resume"):
        raise SystemExit("GPU_MODE requires an data-resume auth trial with 12256 MiB")
    if (b"[q8b-gpu]" in kernel) != bool(gpu):
        raise SystemExit(f"Kernel marker [q8b-gpu] does not match GPU_MODE={gpu}, restage with {kernel_target}")
    adt = staged["kernel.macho.adt"]
    if radio:
        adt = radio_adt(adt, wlan=wlan, h4=bt == "h4", auto_usb=bt == "auto")
    seed = staged["scratch-data.img"]
    logical, regions = packed_ramdisk.regions(seed)
    identity = packed_ramdisk.seed_identity(logical, regions)
    # Bind UniXNU's path-based reader to the verified bytes, even during restaging.
    volume_uuid = seed_uuid(UNIXNU, SimpleNamespace(read_bytes=lambda: seed))
    if volume_uuid != meta.get("data_volume_uuid", volume_uuid):
        raise SystemExit("Data volume UUID differs from the staging manifest")
    if volume_uuid.encode("ascii") not in kernel:
        raise SystemExit("Rebuild the kernel with this Data volume UUID")
    if logical != 10 * 1024**3:
        raise SystemExit("The dual-boot M3b layout requires a 10 GiB Data seed")
    # Keep the original seed in the persisted header checks. Only substitute
    # the RAM image in the one-shot payload, after verifying its own UUID.
    ram_metadata = {}
    if first_install and (ram_seed is None or trace not in ("login", "auth")):
        raise SystemExit("An alternate first-install volume requires a RAM seed and login or auth diagnostics")
    if ram_seed is not None:
        if session != "setup" or meta.get("boot_mode") != "oneshot" or b"[q8b-seed] identity=" not in kernel:
            raise SystemExit("A separate Data seed requires a one-shot RAM setup and a seed-reporting kernel")
        alternate = ram_seed.read_bytes()
        size, extents = packed_ramdisk.regions(alternate)
        if size != logical or ram_volume_uuid(seed, alternate, extents, first_install, ram_metadata) != volume_uuid:
            raise SystemExit("Configured RAM Data size or APFS volume UUID does not match this kernel")
        ram_metadata.update(ram_seed_identity=packed_ramdisk.seed_identity(size, extents),
                            ram_seed_sha256=hashlib.sha256(alternate).hexdigest(),
                            store_seed_sha256=hashlib.sha256(seed).hexdigest())
        seed = alternate
    request = secrets.randbits(32)
    tag = f"q8b-{request:08x}"
    base = staged["BOOT_ARGS.TXT"].decode("ascii").strip()
    if any(word.partition("=")[0] == "q8s" for word in base.split()):
        raise SystemExit("Restage without a snapshot selector")
    if any(word.partition("=")[0] == "lab" for word in base.split()):
        raise SystemExit("Restage without a preset lab volume")
    if first_install:
        # The account observer still has to see an empty directory first.
        ram_metadata["ram_first_install"] = True
    elif ram_seed is not None and trace in ("login", "auth"):
        # Only the account observer interprets lab. Other trace modes
        # use the independently measured logical seed and need no extra flag.
        base += " lab=1"
    init_args = [s for s in base.split() if s.startswith(("data-reset=", "data-init-empty="))]
    if init_args != (["data-init-empty=1"] if meta["profile"] == "data-init" else []):
        raise SystemExit("Restage M3b with matching blank-only initialization or resume parameters")
    if "log-reserve=1024" not in base.split():
        raise SystemExit("Restage with the 1024 MiB log reservation")
    large = meta.get("memory_mib") == 12256
    signin = session == "signin"
    if signin and (trace != "auth" or not large or not uart or not delta_base or not display
                   or meta["profile"] != "data-resume" or seconds < 100
                   or b"[Q8B] persistent login period=" not in kernel):
        raise SystemExit("TRIAL_SESSION=signin requires the UFS login kernel, auth, UART, 12256 MiB and >=100s")
    if meta.get("memory_mib", 6144) != 6144 and (not large or session not in ("setup", "signin")):
        raise SystemExit("The large Q8B memory trial requires TRIAL_SESSION=setup or signin")
    # Auth adds a second userspace observer to the same login trial and EFI clock.
    kernel_trace = "login" if trace == "auth" else trace
    # The 447-slot log uses a four-second middle interval on extended RAM
    # trials. Older kernels retain the original all-two-second limit.
    maximum = 840 if large and uart else 600
    if large and uart and kernel_trace in ("network", "login") and b"[Q8B] extended RAM trace period=" in kernel:
        maximum = 1440
    if not 15 <= seconds <= maximum:
        raise SystemExit(f"Observation window must be in 15..{maximum} seconds for this profile")
    if session == "setup":
        if not delta_base or not display or seconds < 100 or meta["profile"] != "data-resume":
            raise SystemExit("A RAM trial requires a delta bundle, an initialized board and at least 100 seconds")
        if [arg for arg in base.split() if arg.startswith("data-persist=")] != ["data-persist=2"]:
            raise SystemExit("Unexpected store policy before RAM trial")
        if b"writable RAM Data online" not in kernel:
            raise SystemExit(f"Rebuild {kernel_target} with writable RAM trial support")
        base = base.replace("data-persist=2", "data-persist=0 q8b-ram=1")
    if session in ("setup", "signin"):
        # Hold the same compressor budget in RAM and UFS trials. Keep swap
        # writes off the disk when measuring the two persistent sessions.
        base += " " + (" ".join(FIXED_WINDOW_ARGS) if large else "vm_compressor=2")
    if trace and (not uart or session not in ("setup", "signin") or b"process worker stacks=" not in kernel):
        raise SystemExit("UI tracing requires the diagnostic kernel, TRIAL_UART=1 and TRIAL_SESSION=setup or signin")
    if trace == "auth":
        if meta.get("boot_mode") != "oneshot":
            raise SystemExit("Auth requires a one-shot M3b resume trial")
        validate_auth_kernel(kernel)
    service_traces = {
        "network": "boot-ui-focus3=mdmclient",
        "activation": "exc-name=mobileactivationd",
        "login": "q8b-login-trace=2" if signin else "q8b-login-trace=1",
    }
    # EFI would append a clock even if the manifest selected an untimed trial.
    staged_words = base.split()
    staged_keys = {word.partition("=")[0] for word in staged_words}
    if "q8b-usb" in staged_keys:
        raise SystemExit("Restage M3b without a q8b-usb selector")
    if staged_keys & RADIO_SELECTORS:
        raise SystemExit("Restage M3b without wireless selectors")
    if staged_keys & {"q8b-gpu", "q8b-metal", "q8v"}:
        raise SystemExit("Restage M3b without q8b-gpu or q8b-metal selectors or q8v")
    if staged_keys & SCANOUT_SELECTORS or (radio and "offline-legacy-validate" in staged_keys):
        raise SystemExit("Restage M3b without display selectors")
    if "q8b-login-trace" in staged_keys or service_traces["activation"] in staged_words:
        raise SystemExit("Restage M3b without login or activation trace arguments")
    if kernel_trace == "login" and staged_keys & {"exc-name", "boot-ui-focus3", "q8b-rtc"}:
        raise SystemExit("Restage M3b without conflicting login trace arguments")
    if kernel_trace in service_traces:
        # One diagnostic fits in the space recovered from the built-in stack default.
        option = service_traces[kernel_trace]
        if option.partition("=")[0].encode() not in kernel or b" kernel_stack_pages=2\0" not in kernel:
            raise SystemExit("Rebuild the Q8B kernel with the macOS trace and stack defaults")
        if trace == "activation":
            markers = (b"actruns=%u actexits=%u actstatus=%u", b"image-uuid=%s",
                       b"[Q8B] activation-report enabled", b"[Q8B] activation-scan files=",
                       b"[q8b-clock] utc=%lu read=%llu floor=%llu", b"[Q8B] bootlog status=",
                       b"[Q8B] bootlog pid=%u category=%u detail=%u")
            if any(marker not in kernel for marker in markers):
                raise SystemExit("Rebuild data-kernel with native activation report and clock diagnostics")
        base = base.replace(" kernel_stack_pages=2 ", f" {option} ")
        if base.split().count(option) != 1:
            raise SystemExit("Unexpected M4 staging arguments for service tracing")
    if display:
        if meta["profile"] != "data-resume" or seconds < 45:
            raise SystemExit("M4 requires a persisted Data volume and at least 45 seconds")
        if b"[q8b-gop]" not in kernel or b"NativeLegacyDisplay" not in kernel:
            raise SystemExit(f"Run make {kernel_target} to build the M4 display driver")
        # arm_init already routes the kernel to serial. Disable console
        # mirroring for graphical boots so only the compositor owns the GOP.
        base = base.replace("vc-text=1", "vc-text=0")
        # Busy scanout delayed a published frame by 16s on Q8B. Leave
        # login trials another 10s for stability checks in the final 2s ticks.
        shot_lead = 30 if kernel_trace == "login" else 18
        base += (" offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4"
                 " offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1"
                 f" offline-legacy-validate=1 {scanout_args(dpu, bluetooth=usb_bt)} fb-gpu=0 fb-half=2"
                 f" ethernet=1 log-display=1 q8b-shot={seconds - shot_lead}")
        base += " boot-ui-trace=1" if trace else " backlight-control=0"
    if uart and (not delta_base or b"[q8b-uart]" not in kernel):
        raise SystemExit("The UART console requires a delta bundle with the Q8B UART driver")
    if delta_base:
        if not display or (gpu != 4 and b"Q8BSoftwareMetal" not in kernel):
            raise SystemExit("A graphics delta requires a matching Metal display kernel")
        if b"aks-keybag" not in kernel:
            raise SystemExit("Rebuild the M4 kernel with AppleKeyStoreState keybag support")
        base += f" gpu-addon=1 q8b-metal={2 if gpu == 4 else 1} ci-mps=0 aks-keybag=1"
        if not large:
            base += " log-gpu=1"
        if uart:
            base += " q8b-hid=1 q8b-uart=1"
        else:
            base += " q8b-hid=3" if session == "setup" else " q8b-hid=2"
    # Omit optional hardware GPU/ISA traces to fit the loader's 990-byte command line.
    if not large:
        base += " q8b-isa-log=1"
    # FUA applies to direct UFS writes only. RAM trials need the command-line space.
    if session != "setup":
        base += " data-fua=1"
    if usb or gpu:
        # NativeGOPPresenter defaults to CPU presentation and NativeLegacyDisplay
        # enables power management by default. Keep the explicit phase for LegacyDisplayProbe.
        base = base.replace(" fb-gpu=0 ", " ").replace(" offline-legacy-pm=1 ", " ")
    if usb:
        base += " q8b-usb=1"
    if gpu:
        base += f" q8b-gpu={gpu}"
    if video:
        validate_video_kernel(kernel, video_4k60=video_4k60, video_hdr10=video_hdr10)
        base = base.replace(" offline-legacy-validate=1 ", " ")
        base += " q8v=1"
    if radio:
        # NativeLegacyDisplay defaults to validation and retirement.
        base = base.replace(" offline-legacy-validate=1 ", " ")
        base = base.replace(" offline-legacy-cpu-present=1 ", " ")
        base += " q8b-radio=1"
        if lan:
            base += " q8b-lan=1"
        if usb_bt and bt != "auto":
            base += f" bt-transport-override={int(bt == 'h4')}"
        if wlan or bt in RADIO_PRELOAD or bt == "h4":
            # NativeLegacyDisplay::startHardware defaults to GOP enabled.
            base = base.replace(" offline-legacy-gop=1 ", " ")
        if bt in RADIO_PRELOAD:
            base += " q8b-wmt=1"
        if bt == "h4":
            base += " no-lc=1"
        if wlan:
            # airportd queries the system P2P monitor synchronously during
            # discovery, including when only en0 is present. UniXNU's awdl
            # switch lets launchd start the real service to answer that RPC.
            base += " q8b-wlan=1 awdl=1"
    if snapshot:
        if (snapshot not in ("save", "restore") or session != "setup" or trace != "auth" or
                first_install or meta.get("boot_mode") != "oneshot" or
                b"[Q8B] snapshot restored source=" not in kernel):
            raise SystemExit("RAM_SNAPSHOT requires the one-shot RAM auth trial and snapshot kernel")
        # NativeGOPPresenter defaults to the CPU path (fb-gpu=0). Reuse
        # those bytes for the selector within the loader's 990-byte limit.
        base = base.replace(" fb-gpu=0 ", " q8s=1 " if snapshot == "save" else " q8s=2 ")
    args = (f"{base} exec-log=1 storage-probe=1 log-sys=1 "
            f"launchdsuffix=release build-tag={tag} autoreset={seconds}").encode("ascii")
    if kernel_trace == "login" or usb:
        keys = [word.partition(b"=")[0] for word in args.split()]
        if len(set(keys)) != len(keys):
            raise SystemExit("Duplicate M4 trial boot arguments")
    if lan:
        # UniXNU's macos-verbose-text-console.patch defaults vc_text to 0.
        # Reclaim its ten bytes after checking for duplicate selectors.
        args = args.replace(b" vc-text=0 ", b" ", 1)
    parts = (kernel, adt, seed, args)
    if len(args) > 990 or len(adt) > 16 * 1024**2 or any(not part for part in parts):
        raise SystemExit("Invalid M3b payload lengths")
    extra = b""
    trial_flags = {}
    if motion:
        if b"[Q8B] motion pid=" not in kernel or b"/private/tmp/q8b-motion-v2\0" not in kernel:
            raise SystemExit("Rebuild adreno-kernel with the motion report")
        if dpu == 3 and b"[q8b-px]" not in kernel:
            raise SystemExit("Rebuild adreno-kernel with the INTF6 pixel stream")
        trial_flags["motion_report"] = True
        trial_flags["motion_seconds"] = 26
    if delta_base and "GpuAddon" not in meta["adt_memory_map"]:
        raise SystemExit("A graphics delta requires the staged Metal addon")
    if "GpuAddon" in meta["adt_memory_map"]:
        trust = staged["kernel.macho.trustcache"]
        addon = staged["kernel.macho.gpuaddon"]
        if not addon.startswith(b"NGPUADD2") or "apfs-boot-shim=1" not in base.split():
            raise SystemExit("Invalid Q8B mount runtime")
        if signin or gpu in (3, 4):
            trial_flags["addon_files"] = validate_renderer(addon, trust, auth=True, trial_flags=trial_flags,
                                                           gpu_mode=gpu, dpu_mode=dpu, motion=motion, radio=radio,
                                                           usb_bt=usb_bt, bt=bt, lan=lan, video=video,
                                                           video_4k60=video_4k60, video_hdr10=video_hdr10)
            if gpu:
                validate_original_trust(trust, meta.get("original_trustcache"))
        else:
            files = validate_sidecars(addon, trust, activation=trace == "activation", login=trace == "login",
                                      auth=trace == "auth", trial_flags=trial_flags, gpu_mode=gpu)
            if delta_base and not any(path.startswith(METAL_CONTENTS) for path in files):
                raise SystemExit("Missing XnuCpuMetal addon")
        extra = trust + addon + struct.pack("<2I", len(trust), len(addon))
    data = b"".join(parts) + extra + struct.pack("<4I", *map(len, parts))
    if len(data) > 256 * 1024**2:
        raise SystemExit("QFB2 decoded payload exceeds 256 MiB")
    contents = data
    magic = b"QFB2"
    table = b""
    if delta_base:
        from qfb_delta import apply_offsets, baseline_offsets
        if delta_base.stat().st_size != 142950400:
            raise SystemExit("Unexpected baseline kernel size")
        old = delta_base.read_bytes()
        magic = b"QFD3"
        offsets = baseline_offsets(kernel, old)
        table = struct.pack(f"<I{len(offsets)}I", len(offsets), *offsets)
        contents = apply_offsets(data, old, len(kernel), offsets)
        if apply_offsets(contents, old, len(kernel), offsets) != data:
            raise SystemExit("QFD3 baseline recovery mismatch")
    crc = zlib.crc32(data)
    packed = table + compress(contents, work)
    if len(packed) > 256 * 1024**2:
        raise SystemExit("Packed trial exceeds the loader limit")
    header = struct.pack("<4s4I", magic, len(data), len(packed), crc, request)
    blob = header + packed
    info = dict(tag=tag, profile=meta["profile"], crc32=f"{crc:08x}", bytes=len(blob),
                sha256=hashlib.sha256(blob).hexdigest(), seed_identity=identity, data_uuid=volume_uuid,
                kernel_sha256=meta["files"]["kernel.macho"]["sha256"],
                trustcache=meta.get("original_trustcache", meta["files"]["kernel.macho.trustcache"]["sha256"]),
                vroot=meta["files"]["kernel.macho.vroot"]["sha256"],
                boot_args=args.decode())
    if display:
        info["display"] = True
        info["memory_mib"] = meta.get("memory_mib", 6144)
        if b"shotstat=%u/%u/%u/%u/%u/%u/%u" in kernel:
            info["shot_stats"] = True
        if uart and b"createerr=%u acctdone=%u acctstatus=%u" in kernel:
            info["live_progress"] = True
    if session == "setup":
        info["ram_trial"] = session
        info["ram_policy"] = 3 if large else 2
        if b"[q8b-seed] identity=" in kernel:
            info["ram_seed_report"] = True
        if b"[q8b-ram-io] sync=" in kernel:
            info["ram_io_report"] = True
    if signin:
        info["persistent_login"] = True
    if radio:
        info["uart_ethernet"] = False
        info["radio_stop_report"] = True
        if lan:
            info["radio_lan"] = True
        if usb_bt:
            info["radio_hardware"] = True
            info["radio_bt_transport"] = RADIO_BT[bt]
        if bt in RADIO_PRELOAD:
            info["radio_wmt_only"] = True
            info["radio_preload"] = True
        if bt == "auto":
            info["radio_bt_auto"] = True
        if bt == "h4":
            info["radio_h4_reopen"] = True
            info["radio_h4_relay"] = True
            info["radio_h4_userland"] = True
        if wlan:
            info["radio_wlan"] = True
            info["radio_p2p"] = True
    elif session in ("setup", "signin") and uart and b" net=%u ntx=%u nrx=%u nerr=%u" in kernel:
        info["uart_ethernet"] = True
    if trace == "activation":
        info["activation_reports"] = True
        info["bootlog_summary"] = True
        info["bootlog_timing"] = True
    if kernel_trace == "login":
        info["login_trace"] = True
        info["account_check"] = True
    if trace == "auth":
        info["login_log"] = True
    info.update(trial_flags)
    if dpu:
        info["dpu_mode"] = dpu
        if dpu in (2, 3) and b"restore=%x/%x shot=%u" in kernel:
            info["dpu_export_misr"] = True
    if gpu:
        info["gpu_mode"] = gpu
        if gpu >= 3 and b"drained=%u/%u errors=%u" in kernel:
            info["gpu_drain_report"] = True
    if delta_base:
        info["delta_format"] = magic.decode()
        info["delta_blocks"] = len(offsets)
        info["base_sha256"] = hashlib.sha256(old).hexdigest()
        info["addon_sha256"] = hashlib.sha256(addon).hexdigest()
    if ram_metadata:
        info.update(ram_metadata)
        configured_seed(info)
    if signin:
        persistent_login(info)
    if snapshot:
        info["snapshot"] = snapshot
        snapshot_mode(info)
    if radio:
        radio_trial(info)
    if video_trial(info, expect_4k60=video_4k60, expect_hdr10=video_hdr10) != video:
        raise SystemExit("VIDEO_CODEC stage and packed runtime disagree")
    (work / "BOOT_XNU.FLAG").write_bytes(blob)
    (work / "trial.json").write_text(json.dumps(info, indent=2) + "\n")
    print(f"[Oneshot] {tag} {len(data)} -> {len(blob)} bytes, CRC32 {crc:08x}, Data {identity}")


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--out", type=Path, default=TRIAL)
    parser.add_argument("--seconds", type=int, default=60)
    parser.add_argument("--display", action="store_true", help="Enable Q8B GOP graphics and capture one scanout")
    parser.add_argument("--delta-base", type=Path, help="Read-only copy of the on-board ESP kernel for QFD3")
    parser.add_argument("--session", choices=("persistent", "setup", "signin"), default="persistent")
    parser.add_argument("--ram-seed", type=Path, help="Separate 10 GiB Data image for a one-shot RAM trial")
    parser.add_argument("--snapshot", choices=("save", "restore"))
    parser.add_argument("--first-install", action="store_true", help="Expect an empty alternate Data image")
    parser.add_argument("--uart", action="store_true", help="Use the debug UART for live GOP previews and HID")
    parser.add_argument("--usb", action="store_true", help="Enable the native USB host for one-shot UART RAM graphics")
    parser.add_argument("--bt", choices=tuple(RADIO_BT), default="probe",
                        help="M6 BLE probe or USB HCI handoff to bluetoothd")
    parser.add_argument("--wlan", action="store_true", help="Enable the M6 Q8BWifiInterface")
    parser.add_argument("--lan", action="store_true", help="Enable TC9563 Ethernet in an M6 radio RAM trial")
    parser.add_argument("--gpu", choices=("0", "1", "2", "3", "4"), default="0",
                        help="Adreno trial: 0 off, 1 power/SMMU, 2 CP, 3 Turnip, 4 NativeMetal")
    parser.add_argument("--dpu", choices=("0", "1", "2", "3"), default="0",
                        help="MDSS0 display: 0 firmware GOP, 1 read-only survey, 2 direct scanout, 3 VBlank flips")
    parser.add_argument("--trace", nargs="?", const="ui", choices=("ui", "network", "activation", "login", "auth"),
                        help="Trace setup, registration, activation or first-user login with optional public logs")
    options = parser.parse_args(argv)
    pack(options.stage, options.out, options.seconds, options.display, options.delta_base, options.session,
         options.uart, options.trace, options.ram_seed, first_install=options.first_install, snapshot=options.snapshot,
         usb=options.usb, gpu=int(options.gpu), dpu=int(options.dpu), bt=options.bt, wlan=options.wlan,
         lan=options.lan)


if __name__ == "__main__":
    main()
