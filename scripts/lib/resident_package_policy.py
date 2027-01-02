"""Checks shared by staging and packaging the resident Q8B graphics system."""
import hashlib
import io
import json
import plistlib
import re
import struct
import zlib
from pathlib import Path
from xml.parsers.expat import ExpatError

from display_log_decoder import FIXED_WINDOW_ARGS
from ufs_layout import ALIGN, LOG_BLOCKS

AUTO_DISK_ARG = "q8b-disk=auto"
NVME_ARG = "q8b-nvme=1"
NVME_SUFFIX = b" q8b-rtc=0x0000000000000000 q8b-nsid=0x00000000 q8b-boot=0x0000000000000000"
NVME_MARKERS = (b"Q8B NVMe layout v3", b"q8b-nvme\0", b"q8b-nsid\0", b"[q8b-nvme-pcie] ASM1182")

BOOTLOG_JOB = "org.unixnu.QcomMacos.bootlog"
BOOTLOG_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosBoot"
BOOTLOG_FILES = {
    BOOTLOG_PROGRAM.encode(), f"Library/LaunchDaemons/{BOOTLOG_JOB}.plist".encode(),
}
ACCOUNT_JOB = "org.unixnu.QcomMacos.account"
ACCOUNT_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosUser"
ACCOUNT_FILES = {
    ACCOUNT_PROGRAM.encode(), f"Library/LaunchDaemons/{ACCOUNT_JOB}.plist".encode(),
}
DESKTOP_SCRIPTS = {b"Library/Scripts/QcomMacosAppleAccount.command": 0o755}
LOGINLOG_JOB = "org.unixnu.QcomMacos.loginlog"
LOGINLOG_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosLogin"
LOGINLOG_FILES = {
    LOGINLOG_PROGRAM.encode(), f"Library/LaunchDaemons/{LOGINLOG_JOB}.plist".encode(),
}
AUDIO_BUNDLE = "Library/Audio/Plug-Ins/HAL/RadxaQ8BAudio.driver"
AUDIO_CONTENTS = AUDIO_BUNDLE.encode() + b"/Contents/"
AUDIO_PROGRAM = AUDIO_CONTENTS + b"MacOS/RadxaQ8BAudio"
AUDIO_FILES = {
    AUDIO_PROGRAM: 0o755,
    AUDIO_CONTENTS + b"Info.plist": 0o644,
    AUDIO_CONTENTS + b"_CodeSignature/CodeResources": 0o644,
}
NVME_LOAD_ID = "org.unixnu.QcomMacos.io"
NVME_LOAD_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosIO"
COMMISSIONING_AUDIO_FILES = AUDIO_FILES | {NVME_LOAD_PROGRAM.encode(): 0o755}
AUDIO_FACTORY = "RadxaQ8BAudioFactory"
AUDIO_FACTORY_UUID = "7D6CF329-46EA-4C19-92F7-A644F1925D2F"
AUDIO_TYPE_UUID = "443ABAB8-E7B3-491A-B985-BEB9187030DB"  # kAudioServerPlugInTypeUUID
AUDIO_INFO = dict(
    CFBundleIdentifier="org.unixnu.RadxaQ8B.audio", CFBundleName="RadxaQ8BAudio", CFBundleExecutable="RadxaQ8BAudio",
    CFBundlePackageType="BNDL", CFBundleInfoDictionaryVersion="6.0", CFBundleDevelopmentRegion="en",
    CFBundleVersion="1", CFBundleShortVersionString="1.0", CFBundleSupportedPlatforms=["MacOSX"],
    LSMinimumSystemVersion="27.0", CFPlugInFactories={AUDIO_FACTORY_UUID: AUDIO_FACTORY},
    CFPlugInTypes={AUDIO_TYPE_UUID: [AUDIO_FACTORY_UUID]},
    AudioServerPlugIn_IOKitUserClients=["RadxaQ8BAudioUserClient"],
)
METAL_TEST_JOB = "org.unixnu.QcomMacos.metal-test"
METAL_TEST_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosMetal"
NATIVE_PROBE_MARKERS = (b"radxa_q8b_adreno_compute", b"radxa_q8b_adreno_vertex", b"radxa_q8b_adreno_fragment",
                        b"_MTLCopyAllDevices", b"registryID", b"Adreno 690")
METAL_TEST_FILES = {
    METAL_TEST_PROGRAM.encode(), f"Library/LaunchDaemons/{METAL_TEST_JOB}.plist".encode(),
}
MOTION_JOB = "org.unixnu.QcomMacos.motion"
MOTION_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosMotion"
MOTION_FILES = {MOTION_PROGRAM.encode(), f"Library/LaunchAgents/{MOTION_JOB}.plist".encode()}
RADIO_JOB = "org.unixnu.QcomMacos.radio"
NETWORK_JOB = "org.unixnu.QcomMacos.network"
NETWORK_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosNet"
NETWORK_FILES = {
    NETWORK_PROGRAM.encode(): 0o755,
    f"Library/LaunchDaemons/{NETWORK_JOB}.plist".encode(): 0o644,
}
NETWORK_ARGS = ("q8b-radio=1", "q8b-wlan=1", "q8b-lan=1", "awdl=1")
NETWORK_KEYS = {word.partition("=")[0] for word in NETWORK_ARGS}
BLUETOOTH_ARGS = ("bt-transport-override=1", "no-lc=1")
BLUETOOTH_KEYS = {word.partition("=")[0] for word in BLUETOOTH_ARGS}
VIDEO_JOB = "org.unixnu.QcomMacos.video"
VIDEO_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosVideo"
VIDEO_FILES = {VIDEO_PROGRAM.encode(), f"Library/LaunchDaemons/{VIDEO_JOB}.plist".encode()}
VIDEO_1080P = dict(video_test=True, video_height=1080, video_resume=True)
VIDEO_4K60 = dict(video_test=True, video_height=2160, video_resume=True, video_frames=600, video_fps=60)
VIDEO_HDR10 = dict(VIDEO_4K60, video_hdr10=True)
VIDEO_4K60_SUFFIX = "-4k60"
VIDEO_HDR10_SUFFIX = VIDEO_4K60_SUFFIX + "-hdr10"
VIDEO_ARGUMENTS = {
    "": ("--1080p", "--resume"),
    VIDEO_4K60_SUFFIX: ("--4k60", "--resume"),
    VIDEO_HDR10_SUFFIX: ("--4k60", "--hdr10", "--resume"),
}
RADIO_PROGRAM = "Library/PrivilegedHelperTools/QcomMacosRadio"
RADIO_FILES = {RADIO_PROGRAM.encode(), f"Library/LaunchDaemons/{RADIO_JOB}.plist".encode()}
RADIO_H4_TYPE0 = b"lib/QcaBTType0.dylib"
RADIO_H4_BLUETOOL = b"sbin/BlueTool"
RADIO_H4_DAEMON = b"sbin/bluetoothd"
RADIO_H4_DYLIB = b"/usr/lib/QcaBTType0.dylib"
RADIO_H4_FILES = {
    RADIO_H4_TYPE0: 0o755,
    RADIO_H4_BLUETOOL: 0o755,
    RADIO_H4_DAEMON: 0o755,
}
DIAGNOSTIC_FILES = BOOTLOG_FILES | ACCOUNT_FILES | LOGINLOG_FILES | METAL_TEST_FILES | MOTION_FILES | RADIO_FILES | VIDEO_FILES

MOUNT_PROGRAM = b"bootshim/apfs_boot_util"
RENDER_JOB = "org.unixnu.QcomMacos.renderd"
RENDER_PLIST = f"Library/LaunchDaemons/{RENDER_JOB}.plist".encode()
METAL_CONTENTS = b"GPUBundles/XnuCpuMetal.bundle/Contents/"
RENDER_PROGRAM = METAL_CONTENTS + b"Helpers/QcomMacosRender"
RENDER_BACKEND = METAL_CONTENTS + b"Frameworks/libxnu_renderer.dylib"
LAVAPIPE_DRIVER = METAL_CONTENTS + b"Frameworks/libvulkan_lvp.dylib"
TURNIP_DRIVER = METAL_CONTENTS + b"Frameworks/libvulkan_freedreno.dylib"
NATIVE_CONTENTS = b"GPUBundles/NativeAdrenoMetal.bundle/Contents/"
NATIVE_PROGRAM = NATIVE_CONTENTS + b"MacOS/NativeAdrenoMetal"
NATIVE_PUBLISH = b"GPUBundles/NativeAdrenoMetal.publish"
NATIVE_BUILD = NATIVE_CONTENTS + b"Resources/gpu-build.json"
# The pinned bundle, its launchd job and the mount helper are installed together.
RENDER_FILES = {
    MOUNT_PROGRAM: 0o755,
    RENDER_PLIST: 0o644,
    RENDER_PROGRAM: 0o755,
    RENDER_BACKEND: 0o755,
    METAL_CONTENTS + b"MacOS/XnuCpuMetal": 0o755,
    METAL_CONTENTS + b"Frameworks/libvulkan.1.dylib": 0o755,
    LAVAPIPE_DRIVER: 0o755,
    METAL_CONTENTS + b"Frameworks/libxnu_m2v.dylib": 0o755,
    METAL_CONTENTS + b"Info.plist": 0o644,
    METAL_CONTENTS + b"Resources/lvp_icd.aarch64.json": 0o644,
    METAL_CONTENTS + b"Resources/vulkan/icd.d/lvp_icd.aarch64.json": 0o644,
    METAL_CONTENTS + b"_CodeSignature/CodeResources": 0o644,
}
TURNIP_FILES = {path: mode for path, mode in RENDER_FILES.items()
                if path != LAVAPIPE_DRIVER and not path.endswith(b"/lvp_icd.aarch64.json")}
TURNIP_FILES[TURNIP_DRIVER] = 0o755
NATIVE_FILES = {
    MOUNT_PROGRAM: 0o755,
    NATIVE_PUBLISH: 0o644,
    NATIVE_PROGRAM: 0o755,
    NATIVE_BUILD: 0o644,
    NATIVE_CONTENTS + b"Info.plist": 0o644,
    NATIVE_CONTENTS + b"_CodeSignature/CodeResources": 0o644,
}
ADRENO_FILES = {3: TURNIP_FILES, 4: NATIVE_FILES}
ADRENO_AUTH_FILES = {mode: files.keys() | ACCOUNT_FILES | LOGINLOG_FILES | METAL_TEST_FILES
                 for mode, files in ADRENO_FILES.items()}
RESIDENT_PROFILES = {"cpu-metal": 0, "adreno-metal": 4}
ADRENO_MEMORY_MIB = 12256
GRAPHICS_MEMORY_MAP = {"TrustCache", "RootPolicies", "GpuAddon"}
RAM_GRAPHICS_MEMORY_MAP = GRAPHICS_MEMORY_MAP | {"PackedRAMDisk"}
SCANOUT_SELECTORS = {"q8b-dpu", "vmm-hide", "vsync", "dpu-scanout", "gop-hw-vblank", "fb-gpu", "offline-legacy-transfer"}
RADIO_SELECTORS = {"q8b-radio", "q8b-wlan", "q8b-lan", "bt-transport-override", "q8b-wmt", "awdl", "no-lc"}
RADIO_BT = {"probe": None, "usb": "usb", "load": "usb", "auto": "usb", "h4": "h4"}
RADIO_PRELOAD = ("load", "auto")


TYPEC_MARKER = b"[q8b-typec] port="
DISPLAY_AUDIO_MARKER = b"RadxaQ8B display audio DP0/DP1/HDMI"


def resident_runtime_name(network, bluetooth, display_audio=False):
    components = (("network", network), ("bluetooth", bluetooth), ("display-audio", display_audio))
    return "-".join(name for name, enabled in components if enabled)


def resident_file_count(network, bluetooth=False, display_audio=False):
    # The mount helper starts the H4 relay. It has no launchd probe job.
    return (len(NATIVE_FILES) + len(DESKTOP_SCRIPTS) + len(NETWORK_FILES) * network
            + (1 + len(RADIO_H4_FILES)) * bluetooth + len(AUDIO_FILES) * display_audio)


def parse_standalone_args(parser):
    parser.add_argument("--video", action="store_true", help="Include Iris on the resident Adreno profile")
    parser.add_argument("--dpu", choices=("0", "2", "3"), action="append", help="Adreno resident display mode")
    args = parser.parse_args()
    if args.dpu and len(args.dpu) != 1:
        parser.error("Specify --dpu only once")
    args.dpu = int(args.dpu[0]) if args.dpu else 0
    return args


def validate_dpu_mode(dpu_mode, *, native, trial=False):
    modes = (0, 1, 2, 3) if trial else (0, 2, 3)
    if type(dpu_mode) is not int or dpu_mode not in modes or (dpu_mode and not native):
        raise SystemExit("DPU_MODE requires native GPU_MODE=4 and mode 1 is one-shot only")


def hardware_selectors(dpu_mode, bluetooth=False):
    # The macOS VM profile skips controller initialization. Both consumers
    # here run on physical hardware, including the USB HCI behind the hub.
    clients = ["WindowServer"] if dpu_mode else []
    if bluetooth:
        clients.append("bluetoothd")
    selectors = [f"q8b-dpu={dpu_mode}"] if dpu_mode else []
    if clients:
        selectors.append("vmm-hide=" + ",".join(clients))
    return selectors


def scanout_args(dpu_mode, *, bluetooth=False):
    # NativeLegacyDisplay defaults to transfer=1.
    selectors = hardware_selectors(dpu_mode, bluetooth)
    if not dpu_mode:
        selectors.append("offline-legacy-transfer=1")
    transfer = " ".join(selectors)
    return f"{transfer} vsync=60 dpu-scanout=0 gop-hw-vblank={int(dpu_mode == 3)}"


def graphics_args(gpu_mode, dpu_mode, *, bluetooth=False):
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4)
    metal = "q8b-gpu=4 q8b-metal=2" if gpu_mode == 4 else "q8b-metal=1"
    memory = " ".join(FIXED_WINDOW_ARGS) + " " if gpu_mode == 4 else ""
    return memory + (
        "offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4 "
        "offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1 "
        f"offline-legacy-validate=1 {scanout_args(dpu_mode, bluetooth=bluetooth)} fb-gpu=0 fb-half=2 backlight-control=0 "
        f"ethernet=1 log-display=1 gpu-addon=1 {metal} log-gpu=1 ci-mps=0 "
        "q8b-hid=1 aks-keybag=1 data-fua=1 launchdsuffix=release"
    )


def validate_storage_args(args: str, *, nvme=False, auto=False):
    """Check both the static file and Q8BStart's longest possible handoff, including NUL."""
    if not args.isascii() or not args.isprintable() or len(args) > 990:
        raise ValueError("Resident boot arguments would be truncated or changed by Q8BStart")
    if type(auto) is not bool or type(nvme) is not bool or (auto and nvme):
        raise ValueError("Select either automatic storage or explicit NVMe")
    selectors = [word for word in args.split()
                 if word.partition("=")[0] in {"q8b-disk", "q8b-nvme", "q8b-nsid", "q8b-ufs-lun", "q8b-rtc", "q8b-boot"}]
    selector = AUTO_DISK_ARG if auto else NVME_ARG
    expected = [selector] if auto or nvme else []
    if selectors != expected:
        raise ValueError("Missing, duplicate or conflicting Q8B storage selector or firmware argument")
    if auto or nvme:
        # Both paths append the RTC and attempt. NVMe also carries the
        # namespace, so it has the longer handoff for automatic selection.
        length = len(args) - len(selector) + len(NVME_ARG)
        if length + len(NVME_SUFFIX) >= 1024:
            raise ValueError("NVMe arguments must leave room for the RTC, NSID and boot attempt")


def validate_boot_args(args: str, *, usb_host=None, gpu_mode=0, dpu_mode=0, video=False, legacy=False,
                       nvme=False, auto=False):
    try:
        validate_storage_args(args, nvme=nvme, auto=auto)
    except ValueError as error:
        raise SystemExit(str(error)) from error
    words = args.split()
    keys = {word.partition("=")[0] for word in words}
    if type(gpu_mode) is not int or gpu_mode not in RESIDENT_PROFILES.values():
        raise SystemExit("Unsupported resident graphics mode")
    bluetooth = "bt-transport-override=1" in words
    graphics = graphics_args(gpu_mode, dpu_mode, bluetooth=bluetooth)
    forbidden = {"autoreset", "q8b-shot", "build-tag", "data-reset", "passcode-reset", "armcpu-spi-ipi",
                 "exc-name", "q8b-ram", "q8b-commission", "q8b-login-trace",
                 "login-log", "q8b-audio", "lab"} | RADIO_SELECTORS
    forbidden -= NETWORK_KEYS
    if bluetooth:
        if "q8b-usb=1" not in words or not set(BLUETOOTH_ARGS).issubset(words):
            raise SystemExit("Bluetooth H4 requires USB host and its transport arguments")
        forbidden -= BLUETOOTH_KEYS
    if any(word.partition("=")[0] in NETWORK_KEYS and word not in NETWORK_ARGS for word in words):
        raise SystemExit("Invalid resident network option")
    if gpu_mode == 4 and not legacy:
        storage = f"q8b-apfs=1 log-reserve={LOG_BLOCKS // ALIGN}"
        forbidden.add("data-init-empty")
    else:
        storage = "data-init-empty=1 log-reserve=1024"
        forbidden.add("q8b-apfs")
    if auto or nvme:
        if gpu_mode != 4 or legacy:
            raise SystemExit("Automatic storage and NVMe require the native APFS profile")
        if "native-ufs-probe" in keys and "native-ufs-probe=0" not in words:
            raise SystemExit("Q8BStart rejects storage probes on automatic and NVMe images")
    if dpu_mode:
        forbidden.add("offline-legacy-transfer")
    else:
        forbidden.add("q8b-dpu")
        if not bluetooth:
            forbidden.add("vmm-hide")
    if gpu_mode == 4:
        allowed = {"q8b-gpu", "q8b-metal", "q8b-usb", "q8b-hid", "q8b-dpu", "q8b-apfs", "q8b-nvme", "q8b-disk"}
        allowed.update(NETWORK_KEYS)
        forbidden.update(key for key in keys if key.startswith("q8b-") and key not in allowed)
        forbidden.update(("serial", "q8s", "autoreset-clean", "boot-ui-trace", "boot-ui-focus3",
                          "diag-export", "exec-log", "storage-probe"))
    else:
        forbidden.add("q8b-gpu")
    if len(keys) != len(words) or keys & forbidden:
        raise SystemExit("Duplicate, trial or unsafe resident boot arguments")
    if (type(video) is not bool or (video and gpu_mode != 4)
            or [w for w in words if w.partition("=")[0] == "q8v"] != (["q8v=1"] if video else [])):
        raise SystemExit("Resident VPU selector requires a matching VIDEO_CODEC profile")
    if "q8b-usb" in keys and "q8b-usb=1" not in words:
        raise SystemExit("Invalid resident USB host selector")
    if usb_host is not None and ("q8b-usb=1" in words) != usb_host:
        raise SystemExit("Restage the image with the requested USB host setting")
    required = (
        "vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
        f"smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 {storage} "
        "aks-data-identity=2 data-persist=2 log=1 apfs-boot-shim=1 "
    ) + graphics
    missing = set(required.split()).difference(words)
    # Both options default to 1 in NativeLegacyDisplay. Keep accepting older
    # images that spell out these defaults and reject conflicting values.
    if gpu_mode == 4:
        for option in ("offline-legacy-pm", "offline-legacy-validate"):
            if option not in keys:
                missing.discard(option + "=1")
    if missing:
        raise SystemExit(f"Missing resident boot arguments: {sorted(missing)}")


def validate_dpu_kernel(kernel: bytes, dpu_mode):
    if not dpu_mode:
        return
    markers = (b"[q8b-dpu]",) if dpu_mode == 1 else (b"[q8b-dpu] mode=2 rc=",)
    if dpu_mode == 3:
        markers += (b"[q8b-vb]",)
    for marker in markers:
        if marker not in kernel:
            raise SystemExit(f"Missing DPU_MODE={dpu_mode} kernel marker {marker.decode()}")


def validate_kernel(kernel: bytes, *, usb_host=False, gpu_mode=0, dpu_mode=0, video=False, bench=False, legacy=False):
    if (b"q8b-commission\0" in kernel) != bench:
        raise SystemExit("Commissioning kernel and resident release profiles must be kept separate")
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4)
    if video:
        if gpu_mode != 4:
            raise SystemExit("Resident VPU requires the native Metal profile")
        validate_video_kernel(kernel)
        if b"q8v\0" not in kernel or b"[q8b-vpu] resident" not in kernel:
            raise SystemExit("Rebuild video-kernel for resident VPU startup")
    if (type(gpu_mode) is not int or gpu_mode not in RESIDENT_PROFILES.values()
            or (b"[q8b-gpu]" in kernel) != (gpu_mode == 4)):
        raise SystemExit("Resident profile and Adreno kernel marker [q8b-gpu] do not match")
    if usb_host and (b"RadxaQ8BUsbXhci" not in kernel or b"[q8b-usb]" not in kernel):
        raise SystemExit("Rebuild data-kernel with Q8B USB host support")
    if gpu_mode == 4:
        if not legacy and (b"Q8BINIT2" in kernel or b"SHNGDATA" in kernel):
            raise SystemExit("Native APFS kernel contains legacy Data overlay markers")
        storage = (b"data-init-empty",) if legacy else (b"Q8B UFS layout v3", b"Q8B native APFS Data")
        metal = (b"NativeAdrenoMetal", b"RadxaQ8BAdrenoClient", *storage)
    else:
        metal = (b"QcomMacosSoftwareMetal",)
    validate_dpu_kernel(kernel, dpu_mode)
    dpu = (b"vmm-hide",) if dpu_mode else ()
    for marker in (b"[q8b-gop]", b"NativeLegacyDisplay", b"QcomMacosEthernet", b"q8b-hid", b"aks-keybag", *metal, *dpu):
        if marker not in kernel:
            raise SystemExit(f"Missing resident graphics kernel marker {marker.decode()}")


def validate_adreno_handoff(log):
    # QEMU virt maps 16 GiB at 1 GiB. DarwinBoot chooses the physical base
    # from EFI and preserves the virtual offset within its 32 MiB block.
    rows = re.findall(r"DARWINBOOT: ARM64 va=(0x[\da-fA-F]+) pa=(0x[\da-fA-F]+) "
                      r"args=(0x[\da-fA-F]+) entry=(0x[\da-fA-F]+) owned=(0x[\da-fA-F]+)\s*$", log, re.M)
    if len(rows) != 1:
        raise SystemExit("Expected a single M5 DarwinBoot memory handoff")
    virtual, base, args, entry, span = (int(value, 16) for value in rows[0])
    if (span != ADRENO_MEMORY_MIB << 20 or virtual >> 48 != 0xFFFF or (base - virtual) % (32 << 20)
            or base % 16384 or args % 16384 or entry % 4
            or not 0x40000000 <= base <= entry < args < base + span <= 0x440000000):
        raise SystemExit("Invalid M5 physical memory window or kernel handoff addresses")


def validate_auth_kernel(kernel: bytes):
    if b"[Q8B] loginlog status=" not in kernel:
        raise SystemExit("Rebuild data-kernel with loginlog diagnostics")


def validate_h4_kernel(kernel: bytes):
    for marker in (b"cu.BLTH\0", b"q8b-bth4\0", b"[q8b-blth] register=", b"q8b_bt_h4_ready", b"no-lc\0"):
        if marker not in kernel:
            raise SystemExit("BT_MODE=h4 requires the cu.BLTH transport, H4 readiness sysctl and no-lc")


def validate_radio_kernel(kernel: bytes, *, wlan=False, h4=False, lan=False):
    required = (b"[q8b-radio] stage=", b"[q8b-mtmcu]", b"MT7925-PCIe", b"q8b_radio_note", b"q8b_bt_handoff",
                b"WIFI_MT7925_PATCH_MCU_1_1_hdr.bin", b"WIFI_RAM_CODE_MT7925_1_1.bin")
    if any(marker not in kernel for marker in required):
        raise SystemExit("Rebuild radio-kernel with [q8b-radio] support, PCIe, WFDMA and both firmware images")
    if wlan and b"QcomMacosWifiInterface" not in kernel:
        raise SystemExit("WLAN_PROBE=1 requires an radio-kernel with QcomMacosWifiInterface")
    if lan and b"[q8b-lan] bridge=" not in kernel:
        raise SystemExit("LAN_PROBE=1 requires an radio-kernel with [q8b-lan] bridge= support")
    if h4:
        validate_h4_kernel(kernel)


def radio_trial(trial):
    """Bind the radio selector and the owner of QcomMacosEthernet before launch or replay."""
    words = trial["boot_args"].split()
    keys = {word.partition("=")[0] for word in words}
    enabled = trial.get("radio_test", False)
    stop_report = trial.get("radio_stop_report", False)
    if "radio_stop_report" in trial and (stop_report is not True or enabled is not True):
        raise ValueError("无线停机回执标记与 RADIO_TRIAL 选择不一致")
    if "q8b-lan" in keys or "radio_lan" in trial:
        if not stop_report or trial.get("radio_lan") is not True or "q8b-lan=1" not in words:
            raise ValueError("有线试验与 LAN_PROBE 选择不一致")
    if "q8b-wlan" in keys or "radio_wlan" in trial:
        if not stop_report or trial.get("radio_wlan") is not True or "q8b-wlan=1" not in words:
            raise ValueError("无线试验与 WLAN_PROBE 选择不一致")
    if "awdl" in keys or "radio_p2p" in trial:
        if trial.get("radio_p2p") is not True or trial.get("radio_wlan") is not True or "awdl=1" not in words:
            raise ValueError("系统 Wi-Fi 状态服务与无线启动参数不一致")
    physical = trial.get("radio_hardware", False)
    if type(physical) is not bool or (physical and enabled is not True):
        raise ValueError("硬件蓝牙选择需要无线试验")
    # An automatic launch still has to prove that the physical USB card
    # was chosen. The on-board H4 endpoint is absent in this mode.
    if "radio_bt_auto" in trial:
        if (trial["radio_bt_auto"] is not True or not physical or "bt-transport-override" in keys
                or trial.get("radio_bt_transport") != "usb" or trial.get("radio_preload") is not True):
            raise ValueError("自动选择蓝牙传输需要预载 USB 固件并由系统自主枚举")
    # Early hardware trials predate the explicit transport and stop-report fields.
    elif ("bt-transport-override" in keys or "radio_bt_transport" in trial
            or (stop_report and "radio_hardware" in trial)):
        transport = trial.get("radio_bt_transport")
        if (not physical or transport not in ("usb", "h4") or
                f"bt-transport-override={int(transport == 'h4')}" not in words or
                (transport == "h4" and not stop_report)):
            raise ValueError("无线试验与蓝牙 HCI 传输选择不一致")
    if "q8b-wmt" in keys or "radio_wmt_only" in trial:
        if (not stop_report or trial.get("radio_bt_transport") != "usb" or
                trial.get("radio_wmt_only") is not True or "q8b-wmt=1" not in words):
            raise ValueError("WMT 交接标志与 USB 蓝牙选择不一致")
    if "radio_preload" in trial and (trial["radio_preload"] is not True or trial.get("radio_wmt_only") is not True):
        raise ValueError("提前装载蓝牙固件需要 WMT 专用启动")
    if "radio_h4_reopen" in trial and (trial["radio_h4_reopen"] is not True or trial.get("radio_bt_transport") != "h4"):
        raise ValueError("重新打开蓝牙接口需要 H4 传输")
    if "radio_h4_relay" in trial and (trial["radio_h4_relay"] is not True or trial.get("radio_h4_reopen") is not True):
        raise ValueError("提前启动 H4 转发需要同接口重开")
    if "no-lc" in keys or "radio_h4_userland" in trial:
        if (trial.get("radio_h4_userland") is not True or trial.get("radio_h4_relay") is not True
                or "no-lc=1" not in words):
            raise ValueError("H4 系统蓝牙运行组件需要提前启动 H4 转发和 no-lc=1")
    if enabled is False and "q8b-radio" not in keys:
        if any("bluetoothd" in w.partition("=")[2].split(",") for w in words if w.startswith("vmm-hide=")):
            raise ValueError("bluetoothd 硬件选择需要无线试验")
        return False
    required = {"q8b-radio=1", "ethernet=1", "q8b-uart=1", "q8b-hid=1", "q8b-usb=1", "q8b-gpu=4",
                "q8b-metal=2", "q8b-ram=1", "data-persist=0", "q8b-login-trace=1"}
    dpu = trial.get("dpu_mode", 0)
    selected = [w for w in words if w.partition("=")[0] in ("q8b-dpu", "vmm-hide")]
    if type(dpu) is not int or dpu not in range(4) or selected != hardware_selectors(dpu, physical):
        raise ValueError("无线试验与显示、蓝牙硬件参数不一致")
    if (enabled is not True or trial.get("uart_ethernet") is not False or trial.get("gpu_mode") != 4
            or trial.get("ram_trial") != "setup" or "snapshot" in trial or "persistent_login" in trial
            or trial.get("motion_test", False) is not False or len(keys) != len(words)
            or not required.issubset(words) or keys & {"q8s", "data-reset", "data-init-empty", "data-fua"}):
        raise ValueError("RADIO_TRIAL 需要独立 RAM、原生 Metal、USB 和仅供诊断的串口")
    return True


def validate_video_kernel(kernel, *, video_4k60=False, video_hdr10=False):
    markers = (b"[q8b-vpu] stage=", b"AppleVideoToolboxParavirtualizationDriver", b"q8b_video_note",
               b"com.unixnu.videodecoder.iris.avc", b"com.unixnu.videodecoder.iris.hevc",
               b"com.unixnu.videoencoder.iris.avc", b"com.unixnu.videoencoder.iris.hevc")
    if any(marker not in kernel for marker in markers):
        raise SystemExit("Rebuild video-kernel with Q8B Iris and VideoToolbox support")
    if (video_4k60 or video_hdr10) and b"[q8b-vpu] rate=" not in kernel:
        raise SystemExit("Rebuild video-kernel for VIDEO_4K60 (missing [q8b-vpu] rate=)")
    if video_hdr10 and b"enc p010 " not in kernel:
        raise SystemExit("Rebuild video-kernel for VIDEO_HDR10 (missing enc p010 marker)")


def video_4k60_profile(meta):
    # Early 480p and 1080p captures predate the frame-rate and resume fields.
    height = meta.get("video_height", 480)
    if type(height) is int and height in (480, 1080) and "video_frames" not in meta and "video_fps" not in meta:
        return False
    if any(type(meta.get(key)) is not type(value) or meta[key] != value for key, value in VIDEO_4K60.items()):
        raise ValueError("VIDEO_4K60 需要 2160p、60 FPS、600 帧和唤醒试验")
    return True


def video_hdr10_profile(meta):
    """Legacy trials omit video_hdr10. Only a complete 4K60 profile can opt in."""
    if "video_hdr10" not in meta:
        return False
    if meta["video_hdr10"] is not True or not video_4k60_profile(meta):
        raise ValueError("VIDEO_HDR10 需要 VIDEO_4K60 试验和布尔标记 video_hdr10=True")
    return True


def video_trial(trial, *, expect_4k60=None, expect_hdr10=None):
    words = trial["boot_args"].split()
    enabled = trial.get("video_test", False)
    selectors = [word for word in words if word.partition("=")[0] == "q8v"]
    if type(enabled) is not bool or selectors != (["q8v=1"] if enabled else []):
        raise ValueError("VPU 启动参数与试验清单不一致")
    if enabled and (trial.get("gpu_mode") != 4 or trial.get("ram_trial") != "setup"
                    or trial.get("motion_test") or "snapshot" in trial or "persistent_login" in trial
                    or not {"q8b-ram=1", "data-persist=0", "q8b-gpu=4", "q8b-uart=1"}.issubset(words)):
        raise ValueError("VPU 硬件自测需要原生 Metal 和独立 RAM 启动")
    video_4k60 = video_4k60_profile(trial)
    video_hdr10 = video_hdr10_profile(trial)
    if expect_hdr10 is not None and video_hdr10 != expect_hdr10:
        raise ValueError("试验清单与 VIDEO_HDR10 选择不一致")
    if expect_4k60 is not None:
        if video_4k60 != expect_4k60:
            raise ValueError("试验清单与 VIDEO_4K60 选择不一致")
        if enabled and (trial.get("video_resume") is not True or trial.get("video_height") not in (1080, 2160)):
            raise ValueError("新 VIDEO_CODEC 试验需要指定分辨率并启用唤醒")
    return enabled


def validate_gpu_addon(files, gpu, *, resident=False, motion=False, radio=False, h4=False, video=False,
                       network=False):
    if type(video) is not bool or (video and (gpu != 4 or resident or motion)):
        raise SystemExit("VIDEO_CODEC requires a native Metal RAM trial without motion")
    if motion and (gpu != 4 or resident):
        raise SystemExit("Motion requires a native Metal RAM trial")
    if type(radio) is not bool or (radio and (gpu != 4 or resident or motion)):
        raise SystemExit("RADIO_TRIAL requires a native Metal RAM trial without motion")
    if type(h4) is not bool or (h4 and not (radio or resident)):
        raise SystemExit("H4 userland requires a resident or radio runtime")
    if gpu not in ADRENO_FILES:
        if (files & METAL_TEST_FILES or TURNIP_DRIVER in files or NATIVE_PUBLISH in files
                or any(path.startswith(b"GPUBundles/NativeAdrenoMetal.bundle/") for path in files)):
            raise SystemExit("Hardware Metal addon requires GPU_MODE=3 or 4")
        return
    expected = NATIVE_FILES.keys() if resident else ADRENO_AUTH_FILES[gpu]
    if network:
        expected = expected | NETWORK_FILES.keys()
    if motion:
        expected = expected | MOTION_FILES
    if video:
        expected = expected | VIDEO_FILES
    if radio:
        expected = expected | RADIO_FILES
    if h4:
        expected = expected | RADIO_H4_FILES.keys()
        if resident:
            expected = expected | {RADIO_PROGRAM.encode()}
    if files != expected:
        raise SystemExit(f"GPU_MODE={gpu} addon entries mismatch: {sorted(files ^ expected)}")


def addon_files(addon, *, diagnostics=None, renderer=False, gpu_mode=0) -> set[bytes]:
    # M5 binds every installed executable to its trust module. Older profiles
    # only need the selected diagnostic jobs and, optionally, the renderer.
    size = addon.stat().st_size if isinstance(addon, Path) else len(addon)
    if not 24 <= size <= 64 * 1024**2:
        raise SystemExit("M4 addon exceeds DarwinBoot bounds or lacks its header")
    names = set()
    components = ADRENO_FILES.get(gpu_mode, RENDER_FILES if renderer else {})
    extra_modes = RADIO_H4_FILES | COMMISSIONING_AUDIO_FILES | NETWORK_FILES | DESKTOP_SCRIPTS
    selected = DIAGNOSTIC_FILES | extra_modes.keys()
    if gpu_mode in ADRENO_FILES:
        selected.update(components)
    elif renderer:
        selected.update((RENDER_PROGRAM, RENDER_PLIST))
    with (addon.open("rb") if isinstance(addon, Path) else io.BytesIO(addon)) as stream:
        magic, count, _, total = struct.unpack("<8sIIQ", stream.read(24))
        if magic != b"NGPUADD2" or total != size or not 0 < count <= 4096:
            raise SystemExit("Invalid M4 addon header")
        for _ in range(count):
            header = stream.read(24)
            if len(header) != 24:
                raise SystemExit("Truncated M4 addon entry")
            length, mode, length_raw, packed = struct.unpack("<IIQQ", header)
            if not 2 <= length <= 160 or not 0 < packed <= size - stream.tell():
                raise SystemExit("Invalid M4 addon entry")
            name = stream.read(length)
            if len(name) != length or not name.endswith(b"\0") or b"\0" in name[:-1]:
                raise SystemExit("Invalid M4 addon path")
            path = name[:-1]
            names.add(path)
            stream.seek(-length % 8, 1)
            expected_mode = components.get(path, extra_modes.get(path))
            if expected_mode is not None and mode != expected_mode:
                raise SystemExit(f"Invalid M4 file permissions: {path.decode()}")
            if (expected_mode is not None or path in DIAGNOSTIC_FILES) and not 0 < length_raw <= 64 * 1024**2:
                raise SystemExit("Invalid M4 component size")
            if diagnostics is not None and path in selected:
                decoder = zlib.decompressobj()
                try:
                    body = decoder.decompress(stream.read(packed), length_raw + 1)
                except zlib.error as exc:
                    raise SystemExit("Damaged M4 helper payload") from exc
                if not decoder.eof or decoder.unused_data or len(body) != length_raw:
                    raise SystemExit("Incomplete M4 helper payload")
                diagnostics[path] = mode, body
            else:
                stream.seek(packed, 1)
            stream.seek(-packed % 8, 1)
        if stream.tell() != size or len(names) != count:
            raise SystemExit("Inconsistent M4 addon directory")
    return names


def _probe_commands(binary, *, renderer=False, filetype=2, required_dylib=None):
    if len(binary) < 32 or struct.unpack_from("<II", binary) != (0xFEEDFACF, 0x100000C):
        raise SystemExit("Expected a thin arm64 helper")
    subtype, actual_type = struct.unpack_from("<II", binary, 8)
    if (subtype & 0xFFFFFF) != 2 or actual_type != filetype:
        raise SystemExit("Unexpected arm64e Mach-O file type")
    count, size = struct.unpack_from("<II", binary, 16)
    cursor, end = 32, 32 + size
    signature = None
    symtab = None
    backend = False
    found_dylib = False
    for _ in range(count):
        if end > len(binary) or cursor + 8 > end:
            raise SystemExit("Truncated helper load commands")
        command, length = struct.unpack_from("<II", binary, cursor)
        if length < 8 or cursor + length > end:
            raise SystemExit("Invalid helper load command")
        if (renderer or required_dylib) and command == 0xC:  # LC_LOAD_DYLIB
            if length < 24:
                raise SystemExit("Truncated library load command")
            name = struct.unpack_from("<I", binary, cursor + 8)[0]
            path, terminator, _ = binary[cursor + name:cursor + length].partition(b"\0")
            if renderer and (name < 24 or not terminator or not path.startswith(b"/")):
                raise SystemExit("Expected fixed renderd library paths")
            if renderer and path == b"/Library/" + RENDER_BACKEND:
                backend = True
            if required_dylib and name >= 24 and terminator and path == required_dylib:
                found_dylib = True
        if command == 0x2:  # LC_SYMTAB
            if length != 24 or symtab is not None:
                raise SystemExit("Ambiguous helper symbol table")
            symtab = struct.unpack_from("<4I", binary, cursor + 8)
        if command == 0x1D:  # LC_CODE_SIGNATURE
            if length != 16 or signature is not None:
                raise SystemExit("Ambiguous helper signature")
            offset, extent = struct.unpack_from("<II", binary, cursor + 8)
            if offset < end or extent < 20 or offset + extent != len(binary):
                raise SystemExit("Invalid helper signature range")
            signature = binary[offset:offset + extent]
        cursor += length
    if cursor != end or not signature:
        raise SystemExit("Missing helper signature")
    if renderer and not backend:
        raise SystemExit("Missing renderd backend dependency")
    if required_dylib and not found_dylib:
        raise SystemExit(f"Missing required library dependency: {required_dylib.decode()}")
    return end, offset, signature, symtab


def _has_external_symbol(binary, symtab, end, limit, target, *, defined):
    if symtab is None:
        return False
    symbols, count, strings, size = symtab
    if symbols < end or symbols + 16 * count > strings or strings + size > limit:
        raise SystemExit("Invalid helper symbol table")
    # Distinguish an exported section symbol from an undefined import in nlist_64.
    for pos in range(symbols, symbols + 16 * count, 16):
        name, kind, section, value = struct.unpack_from("<IBB2xQ", binary, pos)
        external = (kind == 0x0f and section != 0) if defined else (kind, section, value) == (1, 0, 0)
        if external and 0 < name <= size - len(target) and binary.startswith(target, strings + name):
            return True
    return False


def _load_plist(data, label):
    try:
        return plistlib.loads(data)
    except (ValueError, TypeError, OverflowError, plistlib.InvalidFileException, ExpatError) as exc:
        raise SystemExit(f"Invalid {label} plist") from exc


def _check_entitlements(signature, index, directory, hashes, special, expected, name):
    # codesign embeds XML and DER blobs. Both must match the signed special slots.
    for slot, magic in ((5, 0xFADE7171), (7, 0xFADE7172)):
        positions = [start for kind, start in index if kind == slot]
        if special < slot or len(positions) != 1 or positions[0] + 8 > len(signature):
            raise SystemExit(f"Missing or ambiguous {name} entitlements")
        start = positions[0]
        tag, size = struct.unpack_from(">II", signature, start)
        if tag != magic or size <= 8 or start + size > len(signature):
            raise SystemExit(f"Invalid {name} entitlements")
        blob = signature[start:start + size]
        if not directory.startswith(hashlib.sha256(blob).digest(), hashes - 32 * slot):
            raise SystemExit(f"Unsigned or damaged {name} entitlements")
        if slot == 5:
            policy = _load_plist(blob[8:], f"{name} entitlements")
            if expected == "preserve":
                if not isinstance(policy, dict) or not policy:
                    raise SystemExit(f"Unexpected {name} entitlements")
            elif policy != expected or any(policy.get(k) is not v for k, v in expected.items()):
                raise SystemExit(f"Unexpected {name} entitlements")


def _probe_cdhash(binary, label, signature, offset, *, bundle=None, library=False, entitlements=None):
    """Bind the signed arm64e binary and its signing identifier to the same CDHash."""
    if entitlements is None and label == RENDER_JOB:
        entitlements = {"com.apple.security.cs.allow-jit": True}
    magic, length, slots = struct.unpack_from(">III", signature)
    if magic != 0xFADE0CC0 or not 12 + 8 * slots <= length <= len(signature):
        raise SystemExit("Invalid helper signature container")
    index = list(struct.iter_unpack(">II", signature[12:12 + 8 * slots]))
    if entitlements is None and any(kind in (5, 7) for kind, _ in index):
        raise SystemExit("Unexpected diagnostic helper entitlements")
    primary = [start for kind, start in index if kind == 0]
    if len(primary) != 1 or not 12 + 8 * slots <= primary[0] <= length - 44:
        raise SystemExit("Missing or ambiguous primary CodeDirectory")
    start = primary[0]
    magic, size = struct.unpack_from(">II", signature, start)
    if magic != 0xFADE0C02 or not 44 <= size <= length - start or signature[start + 36:start + 38] != b"\x20\x02":
        raise SystemExit("Expected SHA-256 CodeDirectory")
    directory = signature[start:start + size]
    hashes, ident, special, pages, limit = struct.unpack_from(">5I", directory, 16)
    ident_end = hashes - 32 * special
    if not 44 <= ident < ident_end <= size:
        raise SystemExit("Invalid CodeDirectory identifier bounds")
    identifier, nul, _ = directory[ident:ident_end].partition(b"\0")
    if library:
        # codesign can append the linker UUID to the dylib's basename.
        identifier = identifier.partition(b"-")[0]
    if not identifier or not nul or identifier != label.encode():
        raise SystemExit("Unexpected helper signing identifier")
    if bundle is not None:
        for slot, data in ((1, bundle[0]), (3, bundle[1])):
            if special < slot or not directory.startswith(hashlib.sha256(data).digest(), hashes - 32 * slot):
                raise SystemExit("Bundle metadata does not match its CodeDirectory")
    if entitlements is not None:
        _check_entitlements(signature[:length], index, directory, hashes, special, entitlements,
                            "renderd" if label == RENDER_JOB else label)
    # Q8B signs 16 KiB pages up to the embedded signature blob.
    page_size = 16384
    if (directory[39] != 14 or limit != offset or pages != (limit + page_size - 1) // page_size
            or hashes + pages * 32 != size):
        raise SystemExit("Invalid helper CodeDirectory page layout")
    for page in range(pages):
        pos = page * page_size
        digest = hashlib.sha256(binary[pos:min(pos + page_size, limit)]).digest()
        if not directory.startswith(digest, hashes + page * 32):
            raise SystemExit("Helper executable page hash mismatch")
    return hashlib.sha256(directory).digest()[:20]


def _check_audio(entries):
    _, plist = entries.pop(AUDIO_CONTENTS + b"Info.plist")
    _, resources = entries.pop(AUDIO_CONTENTS + b"_CodeSignature/CodeResources")
    _, plugin = entries.pop(AUDIO_PROGRAM)
    if _load_plist(plist, "RadxaQ8BAudio") != AUDIO_INFO:
        raise SystemExit("Unexpected RadxaQ8BAudio HAL registration")
    end, limit, signature, symtab = _probe_commands(plugin, filetype=8)
    digest = _probe_cdhash(plugin, AUDIO_INFO["CFBundleIdentifier"], signature, limit, bundle=(plist, resources))
    if not _has_external_symbol(plugin, symtab, end, limit, f"_{AUDIO_FACTORY}\0".encode(), defined=True):
        raise SystemExit(f"RadxaQ8BAudio HAL must export {AUDIO_FACTORY}")
    return digest


def _check_nvme_load(entries):
    _, binary = entries.pop(NVME_LOAD_PROGRAM.encode())
    start, limit, signature, _ = _probe_commands(binary)
    if not re.search(rb"\bQ8B-NVME-LOAD-1\b", binary[start:limit]):
        raise SystemExit("Missing Q8B-NVME-LOAD-1 in the signed QcomMacosIO executable")
    return _probe_cdhash(binary, NVME_LOAD_ID, signature, limit)


def _check_h4_relay(entries):
    mode, binary = entries.pop(RADIO_PROGRAM.encode())
    start, limit, signature, _ = _probe_commands(binary)
    if mode != 0o755 or not all(marker in binary[start:limit] for marker in (b"--relay\0", b"/dev/q8b-bth4\0")):
        raise SystemExit("Missing executable Bluetooth H4 relay")
    return _probe_cdhash(binary, RADIO_JOB, signature, limit)


def _check_radio_h4(entries):
    try:
        type0_mode, type0 = entries.pop(RADIO_H4_TYPE0)
        tool_mode, bluetool = entries.pop(RADIO_H4_BLUETOOL)
        daemon_mode, daemon = entries.pop(RADIO_H4_DAEMON)
    except KeyError as exc:
        raise SystemExit("Missing BT_MODE=h4 Bluetooth userland runtime files") from exc
    if (type0_mode, tool_mode, daemon_mode) != (0o755, 0o755, 0o755):
        raise SystemExit("Unexpected BT_MODE=h4 userland file permissions")
    _, limit, signature, _ = _probe_commands(type0, filetype=6)
    type0_hash = _probe_cdhash(type0, "org.unixnu.bluetooth.Type0", signature, limit)
    start, limit, signature, _ = _probe_commands(bluetool, filetype=2)
    if b"kern.q8b_bt_h4_ready\0" not in bluetool[start:limit]:
        raise SystemExit("Rebuild radio-runtime: BlueTool is missing kern.q8b_bt_h4_ready")
    tool_hash = _probe_cdhash(bluetool, "org.unixnu.QcomMacos.BlueTool", signature, limit,
                              entitlements={"com.apple.private.security.no-container": True})
    _, limit, signature, _ = _probe_commands(daemon, filetype=2, required_dylib=RADIO_H4_DYLIB)
    daemon_hash = _probe_cdhash(daemon, "com.apple.bluetoothd", signature, limit, entitlements="preserve")
    return [type0_hash, tool_hash, daemon_hash]


def _check_diagnostic(entries, label, program, *, user=None, video_4k60=False, video_hdr10=False):
    agent = label == MOTION_JOB
    folder = "LaunchAgents" if agent else "LaunchDaemons"
    try:
        mode, binary = entries.pop(program.encode())
        job_mode, plist = entries.pop(f"Library/{folder}/{label}.plist".encode())
    except KeyError as exc:
        raise SystemExit("Missing RAM diagnostic helper or job") from exc
    if (mode, job_mode) != (0o755, 0o644):
        raise SystemExit("Unexpected diagnostic helper or job permissions")
    expected = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
                    ProcessType="Background", LaunchOnlyOnce=True)
    if user:
        expected["UserName"] = user
    if agent:
        expected["ProgramArguments"].append("--ram-motion")
        expected.update(ProcessType="Interactive", LimitLoadToSessionType="Aqua")
    if label == VIDEO_JOB:
        if video_hdr10:
            suffix = VIDEO_HDR10_SUFFIX
        else:
            suffix = VIDEO_4K60_SUFFIX if video_4k60 else ""
        expected["ProgramArguments"].extend(VIDEO_ARGUMENTS[suffix])
    job = _load_plist(plist, "diagnostic launchd")
    if label == RADIO_JOB and job.get("ProcessType") == "Interactive":
        expected["ProcessType"] = "Interactive"
    if job != expected or job["RunAtLoad"] is not True or job["LaunchOnlyOnce"] is not True:
        raise SystemExit("Unexpected diagnostic launchd job")
    end, limit, signature, symtab = _probe_commands(binary)
    if video_4k60 and b"--4k60\0" not in binary[end:limit]:
        raise SystemExit("Rebuild video-runtime with --4k60 in the signed video helper")
    if video_hdr10 and b"--hdr10\0" not in binary[end:limit]:
        raise SystemExit("Rebuild video-runtime with --hdr10 in the signed video helper")
    if label == VIDEO_JOB and any(key not in binary[:limit] for key in (
            b"kern.q8b_video_note\0", b"--resume\0", b"_VTCompressionSessionCreate", b"_VTDecompressionSessionCreate",
            b"RequireHardwareAcceleratedVideoEncoder", b"RequireHardwareAcceleratedVideoDecoder")):
        raise SystemExit("Missing hardware VideoToolbox probe in the signed helper")
    if agent and any(key not in binary[:limit] for key in
                     (b"--ram-motion", b"q8b-ram", b"lab", b"q8s", b"/private/tmp/q8b-motion-v2\0")):
        raise SystemExit("Invalid diagnostic motion program")
    digest = _probe_cdhash(binary, label, signature, limit)
    policy = label == ACCOUNT_JOB and _has_external_symbol(
        binary, symtab, end, limit, b"_ODRecordAuthenticationAllowed\0", defined=False)
    return digest, policy


def _check_renderer(files, entries, *, activation, turnip=False):
    if not turnip:
        missing = RENDER_FILES.keys() - files
        if missing:
            raise SystemExit(f"Rebuild cpu-metal-runtime (missing {sorted(name.decode() for name in missing)})")
        if files - RENDER_FILES.keys() - DIAGNOSTIC_FILES:
            raise SystemExit("Unexpected M4 addon installation entries")
    _, plist = entries.pop(RENDER_PLIST)
    job = _load_plist(plist, "renderd launchd")
    expected = dict(Label=RENDER_JOB, UserName="_windowserver", RunAtLoad=True,
                    KeepAlive=True, ProcessType="Interactive", ThrottleInterval=5,
                    ProgramArguments=["/Library/" + RENDER_PROGRAM.decode()])
    if activation:
        expected["EnvironmentVariables"] = {"QCOM_MACOS_TRIAL_CACHE": "1"}
    if (job != expected or job["RunAtLoad"] is not True or job["KeepAlive"] is not True
            or type(job["ThrottleInterval"]) is not int):
        raise SystemExit("Unexpected renderd launchd job")
    _, binary = entries.pop(RENDER_PROGRAM)
    _, limit, signature, _ = _probe_commands(binary, renderer=True)
    if turnip and (b"/Library/" + TURNIP_DRIVER + b"\0" not in binary[:limit]
                   or b"libvulkan_lvp.dylib" in binary[:limit]):
        raise SystemExit("GPU_MODE=3 requires renderd to load the Turnip driver")
    return _probe_cdhash(binary, RENDER_JOB, signature, limit)


def _check_mount_helper(entries, trust, *, dpu_mode, usb_bt=False, preload=False, relay=False):
    # The mount helper belongs exclusively to module four, before the Metal module.
    _, mount = entries.pop(MOUNT_PROGRAM)
    body_start, limit, signature, _ = _probe_commands(mount)
    mount_hash = _probe_cdhash(mount, "org.unixnu.QcomMacos.apfs_boot_util", signature, limit)
    if len(trust) < 24:
        raise SystemExit("Missing M5 trust modules")
    total, first, second, third, start, end = struct.unpack_from("<6I", trust)
    if (total != 5 or first != 24 or not first < second < third < start or end != start + 48
            or end > len(trust) or struct.unpack_from("<I16xI", trust, start) != (2, 1)
            or trust[start + 24:end] != mount_hash + struct.pack("<I", 2)):
        raise SystemExit("M5 APFS helper and trust module do not match")
    body = mount[body_start:limit]
    if dpu_mode and not re.search(rb"\bCAEnableIOSurfaceCompression\b", body):
        raise SystemExit("DPU_MODE requires CAEnableIOSurfaceCompression in the signed APFS mount helper")
    # Earlier helpers also set the compression preference, but only for modes 1 and 2.
    if dpu_mode == 3 and b"\0gop-hw-vblank\0" not in body:
        raise SystemExit("Rebuild adreno-runtime for DPU_MODE=3 (missing gop-hw-vblank in the signed APFS mount helper)")
    if usb_bt and dpu_mode and b"WindowServer,bluetoothd\0" not in body and b"WindowServer\0" not in body:
        raise SystemExit("Rebuild radio-runtime for wireless scanout (missing WindowServer,bluetoothd)")
    if preload and b"--preload\0" not in body:
        raise SystemExit("Rebuild radio-runtime for WMT preload in the signed APFS mount helper")
    if relay and b"--relay\0" not in body:
        raise SystemExit("Rebuild radio-runtime for early H4 relay in the signed APFS mount helper")


def _check_adreno_binaries(files, entries, gpu_mode):
    contents = NATIVE_CONTENTS if gpu_mode == 4 else METAL_CONTENTS
    name = "NativeAdrenoMetal" if gpu_mode == 4 else "XnuCpuMetal"
    label = "org.unixnu.QcomMacos.NativeAdrenoMetal" if gpu_mode == 4 else "org.xnulinux.XnuCpuMetal"
    _, plist = entries.pop(contents + b"Info.plist")
    _, resources = entries.pop(contents + b"_CodeSignature/CodeResources")
    info = _load_plist(plist, "Metal bundle")
    if (not isinstance(info, dict) or info.get("CFBundleExecutable") != name
            or info.get("CFBundlePackageType") != "BNDL" or info.get("CFBundleIdentifier") != label):
        raise SystemExit("Invalid Metal bundle identity")
    _, plugin = entries.pop(contents + b"MacOS/" + name.encode())
    _, limit, signature, _ = _probe_commands(plugin, filetype=8)
    plugin_hash = _probe_cdhash(plugin, label, signature, limit, bundle=(plist, resources))
    seal = _load_plist(resources, "Metal CodeResources")
    if not isinstance(seal, dict) or not isinstance(seal.get("files2"), dict):
        raise SystemExit("Invalid Metal resource seal")
    sealed = seal["files2"]
    if gpu_mode == 4:
        if entries.pop(NATIVE_PUBLISH) != (0o644, b"1\n"):
            raise SystemExit("Missing NativeMetal publication marker")
        _, metadata = entries.pop(NATIVE_BUILD)
        record = sealed.get("Resources/gpu-build.json")
        if not isinstance(record, dict) or record.get("hash2") != hashlib.sha256(metadata).digest():
            raise SystemExit("NativeMetal gpu-build.json does not match the signed bundle")
        try:
            build = json.loads(metadata)
        except ValueError as exc:
            raise SystemExit("Invalid NativeMetal gpu-build.json") from exc
        if (not isinstance(build, dict) or build.get("backend") != "native_adreno690"
                or build.get("board") != "Q8B" or build.get("abi_version") != 2
                or build.get("m2v_runtime") is not False or build.get("turnip_runtime") is not False):
            raise SystemExit("Expected a standalone Q8B A690 NativeMetal bundle")
        return [plugin_hash]

    children = {RENDER_PROGRAM: _check_renderer(files, entries, activation=False, turnip=True)}
    for path in TURNIP_FILES:
        if path.endswith(b".dylib"):
            _, library = entries.pop(path)
            _, limit, signature, _ = _probe_commands(library, filetype=6)
            label = path.rsplit(b"/", 1)[1].removesuffix(b".dylib").decode()
            children[path] = _probe_cdhash(library, label, signature, limit, library=True)
    for path, digest in children.items():
        record = sealed.get(path.removeprefix(contents).decode())
        if not isinstance(record, dict) or record.get("cdhash") != digest:
            raise SystemExit(f"Turnip bundle signature does not cover {path.decode()}")
    return [plugin_hash, *children.values()]


def validate_sidecars(addon: bytes, trust: bytes, *, activation=False, login=False, auth=False, motion=False,
                      radio=False, usb_bt=False, trial_flags=None, require_renderer=False, gpu_mode=0, resident=False,
                      dpu_mode=0, bt="probe", lan=False, video=False, video_4k60=False,
                      video_hdr10=False, commissioning_lan=False, commissioning_login=False,
                      commissioning_audio=False, network=False, display_audio=False) -> set[bytes]:
    """Validate the exact bytes going into the image, including all trial-only jobs."""
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4, trial=auth and not resident)
    if type(video_4k60) is not bool or (video_4k60 and not video):
        raise SystemExit("VIDEO_4K60 requires an VIDEO_CODEC RAM trial")
    if type(video_hdr10) is not bool or (video_hdr10 and not video_4k60):
        raise SystemExit("VIDEO_HDR10 requires an VIDEO_4K60 RAM trial")
    if type(usb_bt) is not bool or (usb_bt and not radio):
        raise SystemExit("BT_MODE=usb requires an RADIO_TRIAL trial")
    if type(lan) is not bool or (lan and not radio):
        raise SystemExit("LAN_PROBE=1 requires an RADIO_TRIAL trial")
    if sum((activation, login, auth)) > 1:
        raise SystemExit("Choose one RAM diagnostic mode")
    if resident and (gpu_mode not in RESIDENT_PROFILES.values() or activation or login or auth):
        raise SystemExit("Resident graphics require a production runtime without trial jobs")
    if type(gpu_mode) is not int or gpu_mode not in range(5) or (gpu_mode and not (auth or resident)):
        raise SystemExit("GPU_MODE requires a valid mode and the auth diagnostic runtime")
    require_renderer = require_renderer or resident
    h4_userland = bt == "h4"
    entries = {}
    files = addon_files(addon, diagnostics=entries, renderer=require_renderer, gpu_mode=gpu_mode)
    desktop = files & DESKTOP_SCRIPTS.keys()
    if desktop:
        if not resident:
            raise SystemExit("Desktop commands require a resident session")
        for name in desktop:
            _, body = entries.pop(name)
            source = Path(__file__).resolve().parents[2] / "board/runtime/desktop" / Path(name.decode()).name
            if body != source.read_bytes():
                raise SystemExit(f"Desktop command differs from its source: {name.decode()}")
        files = files - desktop
    audio_files = files & AUDIO_FILES.keys()
    if display_audio:
        if not resident or commissioning_lan or audio_files != AUDIO_FILES.keys():
            raise SystemExit("Display audio requires the signed resident HAL bundle")
        files = files - audio_files
    elif audio_files and not commissioning_audio:
        raise SystemExit("Unexpected display audio HAL in this runtime")
    if commissioning_login and not commissioning_lan:
        raise SystemExit("Login diagnostics require the NVMe commissioning profile")
    if type(commissioning_audio) is not bool or (commissioning_audio and not commissioning_login):
        raise SystemExit("RadxaQ8BAudio requires the NVMe login commissioning profile")
    if commissioning_lan:
        if not (resident and gpu_mode == 4 and h4_userland and lan) or motion or video or usb_bt:
            raise SystemExit("NVMe wired commissioning requires the resident radio H4 profile")
        expected_files = NATIVE_FILES.keys() | RADIO_FILES | RADIO_H4_FILES.keys()
        if commissioning_login:
            expected_files |= LOGINLOG_FILES
        if commissioning_audio:
            expected_files |= COMMISSIONING_AUDIO_FILES.keys()
        if files != expected_files:
            raise SystemExit("Unexpected NVMe wired commissioning payload")
    else:
        validate_gpu_addon(files, gpu_mode, resident=resident, motion=motion, radio=radio, h4=h4_userland,
                           video=video, network=network)
    probes = []
    if gpu_mode in ADRENO_FILES:
        _check_mount_helper(entries, trust, dpu_mode=dpu_mode, usb_bt=usb_bt,
                            preload=bt in RADIO_PRELOAD, relay=bt == "h4")
        probes.extend(_check_adreno_binaries(files, entries, gpu_mode))
    elif require_renderer:
        probes.append(_check_renderer(files, entries, activation=activation))
    helpers = []
    if network:
        helpers.append(_check_diagnostic(entries, NETWORK_JOB, NETWORK_PROGRAM))
    if activation:
        helpers.append(_check_diagnostic(entries, BOOTLOG_JOB, BOOTLOG_PROGRAM))
    if login or auth:
        helpers.append(_check_diagnostic(entries, ACCOUNT_JOB, ACCOUNT_PROGRAM, user="nobody"))
    if commissioning_login and b"login-log=1\0" not in entries[LOGINLOG_PROGRAM.encode()][1]:
        raise SystemExit("Rebuild radio-runtime with commissioning login diagnostics")
    if auth or commissioning_login:
        helpers.append(_check_diagnostic(entries, LOGINLOG_JOB, LOGINLOG_PROGRAM))
    if gpu_mode == 4 and auth:
        _, binary = entries[METAL_TEST_PROGRAM.encode()]
        _, limit, _, _ = _probe_commands(binary)
        signed = binary[:limit]
        for name in NATIVE_PROBE_MARKERS:
            if not re.search(rb"\b" + name + rb"\b", signed):
                raise SystemExit(f"NativeMetal test helper is missing {name.decode()}")
    if gpu_mode in ADRENO_FILES and auth:
        helpers.append(_check_diagnostic(entries, METAL_TEST_JOB, METAL_TEST_PROGRAM))
    if motion:
        helpers.append(_check_diagnostic(entries, MOTION_JOB, MOTION_PROGRAM))
    if video:
        helpers.append(_check_diagnostic(entries, VIDEO_JOB, VIDEO_PROGRAM, video_4k60=video_4k60,
                                         video_hdr10=video_hdr10))
    if radio:
        marker = {"load": b"--preload\0", "auto": b"system=auto", "h4": b"--relay\0"}.get(bt)
        if marker or lan:
            _, binary = entries[RADIO_PROGRAM.encode()]
            start, limit, _, _ = _probe_commands(binary)
            signed = binary[start:limit]
            if marker and marker not in signed:
                raise SystemExit(f"Rebuild radio-runtime for BT_MODE={bt} in the signed radio helper")
            if lan and b"[q8b-lan] port=" not in signed:
                raise SystemExit("LAN_PROBE=1 requires [q8b-lan] port= in the signed radio-runtime radio helper")
            if commissioning_lan and b"[q8b-lan] port=%u service=" not in signed:
                raise SystemExit("Rebuild radio-runtime with NVMe Ethernet service support")
        helpers.append(_check_diagnostic(entries, RADIO_JOB, RADIO_PROGRAM))
    elif h4_userland:
        probes.append(_check_h4_relay(entries))
    if h4_userland:
        probes.extend(_check_radio_h4(entries))
    if commissioning_audio or display_audio:
        probes.append(_check_audio(entries))
    if commissioning_audio:
        probes.append(_check_nvme_load(entries))
    if entries:
        raise SystemExit("RAM diagnostic helper and job do not match the selected trial")
    probes.extend(digest for digest, _ in helpers)
    # Every Q8B runtime has three Apple modules and the APFS helper.
    # NativeMetal links its compiler into one plugin. Turnip and regular
    # XnuCpuMetal have six graphics hashes including the renderd worker.
    metal = RENDER_PROGRAM in files or gpu_mode == 4
    if probes and not metal:
        raise SystemExit("RAM diagnostics require the Metal runtime")
    graphics_hashes = 1 if gpu_mode == 4 else 6
    extra_hashes = 2 * int(commissioning_audio) + int(display_audio)
    if h4_userland:
        extra_hashes += len(RADIO_H4_FILES) + int(not radio)
    modules, expected = (5, graphics_hashes + len(helpers) + extra_hashes) if metal else (4, 1)
    if len(set(probes)) != len(probes):
        raise SystemExit("M4 helpers must have distinct CDHashes")
    directory_size = 4 * (1 + modules)
    if len(trust) < directory_size or struct.unpack_from("<I", trust)[0] != modules:
        raise SystemExit("Rebuild cpu-metal-runtime or mount-runtime with matching trust modules")
    start = struct.unpack_from("<I", trust, 4 * modules)[0]
    if (start < directory_size or start + 24 + 24 * expected != len(trust) or
            struct.unpack_from("<I16xI", trust, start) != (2, expected)):
        raise SystemExit("Q8B addon and trust module variants do not match")
    records = list(struct.iter_unpack("<20sI", trust[start + 24:]))
    if gpu_mode in ADRENO_FILES and records != sorted(records):
        raise SystemExit("M5 graphics trust module is not ordered by CDHash")
    for probe in probes:
        if [kind for digest, kind in records if digest == probe] != [2]:
            raise SystemExit("M4 executable and trust module do not match")
    account_policy = any(policy for _, policy in helpers)
    if auth and not account_policy:
        raise SystemExit("Rebuild cpu-metal-runtime with the account policy observer for auth")
    if account_policy and trial_flags is not None:
        trial_flags["account_policy"] = True
    if gpu_mode == 4 and auth and trial_flags is not None:
        trial_flags["metal_shader_test"] = True
        trial_flags["metal_device_check"] = True
        if motion:
            trial_flags["motion_test"] = True
        if video_hdr10:
            trial_flags.update(VIDEO_HDR10)
        elif video:
            trial_flags.update(VIDEO_4K60 if video_4k60 else VIDEO_1080P)
        if radio:
            trial_flags["radio_test"] = True
    return files | desktop | audio_files


def validate_renderer(addon: bytes, trust: bytes, *, auth=False, trial_flags=None, gpu_mode=0, resident=False,
                      dpu_mode=0, motion=False, radio=False, usb_bt=False, bt="probe", lan=False, video=False,
                      video_4k60=False, video_hdr10=False, network=False, display_audio=False) -> int:
    """Check the selected graphics runtime and return the expected BootLog A files count."""
    files = validate_sidecars(addon, trust, auth=auth, trial_flags=trial_flags,
                              require_renderer=True, gpu_mode=gpu_mode, resident=resident, dpu_mode=dpu_mode,
                              motion=motion, radio=radio, usb_bt=usb_bt, bt=bt, lan=lan, video=video,
                              video_4k60=video_4k60, video_hdr10=video_hdr10, network=network,
                              display_audio=display_audio)
    return len(files)


def validate_runtime(stage: Path, original_path: Path, *, gpu_mode=0, dpu_mode=0, network=False,
                     bluetooth=False, display_audio=False):
    trust = (stage / "kernel.macho.trustcache").read_bytes()
    validate_renderer((stage / "kernel.macho.gpuaddon").read_bytes(), trust, gpu_mode=gpu_mode,
                      resident=True, dpu_mode=dpu_mode, network=network, bt="h4" if bluetooth else "probe",
                      display_audio=display_audio)
    original_trust = hashlib.sha256(original_path.read_bytes()).hexdigest()
    validate_original_trust(trust, original_trust)
    return original_trust


def validate_original_trust(trust, expected_sha256):
    # trust-append-module shifts the three IPSW offsets by two 32-bit entries
    # for the APFS helper and Metal modules. The IPSW bytes must match exactly.
    if len(trust) < 24:
        raise SystemExit("Missing M4 trust modules")
    total, *starts = struct.unpack_from("<6I", trust)
    if total != 5 or not 24 == starts[0] < starts[1] < starts[2] < starts[3] < starts[4] < len(trust):
        raise SystemExit("Invalid M4 trust module offsets")
    original = struct.pack("<4I", 3, *(start - 8 for start in starts[:3])) + trust[24:starts[3]]
    if hashlib.sha256(original).hexdigest() != expected_sha256:
        raise SystemExit("M4 runtime must retain the three original IPSW trust modules")
