# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the SC8280XP ADSP with the board-selected GLINK and AudioReach clients."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import sys

from kernel_target import TRIPLE
from qcom_macos_kernel_abi import DEVICE, KITS, ROOT, compile_kernel, llvm, run, sdk
from radxa_q8b_iris import SHENG, THIRD

sys.path.insert(0, str(DEVICE.parent / "scripts/20-kernel"))
import adsp_firmware  # noqa: E402

SMMU = THIRD / "UniXNU/kits/ArmSmmu4K"
IPC = THIRD / "UniXNU-sm8550-common/kits/Sm8550Platform/ipc"


def build_adsp(defines, *, audio, typec, video, adreno):
    image = Path(os.environ["QCOM_MACOS_DL_DIR"]) / "q8b-audio" / adsp_firmware.NAME
    adsp_firmware.check(image)
    output = ROOT / "build/radxa-q8b-audio"
    output.mkdir(parents=True, exist_ok=True)
    sources = [KITS / "RadxaQ8BAdsp.cpp"]
    sources.extend(SHENG / name for name in ("QcomSmem.c", "QcomSmp2p.c", "QcomGlink.c", "QcomQmp.c",
                                              "QcomQrtr.c"))
    if typec:
        sources.append(KITS / "RadxaQ8BTypeCPolicy.cpp")
    if audio:
        sources.extend(KITS / name for name in ("RadxaQ8BAudio.cpp", "RadxaQ8BAudioService.cpp",
                                                 "RadxaQ8BAudioDma.cpp", "RadxaQ8BDpAudio.cpp",
                                                 "RadxaQ8BAudioReach.cpp"))
        sources.extend((SHENG / "ShengGpr.c", SHENG / "ShengAudioReach.c"))
        if not adreno:
            sources.extend(sorted(SMMU.glob("ArmSmmu4K*.c")))
    # Link the shared platform drivers exactly once, even without Iris.
    if not video:
        sources.extend((IPC / "QcomMdt.c", IPC / "QcomRpmh.c", SHENG / "ShengScm.c"))
    flags = list(defines)
    flags.extend(f"-I{path}" for path in (KITS, SHENG, IPC, SMMU))
    flags.extend(("-Wno-incompatible-sysroot", "-Wno-missing-field-initializers", "-g0",
                  f"-ffile-prefix-map={DEVICE.parent}=.", "-fdebug-compilation-dir=."))

    def compile_source(source):
        obj = output / (source.stem + ".o")
        compile_kernel(source, obj, flags)
        if source.name == "RadxaQ8BAudioService.cpp":
            late = output / "RadxaQ8BAudioService.late.o"
            run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                 "--globalize-symbol=__GLOBAL__sub_I_RadxaQ8BAudioService.cpp", obj, late])
            return late
        return obj

    with ThreadPoolExecutor(max_workers=6) as pool:
        objects = list(pool.map(compile_source, sources))
    source = output / "audio-firmware.S"
    source.write_text(
        ".section __TEXT,__const\n.p2align 4\n.globl _radxa_q8b_adsp_firmware\n"
        "_radxa_q8b_adsp_firmware:\n.incbin " + json.dumps(str(image)) + "\n"
        ".globl _radxa_q8b_adsp_firmware_size\n.p2align 3\n_radxa_q8b_adsp_firmware_size:\n"
        f".quad {adsp_firmware.SIZE}\n")
    blob = source.with_suffix(".o")
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c", source, "-o", blob])
    objects.append(blob)
    inputs = [*sources, *KITS.glob("RadxaQ8B*Audio*.h"), KITS / "ShengAudioAbi.h", KITS / "RadxaQ8BVideoDomain.h"]
    inputs.extend(path.with_suffix(".h") for path in sources if path.parent == SHENG)
    inputs.extend([SHENG / "ShengAdsp.h", SHENG / "ShengScm.h", SHENG / "QcomScm.h",
                   SHENG / "QcomMdt.h", SHENG / "QcomRpmh.h",
                   SHENG / "ShengAudioStream.h", SHENG / "ShengAudioOob.h"])
    if typec:
        inputs.append(KITS / "RadxaQ8BTypeCPolicy.h")
    report = {str(p.relative_to(DEVICE.parent)): sha256(p.read_bytes()).hexdigest() for p in inputs}
    report[adsp_firmware.NAME] = adsp_firmware.SHA256
    (output / "build-report.json").write_text(json.dumps(report, sort_keys=True, indent=2) + "\n")
    print(f"PASS: SC8280XP ADSP (Type-C={typec}, audio={audio}, {len(objects)} objects, PAS 1 firmware)")
    return objects
