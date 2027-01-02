# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adapted from UniXNU-sheng build-gop-legacy-display-27.py. See ../UNIXNU-LICENSE.
"""Build the Q8B USB host against the pinned macOS AppleUSBXHCI ABI."""
import hashlib
import json

from qcom_macos_kernel_abi import (
    DEVICE, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)


ABI_SHA256 = "b9e4f3052e2cf2d92485b72507795aadcb4eb656562c96645bc447347154e7d1"


def xhci_header(abi):
    methods = abi["methods"]
    macros = "".join(f'#define {macro} {methods[slot]["name"]}\n' for slot, macro in abi["macros"].items())
    size = abi["instance_size"]
    header = f"""// Generated from the reviewed AppleUSBXHCI ABI.
#pragma once
#include <IOKit/IOService.h>
class IOInterruptEventSource;
#define QCOM_DWC3_HAS_XHCI_INTR_HOOKS 1
{macros}class AppleUSBXHCI : public IOService {{
    OSDeclareAbstractStructors(AppleUSBXHCI)
    unsigned char originalPrivate[{size} - sizeof(IOService)];
public:
    void free() override;
    bool init(OSDictionary *properties=nullptr) override;
    IOReturn setProperties(OSObject *) override;
    bool didTerminate(IOService *,IOOptionBits,bool *) override;
    void systemWillShutdown(IOOptionBits) override;
    void registerService(IOOptionBits options=0) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool open(IOService *,IOOptionBits options=0,void *arg=nullptr) override;
    void close(IOService *,IOOptionBits options=0) override;
    bool handleOpen(IOService *,IOOptionBits,void *) override;
    void handleClose(IOService *,IOOptionBits) override;
    bool handleIsOpen(const IOService *) const override;
    bool terminate(IOOptionBits options=0) override;
    bool matchPropertyTable(OSDictionary *,SInt32 *) override;
    bool attach(IOService *) override;
    IOWorkLoop *getWorkLoop() const override;
    IOReturn message(UInt32,IOService *,void *arg=nullptr) override;
    void PMstop() override;
    IOReturn setPowerState(unsigned long,IOService *) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags,unsigned long,IOService *) override;
"""
    for index in range(abi["base_slots"], len(abi["slots"])):
        method = methods[str(index)]
        header += f'    virtual {method["returns"]} {method["name"]}({method["parameters"]});\n'
    return header + f'}};\nstatic_assert(sizeof(AppleUSBXHCI) == {size}, "Original controller instance size");\n'


def xhci_bindings(raw, abi, slide):
    symbols = object_symbols(raw)
    slots = [(int(target, 16), int(diversity, 16)) for target, diversity in abi["slots"]]
    entries = object_vtable(raw, symbols, "__ZTV15RadxaQ8BUsbXhci", len(slots) + 1)
    require(all(entries[:-1]) and not entries[-1], f"Expected {len(slots)} RadxaQ8BUsbXhci slots")
    kernel_text = range(*(int(value, 16) for value in abi["kernel_text"]))
    pure = int(abi["pure_target"], 16)
    bindings = {name: int(value, 16) for name, value in abi["bindings"].items()}
    service_overrides = {name.replace("22AppleUSBHostController", "12AppleUSBXHCI")
                         for name in abi["service_overrides"]}
    lifecycle = {190: "5startEP9IOService", 191: "4stopEP9IOService"}
    for index, (name, word) in enumerate(entries[:-1]):
        target, diversity = slots[index]
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == diversity,
                f"RadxaQ8BUsbXhci slot {index} ({name}) ABI mismatch")
        owned = name.startswith(("__ZN15RadxaQ8BUsbXhci", "__ZNK15RadxaQ8BUsbXhci"))
        if index in (0, 1, 7):  # Destructors and getMetaClass.
            require(owned, f"Expected RadxaQ8BUsbXhci slot {index} ({name})")
            continue
        require(target != pure, f"Abstract AppleUSBXHCI slot {index} ({name})")
        if index < abi["base_slots"]:
            if target in kernel_text:
                require(not owned and "12AppleUSBXHCI" not in name, f"Expected inherited slot {index} ({name})")
                continue
            if index in lifecycle:
                require(name == "__ZN15RadxaQ8BUsbXhci" + lifecycle[index], f"Missing RadxaQ8BUsbXhci override at {index}")
        else:
            method = abi["methods"][str(index)]["name"]
            owner = "15RadxaQ8BUsbXhci" if str(index) in abi["macros"] else "12AppleUSBXHCI"
            require(name.startswith(f"__ZN{owner}{len(method)}{method}E"),
                    f"Unexpected RadxaQ8BUsbXhci slot {index} ({name})")

        # Qualified calls still use the original slot even when our vtable overrides it.
        original = name.replace("15RadxaQ8BUsbXhci", "12AppleUSBXHCI", 1)
        if index < abi["base_slots"]:
            require(original in service_overrides, f"Missing AppleUSBXHCI override at {index} ({name})")
            service_overrides.remove(original)
        require(bindings.setdefault(original, target) == target, f"AppleUSBXHCI slot {index} target mismatch")
    require(not service_overrides, f"Missing AppleUSBXHCI methods {sorted(service_overrides)}")
    used = {name for name, _, kind in symbols if kind == 1 and "12AppleUSBXHCI" in name}
    require(used and used <= bindings.keys(), f"Unbound AppleUSBXHCI imports {sorted(used - bindings.keys())}")
    return {name: bindings[name] + slide for name in used}


def build_usb(output, build, kernel_hash, slide, flags=()):
    require(build == "26C5035r", "Q8B USB host requires macOS 26C5035r")
    abi_path = DEVICE.parent / "third_party/UniXNU-sheng/scripts" / f"usb-xhci-{build}.json"
    data = abi_path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == ABI_SHA256, "Unexpected AppleUSBXHCI ABI fixture hash")
    abi = json.loads(data)
    require(abi["kernelcache_sha256"] == kernel_hash and int(abi["collection_slide"], 16) == slide,
            "Q8B USB host ABI and kernel collection mismatch")
    (output / "OriginalUsbXhciABI.h").write_text(xhci_header(abi))
    obj = output / "RadxaQ8BUsb.o"
    compile_cpp(KITS / "RadxaQ8BUsb.cpp", obj, ("-I", str(output), "-I", str(KITS), *flags))
    bindings = xhci_bindings(obj.read_bytes(), abi, slide)
    late = output / "RadxaQ8BUsb.late.o"
    run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_RadxaQ8BUsb.cpp", obj, late])
    objects = [late, *relocated_bindings(output, "usb", bindings)]
    print(f"PASS: Q8B USB host ({len(abi['slots'])} slots, {len(bindings)} bindings)")
    return objects, abi_path
