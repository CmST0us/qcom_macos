#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adapted from UniXNU-sheng build-gop-legacy-display-27.py. See ../UNIXNU-LICENSE.
"""Build the Q8B GOP display and selected graphics backend for macOS."""
import hashlib
import json
import os
import sys

from qcom_macos_kernel_abi import (
    ROOT, DEVICE, KITS, compile_cpp, llvm, object_symbols, object_vtable,
    relocated_bindings, require, run,
)
from kernel_target import ARCH, check_object
from qcom_macos_hid import build_input
from radxa_q8b_usb import build_usb

BUILD = "26C5035r"
adreno = os.getenv("QCOM_MACOS_BUILD_ADRENO") == "1"
graphics_flags = ["-DQCOM_MACOS_BUILD_ADRENO=1"] if adreno else []
radio = os.getenv("QCOM_MACOS_BUILD_RADIO") == "1"
video = adreno and os.getenv("QCOM_MACOS_BUILD_VIDEO") == "1"
typec = os.getenv("QCOM_MACOS_BUILD_TYPEC") == "1"
display_audio = os.getenv("QCOM_MACOS_DISPLAY_AUDIO") == "1"
audio = display_audio or os.getenv("QCOM_MACOS_BUILD_AUDIO") == "1"
if typec:
    graphics_flags.append("-DQCOM_MACOS_BUILD_TYPEC=1")
if display_audio:
    graphics_flags.append("-DQCOM_MACOS_DISPLAY_AUDIO=1")
if audio:
    graphics_flags.append("-DQCOM_MACOS_BUILD_AUDIO=1")
if os.getenv("QCOM_MACOS_BOOT_BENCH") == "1":
    require(adreno and video, "Commissioning requires the standalone Adreno + VPU build")
    graphics_flags.append("-DQCOM_MACOS_BOOT_BENCH=1")
if video:
    graphics_flags.append("-DQCOM_MACOS_BUILD_VIDEO=1")
if radio:
    graphics_flags.append("-DQCOM_MACOS_BUILD_RADIO=1")
require(ARCH == "arm64e" and os.environ["UNIXNU_IPSW_BUILD"] == BUILD
        and os.environ["UNIXNU_XNU_TARGET"] == "macosx", "Q8B display requires macOS 26C5035r arm64e")
OUT = ROOT / "build/native-legacy-display"
OUT.mkdir(parents=True, exist_ok=True)
ABI_PATH = DEVICE.parent / "third_party/UniXNU-sheng/scripts" / f"legacy-display-{BUILD}.json"
abi = json.loads(ABI_PATH.read_text())
require(abi["build"] == BUILD, "Unexpected IOMobileFramebufferLegacy build")
BASE = abi["base_slots"]
slide = int(abi["collection_slide"], 16)
slots = [(int(t, 16), int(d, 16)) for t, d in abi["slots"]]
D, R, N = abi["display"], abi["request"], abi["notify"]
PROTOTYPES = abi["prototypes"]
by_slot = {slot: name for name, slot in abi["methods"].items()}
pure = {i for i, (target, _) in enumerate(slots) if target == int(abi["pure_target"], 16)}
# macOS 26C5035r distinguishes a timing query from gated cancellation.
# See UniXNU-caihong 55c808a scripts/build_pad_display.py (slots 470/471).
# Keep the pinned Sheng fixture intact and check both original discriminators.
require(by_slot.get(470) == "cancelSwapsAfterTimeout" and 470 in pure and slots[470][1] == 0x1a07
        and 471 not in by_slot and slots[471] == (0xfffffe000ac26dbc, 0xa117),
        "Review the macOS timing predicate and swap cleanup ABI")
by_slot.update({470: "are_timings_enabled", 471: "clear_up_swap_queue_gated"})
PROTOTYPES.update(are_timings_enabled="bool are_timings_enabled() const",
                  clear_up_swap_queue_gated="void clear_up_swap_queue_gated()")
abi["bindings"]["__ZN25IOMobileFramebufferLegacy25clear_up_swap_queue_gatedEv"] = hex(slots[471][0])
renames = [f"#define {base} {name}\n" for base, (name, _) in abi["names"].items()]
leaves = ' '.join(f'LEAF({i})' for i in abi['leaves'])
# The macOS family's swap request and notification fields (gen-board-abi.py); the iPadOS header has none of them.
MACOS_CONSTANTS = ('#define NATIVE_LEGACY_MACOS 1\n'
    f"static constexpr unsigned kLegacyCurrentSwap={D['current']};\n"
    f"static constexpr unsigned kRequestDropReasons={R.get('drop_reasons', 0)},kRequestSwapInfoA={R.get('swap_info_a', 0)},kRequestSwapInfoB={R.get('swap_info_b', 0)};\n"
    f"static constexpr unsigned kLegacySwapInfoTime={D.get('swap_info_time', 0)},kLegacySwapInfoHeld={D.get('swap_info_held', 0)};\n"
    f"static constexpr unsigned kNotifyAsyncReference={N.get('async_reference', 0)},kNotifyMask={N.get('mask', 0)},kNotifyLastTime={N.get('last_time', 0)};\n"
    )
PROTECTION_DEFINE = '#define NATIVE_LEGACY_PROTECTION_BITS 1\n' if 'protectionBits' in abi['methods'] else ''
header = f'''// SPDX-License-Identifier: BSD-2-Clause-Patent
// Opaque ABI storage for the original macOS 27.3 (26C5035r) class, generated from {ABI_PATH.name}. Each original slot is declared
// under a name whose pointer-authentication discriminator is the original slot's diversity (the names below), so original
// callers authenticate the owned subclass's entries. Only qualified base prototypes may be called from source.
#pragma once
#include <IOKit/IOService.h>
#include <libkern/libkern.h>
extern "C" OSObject *native_legacy_default_surface_create(OSObject *,uint32_t,uint32_t);
struct OriginalLegacySwapRequest;
struct OriginalLegacyStateRequest {{uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];}};
static constexpr unsigned kLegacyVsyncClients={D['vsync_clients']};
static constexpr unsigned kRequestRect0={R['rect0']},kRequestRect1={R['rect1']},kRequestMasks={R['masks']},kRequestOptions={R['options']},kRequestDims={R['dims']},kRequestSurfaces={R['surfaces']},kRequestNext={R['next']};
#define NATIVE_LEGACY_LEAVES(LEAF) {leaves}
#define NATIVE_LEGACY_DEFAULT_SURFACE 1
#define NATIVE_LEGACY_CLEAR_SWAP_QUEUE 1
{PROTECTION_DEFINE}{MACOS_CONSTANTS}static constexpr unsigned kLegacyDefaultSurface={D['default_surface']};
{''.join(renames)}class IOMobileFramebufferLegacy : public IOService {{
 OSDeclareAbstractStructors(IOMobileFramebufferLegacy)
 unsigned char originalPrivate[{abi['instance_size']}-sizeof(IOService)];
public:
 bool installDefaultSurface(uint32_t width,uint32_t height) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  OSObject *root=nullptr,*surface=nullptr;
  memcpy(&surface,self+kLegacyDefaultSurface,sizeof(surface));
  if(surface)return true;
  memcpy(&root,self+{D['surface_root']},sizeof(root));
  if(!root)return false;
  surface=native_legacy_default_surface_create(root,width,height);
  if(!surface)return false;
  // Transfer the factory reference to the family; its stop path releases this field.
  memcpy(self+kLegacyDefaultSurface,&surface,sizeof(surface));
  return true;
 }}
 void installBootDimensions(uint32_t width,uint32_t height) {{
  memcpy(reinterpret_cast<unsigned char *>(this)+{D['width']},&width,4);memcpy(reinterpret_cast<unsigned char *>(this)+{D['height']},&height,4);
 }}
 const OriginalLegacySwapRequest *pendingSwapRequest() const {{
  const OriginalLegacySwapRequest *request=nullptr;
  memcpy(&request,reinterpret_cast<const unsigned char *>(this)+{D['head']},sizeof(request));return request;
 }}
 const OriginalLegacySwapRequest *queuedAfter(const OriginalLegacySwapRequest *request) const {{
  if(!request)return nullptr;
  const OriginalLegacySwapRequest *next=nullptr;
  memcpy(&next,reinterpret_cast<const unsigned char *>(request)+kRequestNext,sizeof(next));return next;
 }}
 // Tail queue: head {D['head']}, tail pointer {D['tail']}, each request's next {R['next']} and previous-link {R['prev']}; the head moves
 // to the current-swap slot {D['current']} for the original completion body.
 bool activateOnlyPendingSwap(const OriginalLegacySwapRequest *request) {{
  auto self=reinterpret_cast<unsigned char *>(this);
  auto bytes=reinterpret_cast<const unsigned char *>(request);
  const void *current=nullptr,*head=nullptr,*tail=nullptr,*next=nullptr,*previous=nullptr;
  memcpy(&current,self+{D['current']},8);memcpy(&head,self+{D['head']},8);memcpy(&tail,self+{D['tail']},8);
  if(!request || current || head!=request)return false;
  memcpy(&next,bytes+{R['next']},8);memcpy(&previous,bytes+{R['prev']},8);
  if(previous!=self+{D['head']})return false;
  if(next) {{
   const void *link=self+{D['head']};
   memcpy(const_cast<unsigned char *>(reinterpret_cast<const unsigned char *>(next))+{R['prev']},&link,8);
  }} else if(tail!=bytes+{R['next']})return false;
  memcpy(self+{D['current']},&request,8);
  if(next) {{memcpy(self+{D['head']},&next,8);}}
  else {{const void *empty=nullptr,*emptyTail=self+{D['head']};memcpy(self+{D['head']},&empty,8);memcpy(self+{D['tail']},&emptyTail,8);}}
  return true;
 }}
 void free() override;
 bool init(OSDictionary *properties=nullptr) override;
 IOReturn setProperties(OSObject *) override;
 void systemWillShutdown(IOOptionBits) override;
 IOService *probe(IOService *,SInt32 *) override;
 bool start(IOService *) override;
 void stop(IOService *) override;
 IOWorkLoop *getWorkLoop() const override;
 IOReturn newUserClient(task_t,void *,UInt32,IOUserClient **) override;
 IOReturn setPowerState(unsigned long,IOService *) override;
'''
for i in range(BASE, len(slots)):
    if i in by_slot:
        header += f' virtual {PROTOTYPES[by_slot[i]]};\n'
    elif i in pure:
        header += f' virtual __attribute__((noreturn)) void opaque{i}()=0;\n'
    else:
        header += f' virtual __attribute__((deprecated("Unclassified ABI: never call from source"))) void opaque{i}();\n'
header += f'}};\nstatic_assert(sizeof(IOMobileFramebufferLegacy)=={abi["instance_size"]},"Actual original instance extent");\n'
(OUT / 'OriginalLegacyFramebufferABI.h').write_text(header)
obj = OUT / "NativeLegacyDisplay.o"
driver = ROOT / "drivers/GopFramebuffer"
if adreno:
    # Compile a local copy. The component checkout is shared by CPU-Metal and Adreno builds.
    original = driver / "NativeLegacyDisplay.cpp"
    hook = DEVICE / "patches/gpu/radxa-q8b-dpu-display.patch"
    source = OUT / original.name
    source.unlink(missing_ok=True)
    run(["patch", "-s", "-f", "-F", "0", "-o", source, original, hook])
    compile_cpp(source, obj, [f"-I{driver}", f"-I{KITS}"])
    check_object(obj.read_bytes(), obj.name)
else:
    print(run([sys.executable, ROOT / 'scripts/build-arm-driver.py', 'NativeLegacyDisplay'], text=True), end='')

raw = obj.read_bytes()
symbols = object_symbols(raw)
entries = object_vtable(raw, symbols, "__ZTV19NativeLegacyDisplay", len(slots) + 1)
compiled = entries[:-1]
require(all(compiled) and not entries[-1], f"Expected {len(slots)} display vtable slots")
for i, (name, word) in enumerate(compiled):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and (word >> 32) & 0xffff == slots[i][1],
            f'Slot {i} ({name}) signed with IA, address diversity and the original diversity {slots[i][1]:#x}')
family = range(*(int(x, 16) for x in abi["family_text"]))
bindings = {name: int(va, 16) + slide for name, va in abi['bindings'].items()}
owned = set()
for i, (name, _) in enumerate(compiled):
    if name.startswith(('__ZN19NativeLegacyDisplay', '__ZNK19NativeLegacyDisplay')):
        owned.add(i)
    elif '25IOMobileFramebufferLegacy' in name:
        require(i not in pure, f'No unresolved original abstract target at slot {i}')
        require(bindings.get(name, slots[i][0] + slide) == slots[i][0] + slide, 'One original address per name')
        bindings[name] = slots[i][0] + slide
    else:
        require(i < BASE and slots[i][0] not in family, f'Slot {i} ({name}) is inherited unchanged by the original family')
require(pure <= owned, 'Every original abstract slot is implemented by the owned backend')
undefined = {n for n, _, k in symbols if k == 1 and 'IOMobileFramebufferLegacy' in n}
require(undefined <= set(bindings), 'Every original-class import is bound: ' + ', '.join(sorted(undefined - set(bindings))))

late = OUT / "NativeLegacyDisplay.late.o"
run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
     "--globalize-symbol=__GLOBAL__sub_I_NativeLegacyDisplay.cpp", obj, late])
objects = [late, *relocated_bindings(OUT, "original", bindings)]
sources = [KITS / name for name in ("RadxaQ8BDisplay.cpp", "QcomMacosSurface.cpp", "RadxaQ8BUart.cpp", "QcomMacosConsole.cpp")]
if adreno:
    sources.append(KITS / "RadxaQ8BDpu.cpp")
if typec:
    sources.append(KITS / "RadxaQ8BTypeCDp.cpp")
    if not adreno:
        sources.append(KITS / "RadxaQ8BTypeCGop.cpp")
if adreno or typec:
    sources.append(KITS / "RadxaQ8BTypeCMirror.cpp")
for source in sources:
    dest = OUT / (source.stem + ".o")
    compile_cpp(source, dest, graphics_flags)
    objects.append(dest)

# IOAccelerator is an IOService subclass with the same operational slots.
# Its metaclass is available only after IOGraphicsFamily loads.
accelerator_path = ROOT / "scripts/data/ioaccelerator-base-abi-26C5035r.json"
plan = json.loads(accelerator_path.read_text())
require(plan["kernelcache_sha256"] == abi["kernelcache_sha256"] and
        int(plan["collection_slide"], 16) == slide and plan["base_class"] == "IOAccelerator" and
        plan["instance_bytes"] == 136 and plan["virtual_entries"] == BASE and
        not plan["operational_overrides"], "Incompatible IOAccelerator ABI")
metal = KITS / "QcomMacosSoftwareMetal.cpp"
sources.append(metal)
metal_obj = OUT / "QcomMacosSoftwareMetal.o"
compile_cpp(metal, metal_obj, graphics_flags)
metal_raw = metal_obj.read_bytes()
metal_syms = object_symbols(metal_raw)
metal_vt = object_vtable(metal_raw, metal_syms, "__ZTV22QcomMacosSoftwareMetal", BASE + 1)
require(all(metal_vt[:-1]) and not metal_vt[-1], "Unexpected QcomMacosSoftwareMetal vtable")
for index, (name, word) in enumerate(metal_vt[:-1]):
    require(word >> 63 and word >> 48 & 1 and word >> 49 & 3 == 0 and
            (word >> 32) & 0xffff == slots[index][1], f"IOAccelerator slot {index} ABI mismatch")
base_symbols = {
    "__ZN13IOAcceleratorC2EPK11OSMetaClass": plan["protected_compatible_constructor_aliases"][0],
    "__ZN13IOAcceleratorD2Ev": plan["nondeleting_destructor"],
    "__ZN13IOAccelerator10gMetaClassE": plan["metaclass"],
}
imports = {n for n, _, kind in metal_syms if kind == 1 and "13IOAccelerator" in n}
require(imports and imports <= base_symbols.keys(), f"Unexpected IOAccelerator imports {imports}")
objects.extend(relocated_bindings(OUT, "accelerator", {n: int(base_symbols[n], 16) + slide for n in imports}))
metal_late = OUT / "QcomMacosSoftwareMetal.late.o"
run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
     "--globalize-symbol=__GLOBAL__sub_I_QcomMacosSoftwareMetal.cpp", metal_obj, metal_late])
objects.append(metal_late)
hid_objects, hid_abi = build_input(OUT, BUILD, abi["kernelcache_sha256"], slide)
objects.extend(hid_objects)
sources.append(KITS / "QcomMacosInput.cpp")
usb_objects, usb_abi = build_usb(OUT, BUILD, abi["kernelcache_sha256"], slide, graphics_flags)
objects.extend(usb_objects)
sources.append(KITS / "RadxaQ8BUsb.cpp")
if typec:
    from radxa_q8b_usb_device import build_usb_device
    device_objects, device_abi = build_usb_device(OUT, BUILD, abi["kernelcache_sha256"], slide)
    objects.extend(device_objects)
    sources.append(KITS / "RadxaQ8BUsbDevice.cpp")
if adreno:
    from radxa_q8b_adreno import build_adreno
    objects.extend(build_adreno())
if radio:
    from qcom_macos_radio import build_radio
    objects.extend(build_radio())
if video:
    from qcom_macos_video import build_video
    objects.extend(build_video())
if typec or audio:
    from radxa_q8b_audio import build_adsp
    objects.extend(build_adsp(graphics_flags, audio=audio, typec=typec, video=video, adreno=adreno))
for obj in objects:
    member = obj.read_bytes()
    check_object(member, obj.name)
    require(member[8:12] == raw[8:12], f"Kernel ABI mismatch in {obj.name}")

archive = OUT / "libNativeLegacyDisplay.late.a"
archive.unlink(missing_ok=True)
run(["xcrun", "ar", "rcs", archive, *objects])


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


inputs = [accelerator_path, driver / "NativeLegacyDisplay.cpp", *sorted(driver.glob("*.h"))]
inputs += [ROOT / "kits/RadxaQ8B" / source.name for source in sources]
inputs.append(ROOT / "kits/RadxaQ8B/RadxaQ8BUart.h")
inputs.append(ROOT / "kits/RadxaQ8B/QcomMacosEthernet.h")
inputs += sorted((ROOT / "kits/RadxaQ8B").glob("QcomMacosRender*.h"))
inputs += sorted((ROOT / "kits/RadxaQ8B").glob("RadxaQ8BUsb*.h"))
if adreno:
    inputs += [OUT / "NativeLegacyDisplay.cpp", ROOT / "kits/RadxaQ8B/RadxaQ8BScanout.h"]
    inputs += sorted((ROOT / "kits/RadxaQ8B").glob("RadxaQ8BDpu*.h"))
    inputs.append(ROOT / "build/radxa-q8b-adreno/build-report.json")
if radio:
    inputs.append(ROOT / "build/qcom-macos-radio/build-report.json")
if video:
    inputs.append(ROOT / "build/radxa-q8b-video/build-report.json")
if typec or audio:
    inputs.append(ROOT / "build/radxa-q8b-audio/build-report.json")
if adreno or typec:
    inputs += sorted((ROOT / "kits/RadxaQ8B").glob("RadxaQ8BTypeC*.h"))
report = {
    "archive_sha256": digest(archive),
    "source_sha256": {str(path.relative_to(ROOT)): digest(path) for path in inputs},
    "kernelcache_sha256": abi["kernelcache_sha256"],
    "abi_sha256": digest(ABI_PATH),
    "hid_abi_sha256": digest(hid_abi),
    "usb_abi_sha256": digest(usb_abi),
}
if typec:
    report["usb_device_abi_sha256"] = digest(device_abi)
(OUT / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
print(f"PASS: Q8B display ({len(slots)} slots, {len(bindings)} bindings, DPU={int(adreno)})")
