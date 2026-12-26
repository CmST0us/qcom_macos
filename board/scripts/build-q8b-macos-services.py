#!/usr/bin/env python3
"""Compile AppleKeyStoreState + SoftwareAES + FairPlayIdentity for Q8B macOS 27.3 (26C5035r)."""
import json

from q8b_kernel_abi import (
    ROOT, DEVICE_SCRIPTS, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)

OUT = ROOT / "build/q8b-macos-services"
OUT.mkdir(parents=True, exist_ok=True)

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

bindings = relocated_bindings(OUT, "aes", {key: aes_bindings[key] for key in aes_used})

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
    aes_late, *bindings,
    aes_probe_obj, fp_id_obj,
]
run(["xcrun", "ar", "rcs", lib, *objs])
print(f"PASS: built {lib} (AES: {len(aes_used)} bindings, {len(aes_slots)} vtable slots verified)")
