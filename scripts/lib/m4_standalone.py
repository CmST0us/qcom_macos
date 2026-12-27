"""Checks shared by staging and packaging the resident Q8B graphics system."""
import hashlib
import io
import plistlib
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
DIAGNOSTIC_FILES = BOOTLOG_FILES | ACCOUNT_FILES | LOGINLOG_FILES

RENDER_JOB = "org.unixnu.q8b.renderd"
RENDER_PLIST = f"Library/LaunchDaemons/{RENDER_JOB}.plist".encode()
METAL_CONTENTS = b"GPUBundles/XnuCpuMetal.bundle/Contents/"
RENDER_PROGRAM = METAL_CONTENTS + b"Helpers/q8b-renderd"
RENDER_BACKEND = METAL_CONTENTS + b"Frameworks/libxnu_renderer.dylib"
# The pinned bundle, its launchd job and the mount helper are installed together.
RENDER_FILES = {
    b"bootshim/apfs_boot_util": 0o755,
    RENDER_PLIST: 0o644,
    RENDER_PROGRAM: 0o755,
    RENDER_BACKEND: 0o755,
    METAL_CONTENTS + b"MacOS/XnuCpuMetal": 0o755,
    METAL_CONTENTS + b"Frameworks/libvulkan.1.dylib": 0o755,
    METAL_CONTENTS + b"Frameworks/libvulkan_lvp.dylib": 0o755,
    METAL_CONTENTS + b"Frameworks/libxnu_m2v.dylib": 0o755,
    METAL_CONTENTS + b"Info.plist": 0o644,
    METAL_CONTENTS + b"Resources/lvp_icd.aarch64.json": 0o644,
    METAL_CONTENTS + b"Resources/vulkan/icd.d/lvp_icd.aarch64.json": 0o644,
    METAL_CONTENTS + b"_CodeSignature/CodeResources": 0o644,
}

GRAPHICS_ARGS = (
    "offline-mobile-graphics-load=1 offline-legacy-register=1 offline-legacy-phase=4 "
    "offline-legacy-gop=1 offline-legacy-cpu-present=1 offline-legacy-pm=1 "
    "offline-legacy-validate=1 offline-legacy-transfer=1 vsync=60 "
    "dpu-scanout=0 gop-hw-vblank=0 fb-gpu=0 fb-half=2 backlight-control=0 "
    "ethernet=1 log-display=1 gpu-addon=1 q8b-metal=1 log-gpu=1 ci-mps=0 "
    "q8b-hid=1 aks-keybag=1 data-fua=1 launchdsuffix=release"
)


def validate_boot_args(args: str, *, usb_host=None):
    # Q8BStart reads at most 990 ASCII bytes from BOOT_ARGS.TXT.
    if not args.isascii() or not args.isprintable() or len(args) > 990:
        raise SystemExit("M4 boot arguments would be truncated or changed by Q8BStart")
    words = args.split()
    keys = {word.partition("=")[0] for word in words}
    forbidden = {"autoreset", "q8b-shot", "build-tag", "data-reset", "passcode-reset", "armcpu-spi-ipi",
                 "exc-name", "q8b-ram", "q8b-rtc", "q8b-login-trace", "lab"}
    if len(keys) != len(words) or keys & forbidden:
        raise SystemExit("Duplicate, trial or unsafe M4 boot arguments")
    if "q8b-usb" in keys and "q8b-usb=1" not in words:
        raise SystemExit("Invalid M4 USB host selector")
    if usb_host is not None and ("q8b-usb=1" in words) != usb_host:
        raise SystemExit("Restage the M4 image with the requested USB host setting")
    required = (
        "vc-text=0 window-auto=0 native-source-storage=1 native-ufs-root=1 native-ufs-coherent=0 "
        "smp=1 armcpu-self-ipi=1 armcpu-edge=1 aks=1 aks-sls=3 data-init-empty=1 "
        "aks-data-identity=2 data-persist=2 log-reserve=1024 apfs-boot-shim=1 "
    ) + GRAPHICS_ARGS
    missing = set(required.split()).difference(words)
    if missing:
        raise SystemExit(f"Missing M4 boot arguments: {sorted(missing)}")


def validate_kernel(kernel: bytes, *, usb_host=False):
    if usb_host and (b"Q8BUsbXhci" not in kernel or b"[q8b-usb]" not in kernel):
        raise SystemExit("Rebuild m3b-kernel with Q8B USB host support")
    for marker in (b"[q8b-gop]", b"NativeLegacyDisplay", b"Q8BSoftwareMetal", b"Q8BEthernet",
                   b"q8b-hid", b"aks-keybag"):
        if marker not in kernel:
            raise SystemExit(f"Rebuild m3b-kernel with M4 support (missing {marker.decode()})")


def validate_auth_kernel(kernel: bytes):
    if b"[Q8B] loginlog status=" not in kernel:
        raise SystemExit("Rebuild m3b-kernel with loginlog diagnostics")


def addon_files(addon, *, diagnostics=None, renderer=False) -> set[bytes]:
    # Only inflate selected helpers and jobs, leaving large graphics libraries packed.
    size = addon.stat().st_size if isinstance(addon, Path) else len(addon)
    if not 24 <= size <= 64 * 1024**2:
        raise SystemExit("M4 addon exceeds DarwinBoot bounds or lacks its header")
    names = set()
    selected = DIAGNOSTIC_FILES | {RENDER_PROGRAM, RENDER_PLIST} if renderer else DIAGNOSTIC_FILES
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
            component = renderer and path in RENDER_FILES
            if component and mode != RENDER_FILES[path]:
                raise SystemExit(f"Invalid M4 file permissions: {path.decode()}")
            if (component or path in DIAGNOSTIC_FILES) and not 0 < length_raw <= 64 * 1024**2:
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


def _probe_commands(binary, *, renderer=False):
    if len(binary) < 32 or struct.unpack_from("<II", binary) != (0xFEEDFACF, 0x100000C):
        raise SystemExit("Expected a thin arm64 helper")
    subtype, filetype = struct.unpack_from("<II", binary, 8)
    if (subtype & 0xFFFFFF) != 2 or filetype != 2:
        raise SystemExit("Expected an arm64e executable")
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


def _probe_cdhash(binary, label, signature, offset):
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
    identifier = label.encode() + b"\0"
    if not 44 <= ident <= hashes - 32 * special - len(identifier) or not directory.startswith(identifier, ident):
        raise SystemExit("Unexpected helper signing identifier")
    if label == RENDER_JOB:
        _check_renderer_entitlements(signature[:length], index, directory, hashes, special)
    # The builder signs 16 KiB pages up to the embedded signature blob.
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
    try:
        mode, binary = entries.pop(program.encode())
        job_mode, plist = entries.pop(f"Library/LaunchDaemons/{label}.plist".encode())
    except KeyError as exc:
        raise SystemExit("Missing RAM diagnostic helper or job") from exc
    if (mode, job_mode) != (0o755, 0o644):
        raise SystemExit("Unexpected diagnostic helper or job permissions")
    expected = dict(Label=label, ProgramArguments=["/" + program], RunAtLoad=True,
                    ProcessType="Background", LaunchOnlyOnce=True)
    if user:
        expected["UserName"] = user
    job = _load_plist(plist, "diagnostic launchd")
    if job != expected or job["RunAtLoad"] is not True or job["LaunchOnlyOnce"] is not True:
        raise SystemExit("Unexpected diagnostic launchd job")
    end, limit, signature, symtab = _probe_commands(binary)
    digest = _probe_cdhash(binary, label, signature, limit)
    policy = label == ACCOUNT_JOB and _imports_account_policy(binary, symtab, end, limit)
    return digest, policy


def _check_renderer(files, entries, *, activation):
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
    return _probe_cdhash(binary, RENDER_JOB, signature, limit)


def validate_sidecars(addon: bytes, trust: bytes, *, activation=False, login=False, auth=False,
                      trial_flags=None, require_renderer=False) -> set[bytes]:
    """Validate the exact bytes going into the image, including all trial-only jobs."""
    if sum((activation, login, auth)) > 1:
        raise SystemExit("Choose one RAM diagnostic mode")
    entries = {}
    files = addon_files(addon, diagnostics=entries, renderer=require_renderer)
    probes = []
    if require_renderer:
        probes.append(_check_renderer(files, entries, activation=activation))
    helpers = []
    if activation:
        helpers.append(_check_diagnostic(entries, BOOTLOG_JOB, BOOTLOG_PROGRAM))
    if login or auth:
        helpers.append(_check_diagnostic(entries, ACCOUNT_JOB, ACCOUNT_PROGRAM, user="nobody"))
    if auth:
        helpers.append(_check_diagnostic(entries, LOGINLOG_JOB, LOGINLOG_PROGRAM))
    if entries:
        raise SystemExit("RAM diagnostic helper and job do not match the selected trial")
    probes.extend(digest for digest, _ in helpers)
    # Every Q8B runtime has three Apple modules and the APFS helper.
    # Metal adds six graphics hashes including renderd and one per trial helper.
    metal = RENDER_PROGRAM in files
    if probes and not metal:
        raise SystemExit("RAM diagnostics require the Metal runtime")
    modules, expected = (5, 6 + len(helpers)) if metal else (4, 1)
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
    for probe in probes:
        if [kind for digest, kind in records if digest == probe] != [2]:
            raise SystemExit("M4 executable and trust module do not match")
    account_policy = any(policy for _, policy in helpers)
    if auth and not account_policy:
        raise SystemExit("Rebuild m4-runtime with the account policy observer for auth")
    if account_policy and trial_flags is not None:
        trial_flags["account_policy"] = True
    return files


def validate_renderer(addon: bytes, trust: bytes, *, auth=False, trial_flags=None) -> int:
    """Check resident or signin sidecars and return the expected BootLog A files count."""
    files = validate_sidecars(addon, trust, auth=auth, trial_flags=trial_flags, require_renderer=True)
    return len(files)


def validate_runtime(stage: Path, original_path: Path):
    trust = (stage / "kernel.macho.trustcache").read_bytes()
    validate_renderer((stage / "kernel.macho.gpuaddon").read_bytes(), trust)

    # trust-append-module shifts the three IPSW offsets by two 32-bit entries
    # for the APFS helper and Metal modules. The IPSW bytes must match exactly.
    original = original_path.read_bytes()
    if len(original) < 16 or len(trust) < 24:
        raise SystemExit("Missing M4 trust modules")
    count, *offsets = struct.unpack_from("<4I", original)
    total, *starts = struct.unpack_from("<6I", trust)
    if (count != 3 or total != 5 or offsets[0] != 16
            or starts[:3] != [offset + 8 for offset in offsets]
            or not starts[3] < starts[4] < len(trust)
            or trust[24:starts[3]] != original[16:]):
        raise SystemExit("M4 runtime must retain the three original IPSW trust modules")
