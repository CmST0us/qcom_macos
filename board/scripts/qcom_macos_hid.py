"""Compile the virtual Q8B console with the pinned macOS IOHIDFamily headers."""
import json
import os
from pathlib import Path
import tempfile
import tomllib

from qcom_macos_kernel_abi import (
    ROOT, DEVICE, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)


def build_input(output, build, kernel_hash, slide):
    abi_path = DEVICE.parent / "third_party/UniXNU-sheng/scripts" / f"hid-device-{build}.json"
    abi = json.loads(abi_path.read_text())
    require(abi["kernelcache_sha256"] == kernel_hash and int(abi["collection_slide"], 16) == slide
            and int(abi["instance_size"], 16) == 0xd0, "Unexpected Q8B IOHIDDevice ABI")
    profile = DEVICE.parent / f"third_party/UniXNU/profiles/os/macos-27.3-{build}/profile.toml"
    pin = next(item for item in tomllib.loads(profile.read_text())["source"] if item["name"] == "IOHIDFamily")
    hid = ROOT / "refer/IOHIDFamily"
    require(run(["git", "-C", hid, "rev-parse", "HEAD"], text=True).strip() == pin["commit"] and
            not run(["git", "-C", hid, "status", "--porcelain", "--untracked-files=all"]),
            "Expected a clean IOHIDFamily at the selected macOS source revision")
    sdk = Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    source = KITS / "QcomMacosInput.cpp"
    obj = output / "QcomMacosInput.o"
    with tempfile.TemporaryDirectory(dir=output) as work:
        include = Path(work)
        (include / "IOKit").mkdir()
        for name, path in [("hid", hid / "IOHIDFamily"), ("hidsystem", hid / "IOHIDSystem/IOKit/hidsystem")]:
            (include / "IOKit" / name).symlink_to(os.path.relpath(path, include / "IOKit"))
        (include / "TargetConditionals.h").symlink_to(os.path.relpath(sdk / "usr/include/TargetConditionals.h", include))
        compile_cpp(source, obj, ("-I", str(include), "-idirafter",
                                  str(sdk / "System/Library/Frameworks/Kernel.framework/Headers")))
    raw = obj.read_bytes()
    symbols = object_symbols(raw)
    slots = [(int(target, 16), int(diversity, 16)) for target, diversity in abi["slots"]]
    bindings = {name: int(addr, 16) for name, addr in abi["bindings"].items()}
    entries = object_vtable(raw, symbols, "__ZTV14QcomMacosInput", len(slots) + 1)
    require(all(entries[:-1]) and not entries[-1], "Unexpected QcomMacosInput virtual table length")
    for index, (name, word) in enumerate(entries[:-1]):
        target, diversity = slots[index]
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == diversity,
                f"QcomMacosInput slot {index} ({name}) ABI mismatch")
        if name.startswith(("__ZN14QcomMacosInput", "__ZNK14QcomMacosInput")):
            continue
        require(target != int(abi["pure_target"], 16), f"Abstract IOHIDDevice slot {index}")
        if "11IOHIDDevice" in name:
            require(bindings.setdefault(name, target) == target, f"IOHIDDevice slot {index} mismatch")
        else:
            require(index < abi["base_slots"], f"Unknown HID method {name}")
    used = {name for name, _, kind in symbols if kind == 1 and "11IOHIDDevice" in name}
    require(used and used <= bindings.keys(), f"Unbound IOHIDDevice imports {sorted(used - bindings.keys())}")
    late = output / "QcomMacosInput.late.o"
    run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_QcomMacosInput.cpp", obj, late])
    print(f"PASS: Q8B console HID ({len(slots)} slots, {len(used)} bindings)")
    return [late, *relocated_bindings(output, "hid", {n: bindings[n] + slide for n in used})], abi_path
