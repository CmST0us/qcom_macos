#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Adapted from UniXNU-sheng/scripts/build-gop-legacy-display-27.py. See ../UNIXNU-LICENSE.
"""Build the offline Q8B Ethernet archive from a prepared UniXNU tree."""
import argparse
import json
import os
import re
import tempfile
from pathlib import Path

invocation_dir = Path.cwd()
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--tree", type=Path, default=invocation_dir, help="UniXNU tree with XNU compile records")
parser.add_argument("--out", type=Path, help="archive directory (default: build/q8b-ethernet in the tree)")
args = parser.parse_args()
if not (args.tree / "scripts/kernel_target.py").is_file():
    parser.error("run from a prepared UniXNU tree or pass its path with --tree")
output = args.out.resolve() if args.out else None

# The shared recipe reads the tree and target at import time. Standalone
# builds use the same defaults as the Q8B macOS 27.3 profile.
os.chdir(args.tree)
os.environ.setdefault("UNIXNU_XNU_ARCH", "arm64e")
os.environ.setdefault("UNIXNU_IOS_VERSION", "27.0")
from q8b_kernel_abi import (
    ROOT, DEVICE_SCRIPTS, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run, sdk,
)
from kernel_target import ARCH, check_object

BUILD = "26C5035r"
require(ARCH == "arm64e" and os.environ.get("UNIXNU_IPSW_BUILD", BUILD) == BUILD
        and os.environ.get("UNIXNU_XNU_TARGET", "macosx") == "macosx",
        "Q8B Ethernet requires macOS 26C5035r arm64e")
OUT = output or ROOT / "build/q8b-ethernet"
THIRD_PARTY = DEVICE_SCRIPTS.parents[1] / "third_party"
ABI = THIRD_PARTY / "UniXNU-sheng/scripts" / f"net-ether-{BUILD}.json"
REFERENCE = THIRD_PARTY / "UniXNU/kits/XnuPrelink/fixtures" / f"fileset-{BUILD}-symbols.json"
FAMILY = ("19IONetworkController", "20IOEthernetController", "15IONetworkMedium",
          "18IONetworkInterface", "19IOEthernetInterface", "13IOOutputQueue")


def network_headers(work):
    macsdk = Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    headers = macsdk / "System/Library/Frameworks/Kernel.framework/Headers"
    include = work / "include"
    network = include / "IOKit/network"
    network.parent.mkdir(parents=True)
    cached = ROOT / ".cache/IONetworkingFamily-188"
    if (cached / "IONetworkController.h").is_file():
        network.symlink_to(os.path.relpath(cached, network.parent))
    else:
        # The public SDK reserves four slots used by IONetworkingFamily-188.
        # Supply their declarations in a build-local header and verify all
        # slots against the collection below. No source checkout is needed.
        network.mkdir()
        header = (headers / "IOKit/network/IONetworkController.h").read_text()
        declarations = (
            "IOReturn outputStart(IONetworkInterface *, IOOptionBits)",
            "IOReturn setInputPacketPollingEnable(IONetworkInterface *, bool)",
            "void pollInputPackets(IONetworkInterface *, UInt32, IOMbufQueue *, void *)",
            "IOReturn networkInterfaceNotification(IONetworkInterface *, UInt32, void *)",
        )
        for slot, declaration in enumerate(declarations, 2):
            pattern = rf"OSMetaClassDeclareReservedUnused\(\s*IONetworkController,\s*{slot}\s*\)"
            header, count = re.subn(pattern, f"virtual {declaration}", header)
            require(count == 1, f"Unexpected SDK IONetworkController slot {slot}")
        (network / "IONetworkController.h").write_text(header)
    return ("-I", str(include), "-idirafter", str(headers), "-D__PRIVATE_SPI__")


def controller_bindings(raw, abi):
    symbols = object_symbols(raw)
    slots = [(int(target, 16), int(diversity, 16)) for target, diversity in abi["slots"]]
    pure = int(abi["pure_target"], 16)
    slide = int(abi["collection_slide"], 16)
    bindings = {name: int(value, 16) for name, value in abi["bindings"].items()}
    used = {name for name, _, kind in symbols if kind == 1 and any(cls in name for cls in FAMILY)}
    entries = object_vtable(raw, symbols, "__ZTV11Q8BEthernet", len(slots) + 1)
    require(all(entries[:-1]) and not entries[-1], f"Expected {len(slots)} IOEthernetController slots")
    for index, (name, word) in enumerate(entries[:-1]):
        target, diversity = slots[index]
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == diversity,
                f"Q8BEthernet slot {index} ({name}): expected diversity {diversity:#x}")
        if name.startswith(("__ZN11Q8BEthernet", "__ZNK11Q8BEthernet")):
            continue
        require(target != pure, f"Unimplemented abstract slot {index} ({name})")
        if any(cls in name for cls in FAMILY):
            require(bindings.setdefault(name, target) == target, f"Slot {index} ({name}) target mismatch")
            used.add(name)
        else:
            require(index < abi["base_slots"], f"Unexpected non-family slot {index} ({name})")
    missing = used - bindings.keys()
    require(not missing, f"Unbound IONetworkingFamily imports: {sorted(missing)}")
    return {name: bindings[name] + slide for name in used}


def build(work):
    abi = json.loads(ABI.read_text())
    require(abi["kernelcache_sha256"] == json.loads(REFERENCE.read_text())["inputs"]["kernelcache_sha256"],
            "Ethernet ABI and XnuPrelink collection mismatch")
    obj = work / "Q8BEthernet.o"
    compile_cpp(KITS / "Q8BEthernet.cpp", obj, (
        "-isysroot", sdk, *network_headers(work), "-g0", f'-DQ8B_ETHERNET_CONTROLLER_SIZE={abi["instance_size"]}',
    ))
    raw = obj.read_bytes()
    bindings = controller_bindings(raw, abi)
    objects = relocated_bindings(work, "eth", bindings)
    cpu_subtype = slice(8, 12)
    late = work / "Q8BEthernet.late.o"
    run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_Q8BEthernet.cpp", obj, late])
    for member in [late, *objects]:
        data = member.read_bytes()
        check_object(data, member.name)
        require(data[cpu_subtype] == raw[cpu_subtype], f"{member.name}: kernel ABI mismatch")
    archive = work / "libQ8bEthernet.a"
    run(["xcrun", "ar", "rcs", archive, late, *objects])
    archive.replace(OUT / archive.name)
    print(f"PASS: built {os.path.relpath(OUT / archive.name, invocation_dir)} "
          f"({len(bindings)} bindings, {len(abi['slots'])} slots verified)")


OUT.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=OUT) as staging:
    build(Path(staging))
