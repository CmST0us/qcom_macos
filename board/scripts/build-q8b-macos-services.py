#!/usr/bin/env python3
"""Compile AppleKeyStoreState + SoftwareAES + FairPlayIdentity for Q8B macOS 27.3 (26C5035r)."""
import json
import os
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path.cwd()
DEVICE_SCRIPTS = Path(__file__).resolve().parent
DEVICE = DEVICE_SCRIPTS.parent
sys.path.insert(0, str(ROOT / "scripts"))
from kernel_target import TRIPLE

OUT = ROOT / "build/q8b-macos-services"
OUT.mkdir(parents=True, exist_ok=True)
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


def compile_cpp(src, dst, extra=()):
    cmd, args, i = [], r["arguments"], 0
    while i < len(args):
        value = args[i]
        if value == r["file"]:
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
    cmd += [
        "-Os", "-Wall", "-Wextra", "-Werror",
        "-Wno-unused-parameter", "-Wno-unnecessary-virtual-specifier",
        "-Wno-c99-designator", "-Wno-reorder-init-list",
        "-Wno-deprecated-enum-enum-conversion",
        "-I", str(ROOT / ".cache/xnu-work/osfmk"),
        *extra,
    ]
    run(cmd, cwd=r["directory"])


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


# 1. AppleKeyStoreState + KeyStoreProbe
aks_probe_obj = OUT / "KeyStoreProbe.o"
compile_cpp(KITS / "KeyStoreProbe.cpp", aks_probe_obj, ("-I", str(ROOT / "drivers/AppleKeyStoreState"), "-I", str(KITS)))
keyevents_dir = ROOT / "build/apple-key-store-state"
keyevents_obj = keyevents_dir / "NativeKeyStoreEvents.o"
if not keyevents_obj.is_file():
    print(run(["python3", ROOT / "scripts/build-arm-driver.py", "NativeKeyStoreEvents"], text=True), end="")
keyevents_late = OUT / "NativeKeyStoreEvents.late.o"
run([
    llvm / "llvm-objcopy",
    "--remove-section=__DATA,__mod_init_func",
    "--globalize-symbol=__GLOBAL__sub_I_NativeKeyStoreEvents.cpp",
    keyevents_obj, keyevents_late,
])

# 2. SoftwareAES + exact 26C5035r vtable binding + SoftwareAesProbe + FairPlayIdentity
aes_abi_path = DEVICE_SCRIPTS / "software-aes-26C5035r.json"
aes_abi = json.loads(aes_abi_path.read_text())
slide = int(aes_abi["collection_slide"], 16)
base_slots = int(aes_abi["base_slots"])
require(int(aes_abi["instance_size"], 16) == 0x120, "IOAESAccelerator instance size mismatch")

aes_obj = OUT / "NativeAES.o"
compile_cpp(ROOT / "drivers/SoftwareAES/NativeAES.cpp", aes_obj, ("-DNATIVE_AES_DARWIN26=1",))
aes_raw = aes_obj.read_bytes()
aes_found = object_symbols(aes_raw)
aes_slots = [(int(t, 16), int(d, 16)) for t, d in aes_abi["slots"]]
aes_pure = int(aes_abi["pure_target"], 16)
aes_bindings = {n: int(v, 16) + slide for n, v in aes_abi["bindings"].items()}
aes_vt = "__ZTV9NativeAES"
aes_family = ("19IOCryptoAccelerator", "16IOAESAccelerator")
aes_entries = object_vtable(aes_raw, aes_found, aes_vt, len(aes_slots) + 1)
require(all(aes_entries[:len(aes_slots)]) and not aes_entries[len(aes_slots)],
        f"{aes_vt}: expected exactly {len(aes_slots)} IOAESAccelerator entries")
aes_own = ("__ZN9NativeAES", "__ZNK9NativeAES")
for i, (name, word) in enumerate(aes_entries[:len(aes_slots)]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == aes_slots[i][1],
            f"{aes_vt} slot {i} ({name}) diversity mismatch {aes_slots[i][1]:#x}")
    if name.startswith(aes_own):
        continue
    if any(c in name for c in aes_family):
        require(aes_slots[i][0] != aes_pure, f"{aes_vt} slot {i}: abstract slot unimplemented")
        require(aes_bindings.setdefault(name, aes_slots[i][0] + slide) == aes_slots[i][0] + slide,
                f"{aes_vt} slot {i} ({name}) target mismatch")
    else:
        require(i < base_slots, f"{aes_vt} slot {i} ({name}) outside IOService base slots")

aes_used = {n for n, _, k in aes_found if k == 1 and any(c in n for c in aes_family)}
require(not (aes_used - set(aes_bindings)), f"Unbound AES imports: {sorted(aes_used - set(aes_bindings))}")
aes_used |= {e[0] for e in aes_entries[:len(aes_slots)] if not e[0].startswith(aes_own) and any(c in e[0] for c in aes_family)}

aes_text, aes_addresses = ".text\n.p2align 2\n", ""
for name in sorted(aes_used):
    va = aes_bindings[name]
    if name.endswith("10gMetaClassE") or name.startswith("__ZTV"):
        aes_addresses += f".globl {name}\n.set {name}, {va:#x}\n"
    else:
        aes_addresses += f".globl {name}.original\n.set {name}.original, {va:#x}\n"
        aes_text += f".globl {name}\n{name}:\n bti c\n b {name}.original\n"
(OUT / "aes-bindings.S").write_text(aes_text)
(OUT / "aes-addresses.S").write_text(aes_addresses)
for stem in ("aes-bindings", "aes-addresses"):
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-c", OUT / (stem + ".S"), "-o", OUT / (stem + ".o")])

aes_late = OUT / "NativeAES.late.o"
run([
    llvm / "llvm-objcopy",
    "--remove-section=__DATA,__mod_init_func",
    "--globalize-symbol=__GLOBAL__sub_I_NativeAES.cpp",
    aes_obj, aes_late,
])

aes_probe_obj = OUT / "SoftwareAesProbe.o"
fp_id_obj = OUT / "FairPlayIdentity.o"
compile_cpp(KITS / "SoftwareAesProbe.cpp", aes_probe_obj, ("-I", str(KITS)))
compile_cpp(KITS / "FairPlayIdentity.cpp", fp_id_obj, ("-I", str(KITS)))

lib = OUT / "libQ8bMacServices.a"
lib.unlink(missing_ok=True)
objs = [
    keyevents_late, aks_probe_obj,
    aes_late, OUT / "aes-bindings.o", OUT / "aes-addresses.o",
    aes_probe_obj, fp_id_obj,
]
run(["xcrun", "ar", "rcs", lib, *objs])
print(f"PASS: built {lib} (AES: {len(aes_used)} bindings, {len(aes_slots)} vtable slots verified)")
