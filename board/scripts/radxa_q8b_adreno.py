# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the SC8280XP Adreno 690 GPU in the selected XNU tree, isolated from the CPU-Metal baseline."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile

from qcom_macos_kernel_abi import DEVICE, KITS, ROOT, compile_kernel, llvm, run, sdk
from kernel_target import TRIPLE

sys.path.insert(0, str(DEVICE.parent / "scripts/20-kernel"))
import adreno_firmware  # noqa: E402

UNIXNU = DEVICE.parent / "third_party/UniXNU"
PATCHES = DEVICE / "patches/gpu"
COMPONENTS = (
    "Cpu", "Memory", "Pool", "Vm", "SmmuContext", "SmmuMemory", "GmuMemory", "GmuContext",
    "GpuContext", "Ring", "Preempt", "Submit", "Timer", "UserClient",
)


def firmware_object(output):
    firmware = Path(os.environ["RADXA_Q8B_ADRENO_FIRMWARE"])
    assembly = [".section __DATA_CONST,__const"]
    for name, symbol in zip(adreno_firmware.FIRMWARE, ("gmu", "sqe", "zap"), strict=True):
        path = firmware / name
        if not path.is_file():
            raise SystemExit("Run make adreno-firmware or supply the pinned GPU firmware in dl/q8b-adreno")
        adreno_firmware.check(path)
        label = "_radxa_q8b_a690_" + symbol
        assembly.extend([".p2align 4", ".globl " + label, label + ":",
                         ".incbin " + json.dumps(str(path)), label + "_end:",
                         ".p2align 3", ".globl " + label + "_size", label + "_size:",
                         ".quad " + label + "_end-" + label])
    source = output / "q8b-firmware.S"
    source.write_text("\n".join(assembly) + "\n")
    obj = source.with_suffix(".o")
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c", source, "-o", obj])
    return obj


def stage(path, work, patches):
    dest = work / path.name
    dest.mkdir()
    for source in sorted(path.iterdir()):
        if source.suffix in (".c", ".cpp", ".h", ".inc") and not source.stem.startswith("test"):
            shutil.copyfile(source, dest / source.name)
    for name in patches:
        run(["patch", "-s", "-f", "-F", "0", "-p1", "-d", dest, "-i", PATCHES / f"radxa-q8b-a690-{name}.patch"])
    return dest


def build_adreno():
    output = ROOT / "build/radxa-q8b-adreno"
    output.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        work = Path(scratch)
        driver = stage(UNIXNU / "drivers/Adreno740", work, ("context", "ring", "client"))
        smmu = stage(UNIXNU / "kits/ArmSmmu4K", work, ("smmu",))
        firmware = UNIXNU / "kits/AdrenoFirmware"
        pm4 = UNIXNU / "kits/AdrenoPM4"
        flags = [f"-I{p}" for p in (driver, smmu, firmware, pm4, KITS)]
        # Keep patched sources isolated while giving Mach-O debug records
        # stable paths across rebuilds and checkout locations.
        flags += [f"-ffile-prefix-map={DEVICE.parent}=.", f"-ffile-prefix-map={work}=./q8b-adreno",
                  "-fdebug-compilation-dir=."]
        flags += ["-Wno-missing-field-initializers", "-Wno-incompatible-sysroot"]
        sources = sorted(smmu.glob("ArmSmmu4K*.c"))
        sources += sorted(firmware.glob("Adreno*.c"))
        sources += [pm4 / "AdrenoPM4.c"]
        sources += [driver / f"NativeAdreno{name}.cpp" for name in COMPONENTS]
        sources += [KITS / name for name in ("RadxaQ8BGmu.c", "RadxaQ8BGmuVotes.c", "RadxaQ8BAdrenoCp.cpp",
                                               "RadxaQ8BAdreno.cpp", "RadxaQ8BAdrenoClient.cpp")]

        def compile_source(source):
            obj = output / (source.stem + ".o")
            compile_kernel(source, obj, flags)
            if os.fsencode(work) in obj.read_bytes():
                raise SystemExit(f"Temporary GPU source path in {obj.name}")
            if source.name == "RadxaQ8BAdrenoClient.cpp":
                late = output / "RadxaQ8BAdrenoClient.late.o"
                run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                     "--globalize-symbol=__GLOBAL__sub_I_RadxaQ8BAdrenoClient.cpp", obj, late])
                return late
            return obj

        with ThreadPoolExecutor(max_workers=6) as pool:
            objects = list(pool.map(compile_source, sources))
        objects.append(firmware_object(output))
        inputs = sources + sorted(driver.glob("*.h")) + sorted(smmu.glob("*.h"))
        inputs += sorted(KITS.glob("RadxaQ8BAdreno*.h")) + sorted(KITS.glob("RadxaQ8BGmu*.h"))
        inputs.append(KITS / "RadxaQ8BScanout.h")
        report = {path.name: sha256(path.read_bytes()).hexdigest() for path in inputs}
        report.update({name: pair[1] for name, pair in adreno_firmware.FIRMWARE.items()})
        (output / "build-report.json").write_text(json.dumps(report, sort_keys=True, indent=2) + "\n")
    print(f"PASS: SC8280XP Adreno 690 ({len(objects)} objects, signed board firmware, 4 KiB GPU pages)")
    return objects
