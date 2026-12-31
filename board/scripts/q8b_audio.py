# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the SC8280XP ADSP, AudioReach and CoreAudio service for the HDMI image."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
import os
from pathlib import Path
import sys

from kernel_target import TRIPLE
from q8b_kernel_abi import DEVICE, KITS, ROOT, compile_kernel, llvm, run, sdk
from q8b_iris import SHENG, THIRD

sys.path.insert(0, str(DEVICE.parent / "scripts/20-kernel"))
import adsp_firmware  # noqa: E402

SMMU = THIRD / "UniXNU/kits/ArmSmmu4K"
IPC = THIRD / "UniXNU-sm8550-common/kits/Sm8550Platform/ipc"


def build_audio():
    image = Path(os.environ["Q8B_DL_DIR"]) / "q8b-audio" / adsp_firmware.NAME
    adsp_firmware.check(image)
    output = ROOT / "build/q8b-audio"
    output.mkdir(parents=True, exist_ok=True)
    # The video archive already includes QcomMdt, QcomRpmh and ShengScm.
    # Use the same headers for their PAS and RPMh ABI.
    sources = [KITS / name for name in ("Q8BAudio.cpp", "Q8BAudioService.cpp", "Q8BAudioDma.cpp",
                                         "Q8BDpAudio.cpp", "Q8BAdsp.cpp", "Q8BAudioReach.cpp")]
    sources.extend(SHENG / name for name in ("QcomSmem.c", "QcomSmp2p.c", "QcomGlink.c", "QcomQmp.c",
                                              "QcomQrtr.c", "ShengGpr.c", "ShengAudioReach.c"))
    flags = [f"-I{path}" for path in (KITS, SHENG, IPC, SMMU)]
    flags.extend(("-Wno-incompatible-sysroot", "-Wno-missing-field-initializers", "-g0",
                  f"-ffile-prefix-map={DEVICE.parent}=.", "-fdebug-compilation-dir=."))

    def compile_source(source):
        obj = output / (source.stem + ".o")
        compile_kernel(source, obj, flags)
        if source.name == "Q8BAudioService.cpp":
            late = output / "Q8BAudioService.late.o"
            run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                 "--globalize-symbol=__GLOBAL__sub_I_Q8BAudioService.cpp", obj, late])
            return late
        return obj

    with ThreadPoolExecutor(max_workers=6) as pool:
        objects = list(pool.map(compile_source, sources))
    source = output / "audio-firmware.S"
    source.write_text(
        ".section __TEXT,__const\n.p2align 4\n.globl _q8b_adsp_firmware\n"
        "_q8b_adsp_firmware:\n.incbin " + json.dumps(str(image)) + "\n"
        ".globl _q8b_adsp_firmware_size\n.p2align 3\n_q8b_adsp_firmware_size:\n"
        f".quad {adsp_firmware.SIZE}\n")
    blob = source.with_suffix(".o")
    run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c", source, "-o", blob])
    objects.append(blob)
    inputs = [*sources, *KITS.glob("Q8B*Audio*.h"), KITS / "ShengAudioAbi.h", KITS / "Q8BVideoDomain.h"]
    inputs.extend(path.with_suffix(".h") for path in sources if path.parent == SHENG)
    inputs.extend([SHENG / "ShengAdsp.h", SHENG / "ShengScm.h", SHENG / "QcomScm.h",
                   SHENG / "QcomMdt.h", SHENG / "QcomRpmh.h",
                   SHENG / "ShengAudioStream.h", SHENG / "ShengAudioOob.h"])
    report = {str(p.relative_to(DEVICE.parent)): sha256(p.read_bytes()).hexdigest() for p in inputs}
    report[adsp_firmware.NAME] = adsp_firmware.SHA256
    (output / "build-report.json").write_text(json.dumps(report, sort_keys=True, indent=2) + "\n")
    print(f"PASS: SC8280XP HDMI audio ({len(objects)} objects, PAS 1 firmware)")
    return objects
