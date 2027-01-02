#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# Adapted from UniXNU-sheng/scripts/build-gop-legacy-display-27.py. See ../UNIXNU-LICENSE.
"""Build the Q8B Ethernet archive from a prepared UniXNU tree."""
import argparse
import json
import os
import re
import tempfile
from pathlib import Path

invocation_dir = Path.cwd()
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--tree", type=Path, default=invocation_dir, help="UniXNU tree with XNU compile records")
parser.add_argument("--out", type=Path, help="archive directory (default: build/qcom-macos-ethernet in the tree)")
args = parser.parse_args()
if not (args.tree / "scripts/kernel_target.py").is_file():
    parser.error("run from a prepared UniXNU tree or pass its path with --tree")
output = args.out.resolve() if args.out else None

# The shared recipe reads the tree and target at import time. Standalone
# builds use the same defaults as the QcomMacos 27.3 profile.
os.chdir(args.tree)
os.environ.setdefault("UNIXNU_XNU_ARCH", "arm64e")
os.environ.setdefault("UNIXNU_IOS_VERSION", "27.0")
from qcom_macos_kernel_abi import (
    ROOT, DEVICE_SCRIPTS, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)
from kernel_target import ARCH, check_object

BUILD = "26C5035r"
require(ARCH == "arm64e" and os.environ.get("UNIXNU_IPSW_BUILD", BUILD) == BUILD
        and os.environ.get("UNIXNU_XNU_TARGET", "macosx") == "macosx",
        "Q8B Ethernet requires macOS 26C5035r arm64e")
OUT = output or ROOT / "build/qcom-macos-ethernet"
THIRD_PARTY = DEVICE_SCRIPTS.parents[1] / "third_party"
ABI = THIRD_PARTY / "UniXNU-sheng/scripts" / f"net-ether-{BUILD}.json"
REFERENCE = THIRD_PARTY / "UniXNU/kits/XnuPrelink/fixtures" / f"fileset-{BUILD}-symbols.json"
FAMILY = ("19IONetworkController", "20IOEthernetController", "15IONetworkMedium",
          "18IONetworkInterface", "19IOEthernetInterface", "13IOOutputQueue")


def sdk_slots(headers, cls, first, methods):
    """Expose IONetworkingFamily-188 methods in the SDK's reserved slots."""
    header = (headers / "IOKit/network" / f"{cls}.h").read_text()
    for slot, declaration in enumerate(methods, first):
        pattern = rf"OSMetaClassDeclareReservedUnused\(\s*{cls},\s*{slot}\s*\)"
        header, count = re.subn(pattern, declaration, header)
        require(count == 1, f"Unexpected SDK {cls} slot {slot}")
    return header


def network_headers(work):
    macsdk = Path(run(["xcrun", "--sdk", "macosx", "--show-sdk-path"], text=True).strip())
    headers = macsdk / "System/Library/Frameworks/Kernel.framework/Headers"
    include = work / "include"
    network = include / "IOKit/network"
    network.parent.mkdir(parents=True)
    cached = ROOT / ".cache/IONetworkingFamily-188"
    if (cached / "IONetworkController.h").is_file() and (cached / "IONetworkInterface.h").is_file():
        network.symlink_to(os.path.relpath(cached, network.parent))
    else:
        # Only the staging headers change. Both vtables are checked below.
        network.mkdir()
        controller = sdk_slots(headers, "IONetworkController", 2, (
            "virtual IOReturn outputStart(IONetworkInterface *, IOOptionBits)",
            "virtual IOReturn setInputPacketPollingEnable(IONetworkInterface *, bool)",
            "virtual void pollInputPackets(IONetworkInterface *, UInt32, IOMbufQueue *, void *)",
            "virtual IOReturn networkInterfaceNotification(IONetworkInterface *, UInt32, void *)",
        ))
        (network / "IONetworkController.h").write_text(controller)
        interface = sdk_slots(headers, "IONetworkInterface", 5, (
            "bool setInterfaceSubType(uint32_t);\n"
            "    virtual IOReturn configureOutputPullModel(uint32_t, IOOptionBits, uint32_t, uint32_t, uint32_t)",
            "virtual IOReturn configureInputPacketPolling(uint32_t, IOOptionBits)",
            "virtual void reportDataTransferRates(uint64_t, uint64_t, uint64_t, uint64_t)",
            "virtual IOReturn dequeueOutputPackets(uint32_t, mbuf_t *, mbuf_t *, uint32_t *, uint64_t *)",
            "virtual IOReturn dequeueOutputPacketsWithServiceClass(uint32_t, IOMbufServiceClass, "
            "mbuf_t *, mbuf_t *, uint32_t *, uint64_t *)",
            "virtual IOReturn enqueueInputPacket(mbuf_t, IOMbufQueue *, IOOptionBits)",
        ))
        (network / "IONetworkInterface.h").write_text("enum IOMbufServiceClass : unsigned;\n" + interface)
    return ("-I", str(include), "-idirafter", str(headers), "-D__PRIVATE_SPI__")


def network_bindings(raw, abi, *, wired=False):
    symbols = object_symbols(raw)
    pure = int(abi["pure_target"], 16)
    slide = int(abi["collection_slide"], 16)
    bindings = {name: int(value, 16) for name, value in abi["bindings"].items()}
    used = {name for name, _, kind in symbols if kind == 1 and any(cls in name for cls in FAMILY)}

    def verify_vtable(cls, base, prefix):
        derived = f"{len(cls)}{cls}"
        parent = f"{len(base)}{base}"
        network_base = base.replace("IOEthernet", "IONetwork")
        ancestor = f"{len(network_base)}{network_base}"
        slots = abi[prefix + "slots"]
        # The address point follows the two header words in a 64-bit vtable.
        require(bindings.get("__ZTV" + parent) == int(abi[prefix + "vtable"], 16) - 16,
                f"{base} vtable export mismatch")
        entries = object_vtable(raw, symbols, "__ZTV" + derived, len(slots) + 1)
        require(all(entries[:-1]) and not entries[-1], f"Expected {len(slots)} {base} slots")
        for index, (name, word) in enumerate(entries[:-1]):
            target, diversity = (int(value, 16) for value in slots[index])
            label = f"{cls} slot {index} ({name})"
            require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == diversity,
                    f"{label}: expected diversity {diversity:#x}")
            if name.startswith(("__ZN" + derived, "__ZNK" + derived)):
                # A qualified base call can dispatch through the original
                # vtable, with no separate method import in the object.
                original = name.replace(derived, parent, 1)
                if original not in bindings:
                    original = name.replace(derived, ancestor, 1)
                require(bindings.get(original, pure) == target, f"{label}: base call mismatch")
                continue
            require(target != pure, f"{label}: unimplemented abstract method")
            if any(family in name for family in FAMILY):
                require(bindings.get(name) == target, f"{label}: export target mismatch")
                used.add(name)
            else:
                require(index < abi["base_slots"], f"{label}: unexpected non-family method")

    if wired:
        verify_vtable("RadxaQ8BLanController", "IOEthernetController", "")
    else:
        verify_vtable("QcomMacosEthernet", "IOEthernetController", "")
        verify_vtable("QcomMacosWifiInterface", "IOEthernetInterface", "interface_")
    missing = used - bindings.keys()
    require(not missing, f"Unbound IONetworkingFamily imports: {sorted(missing)}")
    return {name: bindings[name] + slide for name in used}


def wireless_fallback(work, radio):
    # XNU links statically. An unresolved arm64e weak_import still needs an
    # authenticated address. A strong station handler replaces the weak symbol
    # but leaves the private marker at the fallback's address.
    source = work / "wireless-fallback.cpp"
    source.write_text(r'''#include <sys/errno.h>
extern "C" __attribute__((weak, visibility("hidden")))
int qcom_macos_wireless_request(unsigned long, void *) { return ENXIO; }
asm(".private_extern _qcom_macos_wireless_unavailable\n"
    ".set _qcom_macos_wireless_unavailable, _qcom_macos_wireless_request");
''')
    if not radio:
        # The diagnostic sysctl is linked in every profile. Only QcomMacosRadio.cpp
        # provides the HCI handoff in radio-enabled kernels.
        with source.open("a") as stream:
            stream.write('#include <stdint.h>\nextern "C" int qcom_macos_publish_bt_controller(uint64_t) { return ENOTSUP; }\n')
    obj = source.with_suffix(".o")
    compile_cpp(source, obj, ("-g0",))
    return obj


def build(work):
    abi = json.loads(ABI.read_text())
    require(abi["kernelcache_sha256"] == json.loads(REFERENCE.read_text())["inputs"]["kernelcache_sha256"],
            "Ethernet ABI and XnuPrelink collection mismatch")
    flags = (*network_headers(work), "-g0",
             f'-DQCOM_MACOS_ETHERNET_CONTROLLER_SIZE={abi["instance_size"]}',
             f'-DQCOM_MACOS_ETHERNET_INTERFACE_SIZE={abi["interface_instance_size"]}')
    units = ["QcomMacosEthernet"]
    radio = os.environ.get("QCOM_MACOS_BUILD_RADIO") == "1"
    if radio:
        flags += ("-DQCOM_MACOS_BUILD_RADIO",)
        units.append("RadxaQ8BLanInterface")
    bindings, objects = {}, []
    for unit in units:
        obj = work / f"{unit}.o"
        compile_cpp(KITS / f"{unit}.cpp", obj, flags)
        raw = obj.read_bytes()
        bindings.update(network_bindings(raw, abi, wired=unit == "RadxaQ8BLanInterface"))
        late = work / f"{unit}.late.o"
        run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
             f"--globalize-symbol=__GLOBAL__sub_I_{unit}.cpp", obj, late])
        objects.append(late)
    objects.extend(relocated_bindings(work, "eth", bindings))
    objects.append(wireless_fallback(work, radio))
    cpu_subtype = slice(8, 12)
    for member in objects:
        data = member.read_bytes()
        check_object(data, member.name)
        require(data[cpu_subtype] == raw[cpu_subtype], f"{member.name}: kernel ABI mismatch")
    archive = work / "libQcomMacosEthernet.a"
    run(["xcrun", "ar", "rcs", archive, *objects])
    archive.replace(OUT / archive.name)
    print(f"PASS: built {os.path.relpath(OUT / archive.name, invocation_dir)} "
          f"({len(bindings)} bindings, {len(abi['slots'])} controller slots, "
          f"{len(abi['interface_slots'])} interface slots verified)")


OUT.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(dir=OUT) as staging:
    build(Path(staging))
