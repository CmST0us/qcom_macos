# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, UniXNU contributors. All rights reserved.
# ABI conventions from UniXNU-sheng (2840883f), scripts/build-gop-legacy-display-27.py.
# See ../UNIXNU-LICENSE and the sibling radxa_q8b_usb.py host builder.
"""Bind the Q8B device controller to the reviewed macOS AppleUSBXDCI fileset."""
import hashlib
import json

from qcom_macos_kernel_abi import (
    DEVICE, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)


ABI_SHA256 = "387aec6667edefd3aecf93627a97f689cb54c9421b30f04e7b4d9f922526e74e"
CONTROLLER = "15RadxaQ8BUsbXdci"
BASE = "12AppleUSBXDCI"


def xdci_header(abi):
    methods = abi["methods"]
    macros = dict(abi["macros"])
    # 26C5035r AppleUSBXDCI::periodicTrafficActive() returns the native count
    # as a boolean. Reuse it instead of reading the endpoint bookkeeping.
    macros["380"] = "XDCI_PERIODIC_ACTIVE"
    aliases = "".join(f'#define {macro} {methods[slot]["name"]}\n' for slot, macro in macros.items())
    declarations = []
    for index in range(abi["base_slots"], len(abi["slots"])):
        method = methods[str(index)]
        pure = " = 0" if abi["slots"][index][0] == abi["pure_target"] else ""
        declarations.append(
            f'    virtual {method["returns"]} {method["name"]}({method["parameters"]}){pure};\n'
        )
    size = abi["instance_size"]
    return f"""// Generated from usb-xdci-26C5035r.json. Layout checked against
// AppleUSBXDCI::start, free, getInterrupterCount, initDeviceController
// and getMaxSpeedCapability in this kernel collection.
#pragma once
#include <IOKit/IOService.h>
#include <IOKit/IODeviceMemory.h>
{aliases}
class AppleUSBXDCI : public IOService {{
    OSDeclareAbstractStructors(AppleUSBXDCI)
public:
    unsigned char familyPrivate[0x448 - sizeof(IOService)];
    IOMemoryMap *xdciMap;
    volatile uint32_t *xdciRegisters;
    unsigned char controllerPrivate[0x2628 - 0x458];
    uint32_t xdciInterrupters;
    uint32_t xdciPowerDownScale;
    uint32_t xdciNumP;
    uint32_t xdciMaxSpeed;
    unsigned char tailPrivate[{size} - 0x2638];

    void free() override;
    bool init(OSDictionary *properties = nullptr) override;
    IOReturn setProperties(OSObject *) override;
    bool start(IOService *) override;
    void stop(IOService *) override;
    bool terminate(IOOptionBits options = 0) override;
    IOWorkLoop *getWorkLoop() const override;
    using IOService::callPlatformFunction;
    IOReturn callPlatformFunction(const OSSymbol *, bool, void *, void *, void *, void *) override;
    IOReturn setPowerState(unsigned long, IOService *) override;
    unsigned long maxCapabilityForDomainState(IOPMPowerFlags) override;
    unsigned long initialPowerStateForDomainState(IOPMPowerFlags) override;
    IOReturn powerStateWillChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
    IOReturn powerStateDidChangeTo(IOPMPowerFlags, unsigned long, IOService *) override;
{''.join(declarations)}}};
static_assert(sizeof(AppleUSBXDCI) == {size}, "AppleUSBXDCI instance layout");
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Winvalid-offsetof"
static_assert(__builtin_offsetof(AppleUSBXDCI, xdciMap) == 0x448, "map");
static_assert(__builtin_offsetof(AppleUSBXDCI, xdciRegisters) == 0x450, "MMIO");
static_assert(__builtin_offsetof(AppleUSBXDCI, xdciInterrupters) == 0x2628, "interrupts");
static_assert(__builtin_offsetof(AppleUSBXDCI, xdciMaxSpeed) == 0x2634, "speed");
#pragma clang diagnostic pop
"""


def xdci_bindings(raw, abi, slide):
    symbols = object_symbols(raw)
    slots = abi["slots"]
    entries = object_vtable(raw, symbols, "__ZTV" + CONTROLLER, len(slots) + 1)
    require(all(entries[:-1]) and not entries[-1], f"Expected {len(slots)} RadxaQ8BUsbXdci slots")
    kernel = range(*(int(value, 16) for value in abi["kernel_text"]))
    bindings = {name: int(value, 16) for name, value in abi["bindings"].items()}
    services = {name.replace("21IOUSBDeviceController", BASE) for name in abi["service_overrides"]}
    for index, (name, word) in enumerate(entries[:-1]):
        target, diversity = (int(value, 16) for value in slots[index])
        label = f"RadxaQ8BUsbXdci slot {index} ({name})"
        require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and
                (word >> 32) & 0xffff == diversity, f"{label} ABI mismatch")
        owned = name.startswith(("__ZN" + CONTROLLER, "__ZNK" + CONTROLLER))
        if index in (0, 1, 7):
            require(owned, f"{label} missing board structor or metaclass")
            continue
        original = name.replace(CONTROLLER, BASE, 1)
        if index < abi["base_slots"]:
            if target in kernel:
                require(not owned and BASE not in name, f"{label} must be inherited from XNU")
                continue
            require(original in services, f"{label} missing native service override")
            services.remove(original)
            require(owned == (index == 190), f"{label} unexpected lifecycle owner")
        else:
            method = abi["methods"][str(index)]["name"]
            require(owned == (str(index) in abi["macros"]) and
                    original.startswith(f"__ZN{BASE}{len(method)}{method}E"),
                    f"{label} unexpected controller override")
        if target == int(abi["pure_target"], 16):
            require(owned, f"{label} missing implementation")
            continue
        # Keep the base target for qualified super calls, including reset.
        require(bindings.setdefault(original, target) == target, f"{label} conflicting targets")
    require(not services, f"Missing AppleUSBXDCI overrides {sorted(services)}")
    used = {name for name, _, kind in symbols if kind == 1 and BASE in name}
    require(used and used <= bindings.keys(), f"Unbound AppleUSBXDCI imports {sorted(used - bindings.keys())}")
    return {name: bindings[name] + slide for name in used}


def build_usb_device(output, build, kernel_hash, slide):
    require(build == "26C5035r", "Q8B USB device requires macOS 26C5035r")
    path = DEVICE.parent / "third_party/UniXNU-sheng/scripts" / f"usb-xdci-{build}.json"
    data = path.read_bytes()
    require(hashlib.sha256(data).hexdigest() == ABI_SHA256, "Unexpected AppleUSBXDCI ABI fixture hash")
    abi = json.loads(data)
    require(abi["kernelcache_sha256"] == kernel_hash and int(abi["collection_slide"], 16) == slide,
            "Q8B USB device ABI and kernel collection mismatch")
    (output / "OriginalUsbXdciABI.h").write_text(xdci_header(abi))
    obj = output / "RadxaQ8BUsbDevice.o"
    compile_cpp(KITS / "RadxaQ8BUsbDevice.cpp", obj, ("-I", str(output), "-I", str(KITS)))
    bindings = xdci_bindings(obj.read_bytes(), abi, slide)
    late = output / "RadxaQ8BUsbDevice.late.o"
    run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
         "--globalize-symbol=__GLOBAL__sub_I_RadxaQ8BUsbDevice.cpp", obj, late])
    objects = [late, *relocated_bindings(output, "usb-device", bindings)]
    print(f"PASS: Q8B USB device ({len(abi['slots'])} slots, {len(bindings)} bindings)")
    return objects, path
