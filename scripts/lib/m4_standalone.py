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

BOOTLOG_JOB = "org.unixnu.q8b.bootlog"
BOOTLOG_PROGRAM = "Library/PrivilegedHelperTools/q8b-bootlog"
BOOTLOG_FILES = {
    BOOTLOG_PROGRAM.encode(), f"Library/LaunchDaemons/{BOOTLOG_JOB}.plist".encode(),
}
ACCOUNT_JOB = "org.unixnu.q8b.account"
ACCOUNT_PROGRAM = "Library/PrivilegedHelperTools/q8b-account"
ACCOUNT_FILES = {
    ACCOUNT_PROGRAM.encode(), f"Library/LaunchDaemons/{ACCOUNT_JOB}.plist".encode(),
}
LOGINLOG_JOB = "org.unixnu.q8b.loginlog"
LOGINLOG_PROGRAM = "Library/PrivilegedHelperTools/q8b-loginlog"
LOGINLOG_FILES = {
    LOGINLOG_PROGRAM.encode(), f"Library/LaunchDaemons/{LOGINLOG_JOB}.plist".encode(),
}
METAL_TEST_JOB = "com.q8b.metal-test"
METAL_TEST_PROGRAM = "Library/PrivilegedHelperTools/q8b-metal-test"
NATIVE_PROBE_MARKERS = (b"q8b_m5_compute", b"q8b_m5_vertex", b"q8b_m5_fragment",
                        b"_MTLCopyAllDevices", b"registryID", b"Adreno 690")
METAL_TEST_FILES = {
    METAL_TEST_PROGRAM.encode(), f"Library/LaunchDaemons/{METAL_TEST_JOB}.plist".encode(),
}
MOTION_JOB = "org.unixnu.q8b.motion"
MOTION_PROGRAM = "Library/PrivilegedHelperTools/q8b-motion"
MOTION_FILES = {MOTION_PROGRAM.encode(), f"Library/LaunchAgents/{MOTION_JOB}.plist".encode()}
DIAGNOSTIC_FILES = BOOTLOG_FILES | ACCOUNT_FILES | LOGINLOG_FILES | METAL_TEST_FILES | MOTION_FILES

MOUNT_PROGRAM = b"bootshim/apfs_boot_util"
RENDER_JOB = "org.unixnu.q8b.renderd"
RENDER_PLIST = f"Library/LaunchDaemons/{RENDER_JOB}.plist".encode()
METAL_CONTENTS = b"GPUBundles/XnuCpuMetal.bundle/Contents/"
RENDER_PROGRAM = METAL_CONTENTS + b"Helpers/q8b-renderd"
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
M5_FILES = {3: TURNIP_FILES, 4: NATIVE_FILES}
M5_AUTH_FILES = {mode: files.keys() | ACCOUNT_FILES | LOGINLOG_FILES | METAL_TEST_FILES
                 for mode, files in M5_FILES.items()}
RESIDENT_PROFILES = {"m4-init": 0, "m5-init": 4}
M5_MEMORY_MIB = 12256
GRAPHICS_MEMORY_MAP = {"PackedRAMDisk", "TrustCache", "RootPolicies", "GpuAddon"}
SCANOUT_SELECTORS = {"q8b-dpu", "vmm-hide", "vsync", "dpu-scanout", "gop-hw-vblank", "fb-gpu", "offline-legacy-transfer"}


def parse_standalone_args(parser):
    parser.add_argument("--dpu", choices=("0", "2", "3"), action="append", help="M5 resident display mode")
    args = parser.parse_args()
    if args.dpu and len(args.dpu) != 1:
        parser.error("Specify --dpu only once")
    args.dpu = int(args.dpu[0]) if args.dpu else 0
    return args


def validate_dpu_mode(dpu_mode, *, native, trial=False):
    modes = (0, 1, 2, 3) if trial else (0, 2, 3)
    if type(dpu_mode) is not int or dpu_mode not in modes or (dpu_mode and not native):
        raise SystemExit("M5_DPU requires native M5_GPU=4 and mode 1 is one-shot only")


def scanout_args(dpu_mode):
    # NativeLegacyDisplay defaults to transfer=1. Spend those bytes on the
    # board selector and WindowServer's linear BGRA policy in both profiles.
    transfer = f"q8b-dpu={dpu_mode} vmm-hide=WindowServer" if dpu_mode else "offline-legacy-transfer=1"
    return f"{transfer} vsync=60 dpu-scanout=0 gop-hw-vblank={int(dpu_mode == 3)}"


def graphics_args(gpu_mode, dpu_mode):
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4)
    metal = "q8b-gpu=4 q8b-metal=2" if gpu_mode == 4 else "q8b-metal=1"
    return (
        "offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4 "
        "offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1 "
        f"offline-legacy-validate=1 {scanout_args(dpu_mode)} fb-gpu=0 fb-half=2 backlight-control=0 "
        f"ethernet=1 log-display=1 gpu-addon=1 {metal} log-gpu=1 ci-mps=0 "
        "q8b-hid=1 aks-keybag=1 data-fua=1 launchdsuffix=release"
    )


def validate_boot_args(args: str, *, usb_host=None, gpu_mode=0, dpu_mode=0):
    # Q8BStart reads at most 990 ASCII bytes from BOOT_ARGS.TXT.
    if not args.isascii() or not args.isprintable() or len(args) > 990:
        raise SystemExit("Resident boot arguments would be truncated or changed by Q8BStart")
    words = args.split()
    keys = {word.partition("=")[0] for word in words}
    if type(gpu_mode) is not int or gpu_mode not in RESIDENT_PROFILES.values():
        raise SystemExit("Unsupported resident graphics mode")
    graphics = graphics_args(gpu_mode, dpu_mode)
    forbidden = {"autoreset", "q8b-shot", "build-tag", "data-reset", "passcode-reset", "armcpu-spi-ipi",
                 "exc-name", "q8b-ram", "q8b-rtc", "q8b-login-trace", "lab"}
    if dpu_mode:
        forbidden.add("offline-legacy-transfer")
    else:
        forbidden.update(("q8b-dpu", "vmm-hide"))
    if gpu_mode == 4:
        allowed = {"q8b-gpu", "q8b-metal", "q8b-usb", "q8b-hid", "q8b-dpu"}
        forbidden.update(key for key in keys if key.startswith("q8b-") and key not in allowed)
        forbidden.update(("serial", "q8s", "autoreset-clean", "boot-ui-trace", "boot-ui-focus3",
                          "diag-export", "exec-log", "storage-probe"))
    else:
        forbidden.add("q8b-gpu")
    if len(keys) != len(words) or keys & forbidden:
        raise SystemExit("Duplicate, trial or unsafe resident boot arguments")
    if "q8b-usb" in keys and "q8b-usb=1" not in words:
        raise SystemExit("Invalid resident USB host selector")
    if usb_host is not None and ("q8b-usb=1" in words) != usb_host:
        raise SystemExit("Restage the image with the requested USB host setting")
    required = (
        "vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
        "smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 data-init-empty=1 "
        "aks-data-identity=2 data-persist=2 log-reserve=1024 apfs-boot-shim=1 "
    ) + graphics
    missing = set(required.split()).difference(words)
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
            raise SystemExit(f"Missing M5_DPU={dpu_mode} kernel marker {marker.decode()}")


def validate_kernel(kernel: bytes, *, usb_host=False, gpu_mode=0, dpu_mode=0):
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4)
    if (type(gpu_mode) is not int or gpu_mode not in RESIDENT_PROFILES.values()
            or (b"[q8b-gpu]" in kernel) != (gpu_mode == 4)):
        raise SystemExit("Resident profile and Adreno kernel marker [q8b-gpu] do not match")
    if usb_host and (b"Q8BUsbXhci" not in kernel or b"[q8b-usb]" not in kernel):
        raise SystemExit("Rebuild m3b-kernel with Q8B USB host support")
    metal = (b"NativeAdrenoMetal", b"Q8BAdrenoClient", b"data-init-empty") if gpu_mode == 4 else (b"Q8BSoftwareMetal",)
    validate_dpu_kernel(kernel, dpu_mode)
    dpu = (b"vmm-hide",) if dpu_mode else ()
    for marker in (b"[q8b-gop]", b"NativeLegacyDisplay", b"Q8BEthernet", b"q8b-hid", b"aks-keybag", *metal, *dpu):
        if marker not in kernel:
            raise SystemExit(f"Missing resident graphics kernel marker {marker.decode()}")


def validate_m5_handoff(log):
    # QEMU virt maps 16 GiB at 1 GiB. DarwinBoot chooses the physical base
    # from EFI and preserves the virtual offset within its 32 MiB block.
    rows = re.findall(r"DARWINBOOT: ARM64 va=(0x[\da-fA-F]+) pa=(0x[\da-fA-F]+) "
                      r"args=(0x[\da-fA-F]+) entry=(0x[\da-fA-F]+) owned=(0x[\da-fA-F]+)\s*$", log, re.M)
    if len(rows) != 1:
        raise SystemExit("Expected a single M5 DarwinBoot memory handoff")
    virtual, base, args, entry, span = (int(value, 16) for value in rows[0])
    if (span != M5_MEMORY_MIB << 20 or virtual >> 48 != 0xFFFF or (base - virtual) % (32 << 20)
            or base % 16384 or args % 16384 or entry % 4
            or not 0x40000000 <= base <= entry < args < base + span <= 0x440000000):
        raise SystemExit("Invalid M5 physical memory window or kernel handoff addresses")


def validate_auth_kernel(kernel: bytes):
    if b"[Q8B] loginlog status=" not in kernel:
        raise SystemExit("Rebuild m3b-kernel with loginlog diagnostics")


def validate_gpu_addon(files, gpu, *, resident=False, motion=False):
    if motion and (gpu != 4 or resident):
        raise SystemExit("Motion requires a native Metal RAM trial")
    if gpu not in M5_FILES:
        if (files & METAL_TEST_FILES or TURNIP_DRIVER in files or NATIVE_PUBLISH in files
                or any(path.startswith(b"GPUBundles/NativeAdrenoMetal.bundle/") for path in files)):
            raise SystemExit("Hardware Metal addon requires M5_GPU=3 or 4")
        return
    expected = NATIVE_FILES.keys() if resident else M5_AUTH_FILES[gpu]
    if motion:
        expected = expected | MOTION_FILES
    if files != expected:
        raise SystemExit(f"M5_GPU={gpu} addon entries mismatch: {sorted(files ^ expected)}")


def addon_files(addon, *, diagnostics=None, renderer=False, gpu_mode=0) -> set[bytes]:
    # M5 binds every installed executable to its trust module. Older profiles
    # only need the selected diagnostic jobs and, optionally, the renderer.
    size = addon.stat().st_size if isinstance(addon, Path) else len(addon)
    if not 24 <= size <= 64 * 1024**2:
        raise SystemExit("M4 addon exceeds DarwinBoot bounds or lacks its header")
    names = set()
    components = M5_FILES.get(gpu_mode, RENDER_FILES if renderer else {})
    selected = DIAGNOSTIC_FILES.copy()
    if gpu_mode in M5_FILES:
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
            expected_mode = components.get(path)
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


def _probe_commands(binary, *, renderer=False, filetype=2):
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
    for _ in range(count):
        if end > len(binary) or cursor + 8 > end:
            raise SystemExit("Truncated helper load commands")
        command, length = struct.unpack_from("<II", binary, cursor)
        if length < 8 or cursor + length > end:
            raise SystemExit("Invalid helper load command")
        if renderer and command == 0xC:  # LC_LOAD_DYLIB
            if length < 24:
                raise SystemExit("Truncated renderd library command")
            name = struct.unpack_from("<I", binary, cursor + 8)[0]
            path, terminator, _ = binary[cursor + name:cursor + length].partition(b"\0")
            if name < 24 or not terminator or not path.startswith(b"/"):
                raise SystemExit("Expected fixed renderd library paths")
            if path == b"/Library/" + RENDER_BACKEND:
                backend = True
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
    return end, offset, signature, symtab


def _imports_account_policy(binary, symtab, end, limit):
    if symtab is None:
        return False
    symbols, count, strings, size = symtab
    if symbols < end or symbols + 16 * count > strings or strings + size > limit:
        raise SystemExit("Invalid account helper symbol table")
    target = b"_ODRecordAuthenticationAllowed\0"
    # Only an undefined external nlist_64 entry is an import. A literal,
    # local definition or an occurrence in another helper proves nothing.
    for pos in range(symbols, symbols + 16 * count, 16):
        name, kind, section, value = struct.unpack_from("<IBB2xQ", binary, pos)
        if (kind, section, value) == (1, 0, 0) and 0 < name <= size - len(target):
            if binary.startswith(target, strings + name):
                return True
    return False


def _load_plist(data, label):
    try:
        return plistlib.loads(data)
    except (ValueError, TypeError, OverflowError, plistlib.InvalidFileException, ExpatError) as exc:
        raise SystemExit(f"Invalid {label} plist") from exc


def _check_renderer_entitlements(signature, index, directory, hashes, special):
    # codesign embeds XML and DER blobs. Both must match the signed special slots.
    for slot, magic in ((5, 0xFADE7171), (7, 0xFADE7172)):
        positions = [start for kind, start in index if kind == slot]
        if special < slot or len(positions) != 1 or positions[0] + 8 > len(signature):
            raise SystemExit("Missing or ambiguous renderd entitlements")
        start = positions[0]
        tag, size = struct.unpack_from(">II", signature, start)
        if tag != magic or size <= 8 or start + size > len(signature):
            raise SystemExit("Invalid renderd entitlements")
        blob = signature[start:start + size]
        if not directory.startswith(hashlib.sha256(blob).digest(), hashes - 32 * slot):
            raise SystemExit("Unsigned or damaged renderd entitlements")
        if slot == 5:
            policy = _load_plist(blob[8:], "renderd entitlements")
            jit = "com.apple.security.cs.allow-jit"
            if policy != {jit: True} or policy[jit] is not True:
                raise SystemExit("Unexpected renderd entitlements")


def _probe_cdhash(binary, label, signature, offset, *, bundle=None, library=False):
    """Bind the signed arm64e executable and its launchd identity to the same CDHash."""
    magic, length, slots = struct.unpack_from(">III", signature)
    if magic != 0xFADE0CC0 or not 12 + 8 * slots <= length <= len(signature):
        raise SystemExit("Invalid helper signature container")
    index = list(struct.iter_unpack(">II", signature[12:12 + 8 * slots]))
    if label != RENDER_JOB and any(kind in (5, 7) for kind, _ in index):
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
                raise SystemExit("Metal bundle metadata does not match its CodeDirectory")
    if label == RENDER_JOB:
        _check_renderer_entitlements(signature[:length], index, directory, hashes, special)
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


def _check_diagnostic(entries, label, program, *, user=None):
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
    job = _load_plist(plist, "diagnostic launchd")
    if job != expected or job["RunAtLoad"] is not True or job["LaunchOnlyOnce"] is not True:
        raise SystemExit("Unexpected diagnostic launchd job")
    end, limit, signature, symtab = _probe_commands(binary)
    if agent and any(key not in binary[:limit] for key in
                     (b"--ram-motion", b"q8b-ram", b"lab", b"q8s", b"/private/tmp/q8b-motion-v2\0")):
        raise SystemExit("Invalid diagnostic motion program")
    digest = _probe_cdhash(binary, label, signature, limit)
    policy = label == ACCOUNT_JOB and _imports_account_policy(binary, symtab, end, limit)
    return digest, policy


def _check_renderer(files, entries, *, activation, turnip=False):
    if not turnip:
        missing = RENDER_FILES.keys() - files
        if missing:
            raise SystemExit(f"Rebuild m4-runtime (missing {sorted(name.decode() for name in missing)})")
        if files - RENDER_FILES.keys() - DIAGNOSTIC_FILES:
            raise SystemExit("Unexpected M4 addon installation entries")
    _, plist = entries.pop(RENDER_PLIST)
    job = _load_plist(plist, "renderd launchd")
    expected = dict(Label=RENDER_JOB, UserName="_windowserver", RunAtLoad=True,
                    KeepAlive=True, ProcessType="Interactive", ThrottleInterval=5,
                    ProgramArguments=["/Library/" + RENDER_PROGRAM.decode()])
    if activation:
        expected["EnvironmentVariables"] = {"Q8B_TRIAL_CACHE": "1"}
    if (job != expected or job["RunAtLoad"] is not True or job["KeepAlive"] is not True
            or type(job["ThrottleInterval"]) is not int):
        raise SystemExit("Unexpected renderd launchd job")
    _, binary = entries.pop(RENDER_PROGRAM)
    _, limit, signature, _ = _probe_commands(binary, renderer=True)
    if turnip and (b"/Library/" + TURNIP_DRIVER + b"\0" not in binary[:limit]
                   or b"libvulkan_lvp.dylib" in binary[:limit]):
        raise SystemExit("M5_GPU=3 requires renderd to load the Turnip driver")
    return _probe_cdhash(binary, RENDER_JOB, signature, limit)


def _check_mount_helper(entries, trust, *, dpu_mode):
    # The mount helper belongs exclusively to module four, before the Metal module.
    _, mount = entries.pop(MOUNT_PROGRAM)
    body_start, limit, signature, _ = _probe_commands(mount)
    mount_hash = _probe_cdhash(mount, "org.unixnu.q8b.apfs_boot_util", signature, limit)
    if len(trust) < 24:
        raise SystemExit("Missing M5 trust modules")
    total, first, second, third, start, end = struct.unpack_from("<6I", trust)
    if (total != 5 or first != 24 or not first < second < third < start or end != start + 48
            or end > len(trust) or struct.unpack_from("<I16xI", trust, start) != (2, 1)
            or trust[start + 24:end] != mount_hash + struct.pack("<I", 2)):
        raise SystemExit("M5 APFS helper and trust module do not match")
    body = mount[body_start:limit]
    if dpu_mode and not re.search(rb"\bCAEnableIOSurfaceCompression\b", body):
        raise SystemExit("M5_DPU requires CAEnableIOSurfaceCompression in the signed APFS mount helper")
    # Earlier helpers also set the compression preference, but only for modes 1 and 2.
    if dpu_mode == 3 and b"\0gop-hw-vblank\0" not in body:
        raise SystemExit("Rebuild m5-runtime for M5_DPU=3 (missing gop-hw-vblank in the signed APFS mount helper)")


def _check_m5_binaries(files, entries, gpu_mode):
    contents = NATIVE_CONTENTS if gpu_mode == 4 else METAL_CONTENTS
    name = "NativeAdrenoMetal" if gpu_mode == 4 else "XnuCpuMetal"
    label = "org.unixnu.q8b.NativeAdrenoMetal" if gpu_mode == 4 else "org.xnulinux.XnuCpuMetal"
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
                      trial_flags=None, require_renderer=False, gpu_mode=0, resident=False, dpu_mode=0) -> set[bytes]:
    """Validate the exact bytes going into the image, including all trial-only jobs."""
    validate_dpu_mode(dpu_mode, native=gpu_mode == 4, trial=auth and not resident)
    if sum((activation, login, auth)) > 1:
        raise SystemExit("Choose one RAM diagnostic mode")
    if resident and (gpu_mode not in RESIDENT_PROFILES.values() or activation or login or auth):
        raise SystemExit("Resident graphics require a production runtime without trial jobs")
    if type(gpu_mode) is not int or gpu_mode not in range(5) or (gpu_mode and not (auth or resident)):
        raise SystemExit("M5_GPU requires a valid mode and the auth diagnostic runtime")
    require_renderer = require_renderer or resident
    entries = {}
    files = addon_files(addon, diagnostics=entries, renderer=require_renderer, gpu_mode=gpu_mode)
    validate_gpu_addon(files, gpu_mode, resident=resident, motion=motion)
    probes = []
    if gpu_mode in M5_FILES:
        _check_mount_helper(entries, trust, dpu_mode=dpu_mode)
        probes.extend(_check_m5_binaries(files, entries, gpu_mode))
    elif require_renderer:
        probes.append(_check_renderer(files, entries, activation=activation))
    helpers = []
    if activation:
        helpers.append(_check_diagnostic(entries, BOOTLOG_JOB, BOOTLOG_PROGRAM))
    if login or auth:
        helpers.append(_check_diagnostic(entries, ACCOUNT_JOB, ACCOUNT_PROGRAM, user="nobody"))
    if auth:
        helpers.append(_check_diagnostic(entries, LOGINLOG_JOB, LOGINLOG_PROGRAM))
    if gpu_mode == 4 and auth:
        _, binary = entries[METAL_TEST_PROGRAM.encode()]
        _, limit, _, _ = _probe_commands(binary)
        signed = binary[:limit]
        for name in NATIVE_PROBE_MARKERS:
            if not re.search(rb"\b" + name + rb"\b", signed):
                raise SystemExit(f"NativeMetal test helper is missing {name.decode()}")
    if gpu_mode in M5_FILES and auth:
        helpers.append(_check_diagnostic(entries, METAL_TEST_JOB, METAL_TEST_PROGRAM))
    if motion:
        helpers.append(_check_diagnostic(entries, MOTION_JOB, MOTION_PROGRAM))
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
    modules, expected = (5, graphics_hashes + len(helpers)) if metal else (4, 1)
    if len(set(probes)) != len(probes):
        raise SystemExit("M4 helpers must have distinct CDHashes")
    directory_size = 4 * (1 + modules)
    if len(trust) < directory_size or struct.unpack_from("<I", trust)[0] != modules:
        raise SystemExit("Rebuild m4-runtime or m3b-runtime with matching trust modules")
    start = struct.unpack_from("<I", trust, 4 * modules)[0]
    if (start < directory_size or start + 24 + 24 * expected != len(trust) or
            struct.unpack_from("<I16xI", trust, start) != (2, expected)):
        raise SystemExit("Q8B addon and trust module variants do not match")
    records = list(struct.iter_unpack("<20sI", trust[start + 24:]))
    if gpu_mode in M5_FILES and records != sorted(records):
        raise SystemExit("M5 graphics trust module is not ordered by CDHash")
    for probe in probes:
        if [kind for digest, kind in records if digest == probe] != [2]:
            raise SystemExit("M4 executable and trust module do not match")
    account_policy = any(policy for _, policy in helpers)
    if auth and not account_policy:
        raise SystemExit("Rebuild m4-runtime with the account policy observer for auth")
    if account_policy and trial_flags is not None:
        trial_flags["account_policy"] = True
    if gpu_mode == 4 and auth and trial_flags is not None:
        trial_flags["metal_shader_test"] = True
        trial_flags["metal_device_check"] = True
        if motion:
            trial_flags["motion_test"] = True
    return files


def validate_renderer(addon: bytes, trust: bytes, *, auth=False, trial_flags=None, gpu_mode=0, resident=False,
                      dpu_mode=0, motion=False) -> int:
    """Check the selected graphics runtime and return the expected BootLog A files count."""
    files = validate_sidecars(addon, trust, auth=auth, trial_flags=trial_flags,
                              require_renderer=True, gpu_mode=gpu_mode, resident=resident, dpu_mode=dpu_mode,
                              motion=motion)
    return len(files)


def validate_runtime(stage: Path, original_path: Path, *, gpu_mode=0, dpu_mode=0):
    trust = (stage / "kernel.macho.trustcache").read_bytes()
    validate_renderer((stage / "kernel.macho.gpuaddon").read_bytes(), trust, gpu_mode=gpu_mode,
                      resident=True, dpu_mode=dpu_mode)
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
