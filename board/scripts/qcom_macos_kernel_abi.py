"""Compile board services with the XNU build recipe and verify Mach-O vtables."""
import json
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE_SCRIPTS = Path(__file__).resolve().parent
DEVICE = DEVICE_SCRIPTS.parent
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

KITS = DEVICE / "package"

recipe_path = ROOT / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json"
r = json.loads(recipe_path.read_text().strip().rstrip(","))
sdk = subprocess.check_output(["xcrun", "--sdk", "iphoneos", "--show-sdk-path"], text=True).strip()
llvm = Path(subprocess.check_output(["brew", "--prefix", "llvm"], text=True).strip()) / "bin"


def run(cmd, **kw):
    return subprocess.check_output([str(x) for x in cmd], timeout=300, **kw)


def require(cond, msg):
    if not cond:
        raise SystemExit(msg)


def compile_kernel(src, dst, extra=()):
    recipe = r
    if src.suffix == ".c":
        c_recipe = recipe_path.parents[2] / "bsd/DEVELOPMENT/bsd_init.o.json"
        recipe = json.loads(c_recipe.read_text().strip().rstrip(","))
    cmd, args, i = [], recipe["arguments"], 0
    while i < len(args):
        value = args[i]
        if value == recipe["file"]:
            cmd.append(str(src))
        elif value == "-o":
            cmd += ["-o", str(dst)]
            i += 1
        elif value in ("-MF", "-MT", "-MJ"):
            i += 1
        elif value == "-Xclang" and args[i + 1].startswith("-W"):
            i += 1
        elif not value.startswith("-W"):
            cmd.append(value)
        i += 1
    # Apple's Python launcher can export the host macOS SDKROOT. The XNU
    # compile records target iOS and may contain only individual -I paths.
    cmd += [
        "-isysroot", sdk,
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
        *extra,
    ]
    run(cmd, cwd=recipe["directory"])


compile_cpp = compile_kernel


def macho(data):
    magic, cpu, _, _, count = struct.unpack_from("<5I", data)
    require(magic == 0xfeedfacf and cpu == 0x100000c, "arm64 Mach-O object expected")
    commands, segments, offset = [], [], 32
    for _ in range(count):
        command, size = struct.unpack_from("<2I", data, offset)
        commands.append((command, offset, size))
        if command == 0x19:
            nsects = struct.unpack_from("<I", data, offset + 64)[0]
            sections = []
            for i in range(nsects):
                at = offset + 72 + 80 * i
                va, length, fileoff = struct.unpack_from("<QQI", data, at + 32)
                sections.append({
                    "name": data[at:at + 16].rstrip(b"\0").decode(),
                    "va": va, "size": length, "fileoff": fileoff, "command_offset": at,
                })
            segments.append({"sections": sections})
        offset += size
    return {"commands": commands, "segments": segments}


def object_symbols(data):
    commands = macho(data)["commands"]
    st = next(p for c, p, _ in commands if c == 2)
    sy, count, strings, _ = struct.unpack_from("<4I", data, st + 8)
    found = []
    for i in range(count):
        ix, kind, _, _, va = struct.unpack_from("<IBBHQ", data, sy + i * 16)
        found.append((data[strings + ix:data.index(b"\0", strings + ix)].decode(), va, kind))
    return found


def object_vtable(data, found, name, count):
    va = next(v for n, v, _ in found if n == name)
    entries = {}
    for segment in macho(data)["segments"]:
        for sec in segment["sections"]:
            if sec["va"] <= va < sec["va"] + sec["size"]:
                ro, rc = struct.unpack_from("<2I", data, sec["command_offset"] + 56)
                for i in range(rc):
                    offset, bits = struct.unpack_from("<2I", data, ro + i * 8)
                    if bits >> 27 & 1 and bits >> 25 & 3 == 3 and bits >> 28 == 11:
                        entries[sec["va"] + offset] = (
                            found[bits & 0xffffff][0],
                            struct.unpack_from("<Q", data, sec["fileoff"] + offset)[0],
                        )
    return [entries.get(va + 16 + i * 8) for i in range(count)]


def relocated_bindings(output, stem, bindings):
    """Leave kernel-collection data absolute and branch via arm64e landing pads for methods."""
    text = ".text\n.p2align 2\n"
    addresses = ""
    for name, va in sorted(bindings.items()):
        if name.endswith("10gMetaClassE") or name.startswith("__ZTV"):
            addresses += f".globl {name}\n.set {name}, {va:#x}\n"
        else:
            addresses += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
            text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
    objects = []
    for suffix, code in (("bindings", text), ("addresses", addresses)):
        asm = output / f"{stem}-{suffix}.S"
        asm.write_text(code)
        obj = asm.with_suffix(".o")
        run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c", asm, "-o", obj])
        objects.append(obj)
    return objects
