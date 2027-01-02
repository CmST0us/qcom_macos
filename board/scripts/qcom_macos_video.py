# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compile the SC8280XP video platform, Iris Gen2 and the VideoToolbox transport."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import sys
import tempfile

from kernel_target import TRIPLE
from radxa_q8b_iris import DEFINES, IRIS, LINUX, MEDIA_CXX_FLAGS, SHENG, THIRD, prepare
from qcom_macos_kernel_abi import DEVICE, KITS, ROOT, compile_kernel, llvm, run, sdk

sys.path.insert(0, str(DEVICE.parent / "scripts/20-kernel"))
import iris_firmware  # noqa: E402

IPC = THIRD / "UniXNU-sm8550-common/kits/Sm8550Platform/ipc"
SMMU = THIRD / "UniXNU/kits/ArmSmmu4K"


def firmware_object(output):
    image = Path(os.environ["RADXA_Q8B_VIDEO_FIRMWARE"]) / iris_firmware.NAME
    iris_firmware.check(image)
    source = output / "q8b-vpu.S"
    # The collection has < 512 KiB left in __DATA_CONST. Native prelink
    # places the read-only __TEXT constants in its expandable __NATIVE_RODATA.
    source.write_text(
        ".section __TEXT,__const\n.p2align 4\n.globl _radxa_q8b_iris_firmware\n"
        "_radxa_q8b_iris_firmware:\n.incbin " + json.dumps(str(image)) + "\n"
        ".globl _radxa_q8b_iris_firmware_size\n.p2align 3\n_radxa_q8b_iris_firmware_size:\n"
        f".quad {iris_firmware.SIZE}\n")
    obj = source.with_suffix(".o")
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c", source, "-o", obj])
    return obj


def build_video():
    output = ROOT / "build/radxa-q8b-video"
    output.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        work = Path(scratch)
        prepare(work)
        includes = [work / d for d in ("include", "src", "shim", "kernel")]
        includes.extend((LINUX, SMMU, KITS, IPC, SHENG))
        flags = list(DEFINES)
        flags.extend(f"-I{path}" for path in includes)
        flags += [f"-ffile-prefix-map={DEVICE.parent}=.", f"-ffile-prefix-map={work}=./q8b-video",
                  "-fdebug-compilation-dir=.", *MEDIA_CXX_FLAGS, "-Wno-incompatible-sysroot"]
        # ArmSmmu4K is linked once by the Adreno build.
        sources = sorted((work / "src").glob("*.c"))
        sources += [LINUX / "iris_vpu_buffer.c", IPC / "QcomMdt.c", IPC / "QcomRpmh.c",
                    SHENG / "ShengScm.c", work / "VideoProbe.cpp"]
        sources += sorted((work / "kernel").glob("*.cpp"))

        def compile_source(source):
            obj = output / (source.stem + ".o")
            # Linux buffer macros use nested max() and signed/unsigned V4L2 fields.
            compat = []
            if source.name in ("IrisBuffers.c", "iris_vpu_buffer.c"):
                compat = ["-Wno-shadow", "-Wno-sign-conversion", "-Wno-shorten-64-to-32"]
            compile_kernel(source, obj, [*flags, *compat])
            if source.name == "VtParavirt.cpp":
                late = output / "VtParavirt.late.o"
                run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                     "--globalize-symbol=__GLOBAL__sub_I_VtParavirt.cpp", obj, late])
                return late
            return obj

        with ThreadPoolExecutor(max_workers=6) as pool:
            objects = list(pool.map(compile_source, sources))
        objects.append(firmware_object(output))
        inputs = sources + list(work.rglob("*.h")) + list(KITS.glob("QcomMacosVideo*.h"))
        inputs += [SHENG / "QcomScm.h", SHENG / "ShengScm.h", IPC / "QcomMdt.h", IPC / "QcomRpmh.h",
                   IRIS / "tools/source-lock.json", *LINUX.glob("*.h"), *SMMU.glob("ArmSmmu4K*.h")]
        report = {str(path.relative_to(work if path.is_relative_to(work) else DEVICE.parent)):
                  sha256(path.read_bytes()).hexdigest() for path in inputs}
        report[iris_firmware.NAME] = iris_firmware.SHA256
        (output / "build-report.json").write_text(json.dumps(report, sort_keys=True, indent=2) + "\n")
    print(f"PASS: SC8280XP Iris Gen2 ({len(objects)} objects, PAS 9 firmware, VideoToolbox)")
    return objects
