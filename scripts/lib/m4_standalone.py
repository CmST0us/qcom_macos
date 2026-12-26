"""Checks shared by staging and packaging the resident Q8B graphics system."""
import struct
from pathlib import Path


GRAPHICS_ARGS = (
    "offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4 "
    "offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1 "
    "offline-legacy-validate=1 offline-legacy-transfer=1 vsync=60 "
    "dpu-scanout=0 gop-hw-vblank=0 fb-gpu=0 fb-half=2 backlight-control=0 "
    "ethernet=1 log-display=1 gpu-addon=1 q8b-metal=1 log-gpu=1 ci-mps=0 "
    "q8b-hid=1 aks-keybag=1 data-fua=1 launchdsuffix=release"
)


def validate_boot_args(args: str):
    # Q8BStart reads at most 990 ASCII bytes from BOOT_ARGS.TXT.
    if not args.isascii() or not args.isprintable() or len(args) > 990:
        raise SystemExit("M4 boot arguments would be truncated or changed by Q8BStart")
    words = args.split()
    keys = {word.partition("=")[0] for word in words}
    forbidden = {"autoreset", "q8b-shot", "build-tag", "data-reset", "passcode-reset", "armcpu-spi-ipi",
                 "exc-name", "q8b-ram", "q8b-rtc"}
    if len(keys) != len(words) or keys & forbidden:
        raise SystemExit("Duplicate, trial or unsafe M4 boot arguments")
    required = (
        "vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
        "smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 data-init-empty=1 "
        "aks-data-identity=2 data-persist=2 log-reserve=1024 apfs-boot-shim=1 "
    ) + GRAPHICS_ARGS
    missing = set(required.split()).difference(words)
    if missing:
        raise SystemExit(f"Missing M4 boot arguments: {sorted(missing)}")


def validate_kernel(kernel: bytes):
    for marker in (b"[q8b-gop]", b"NativeLegacyDisplay", b"Q8BSoftwareMetal", b"Q8BEthernet",
                   b"q8b-hid", b"aks-keybag"):
        if marker not in kernel:
            raise SystemExit(f"Rebuild m3b-kernel with M4 support (missing {marker.decode()})")


def addon_files(path: Path) -> set[bytes]:
    # Walk the NGPUADD2 directory without inflating the renderer or Lavapipe.
    size = path.stat().st_size
    if not 24 <= size <= 64 * 1024**2:
        raise SystemExit("M4 addon exceeds DarwinBoot bounds or lacks its header")
    names = set()
    with path.open("rb") as stream:
        magic, count, _, total = struct.unpack("<8sIIQ", stream.read(24))
        if magic != b"NGPUADD2" or total != size:
            raise SystemExit("Invalid M4 addon header")
        for _ in range(count):
            header = stream.read(24)
            if len(header) != 24:
                raise SystemExit("Truncated M4 addon entry")
            length, _, _, packed = struct.unpack("<IIQQ", header)
            if not 2 <= length <= 160 or not 0 < packed <= size - stream.tell():
                raise SystemExit("Invalid M4 addon entry")
            name = stream.read(length)
            if len(name) != length or not name.endswith(b"\0"):
                raise SystemExit("Invalid M4 addon path")
            names.add(name[:-1])
            stream.seek((-length % 8) + packed + (-packed % 8), 1)
        if stream.tell() != size or len(names) != count:
            raise SystemExit("Inconsistent M4 addon directory")
    return names


def validate_runtime(stage: Path, original_path: Path):
    files = addon_files(stage / "kernel.macho.gpuaddon")
    bundle = b"GPUBundles/XnuCpuMetal.bundle/Contents/"
    required = {
        b"bootshim/apfs_boot_util", b"Library/LaunchDaemons/org.unixnu.q8b.renderd.plist",
        bundle + b"MacOS/XnuCpuMetal", bundle + b"Helpers/q8b-renderd",
        bundle + b"Frameworks/libvulkan_lvp.dylib", bundle + b"Frameworks/libxnu_m2v.dylib",
        bundle + b"Frameworks/libxnu_renderer.dylib",
    }
    missing = required - files
    if missing:
        raise SystemExit(f"Rebuild m4-runtime (missing {sorted(name.decode() for name in missing)})")

    # trust-append-module shifts the three IPSW offsets by two 32-bit entries
    # for the APFS helper and Metal modules. The IPSW bytes must match exactly.
    original = original_path.read_bytes()
    trust = (stage / "kernel.macho.trustcache").read_bytes()
    if len(original) < 16 or len(trust) < 24:
        raise SystemExit("Missing M4 trust modules")
    count, *offsets = struct.unpack_from("<4I", original)
    total, *starts = struct.unpack_from("<6I", trust)
    if (count != 3 or total != 5 or offsets[0] != 16
            or starts[:3] != [offset + 8 for offset in offsets]
            or not starts[3] < starts[4] < len(trust)
            or trust[24:starts[3]] != original[16:]):
        raise SystemExit("M4 runtime must retain the three original IPSW trust modules")
