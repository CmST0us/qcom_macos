"""Exercise the A690 driver, command ring and firmware protocol with host peers."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
UPSTREAM = ROOT / "third_party/UniXNU"
PATCHES = ROOT / "board/patches/gpu"
FLAGS = ["-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all"]


def build_and_test(work):
    env = dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"))

    def run(*args, cwd=work):
        subprocess.run(args, cwd=cwd, env=env, check=True, timeout=60)

    def patched(source, name):
        copy = work / name
        copy.mkdir()
        for path in source.iterdir():
            if path.suffix in {".c", ".h", ".cpp", ".inc"}:
                shutil.copyfile(path, copy / path.name)
        run("patch", "-s", "-f", "-F", "0", "-p1", "-i",
            PATCHES / f"radxa-q8b-a690-{name}.patch", cwd=copy)
        return copy

    smmu = patched(UPSTREAM / "kits/ArmSmmu4K", "smmu")
    driver = UPSTREAM / "drivers/Adreno740"
    context = patched(driver, "context")
    pm4 = UPSTREAM / "kits/AdrenoPM4"
    for header in ("IOKit/IOTypes.h", "IOKit/IOReturn.h", "IOKit/IOLib.h",
                   "IOKit/IOBufferMemoryDescriptor.h", "kern/task.h"):
        path = work / header
        path.parent.mkdir(exist_ok=True)
        path.write_text('#include "XnuMemoryFixture.h"\n')

    objects = []
    for part in ("", "Context", "Program", "Streams", "Live"):
        source = smmu / f"ArmSmmu4K{part}.c"
        obj = work / source.with_suffix(".o").name
        run("clang", "-std=c11", *FLAGS, "-c", source, "-o", obj)
        objects.append(obj)

    # The original zero-mask fixture uses positional {slot, sid} initializers.
    run("clang", "-std=c11", *FLAGS, "-Wno-missing-field-initializers",
        smmu / "test_streams.c", *objects, "-o", "streams")
    run(work / "streams")
    run("clang", "-std=c11", *FLAGS, smmu / "test_program.c",
        smmu / "ArmSmmu4KMmio.c", *objects, "-o", "program")
    run(work / "program")

    run("clang", "-std=c11", *FLAGS, "-c", pm4 / "AdrenoPM4.c", "-o", "pm4.o")
    units = ["Memory", "SmmuMemory", "SmmuContext", "Vm", "GmuMemory", "GmuContext", "GpuContext"]
    run("clang++", "-std=c++23", *FLAGS, "-I", work, "-I", driver / "tests",
        "-I", context, "-I", smmu, "-I", pm4, driver / "tests/HostKernelHooks.cpp",
        *(context / f"NativeAdreno{unit}.cpp" for unit in units),
        Path(__file__).resolve().with_suffix(".cpp"), *objects, "pm4.o", "-o", "contexts")
    for page_bytes in (16384, 4096):
        for exids in (0, 1):
            run(work / "contexts", str(page_bytes), str(exids))
    for failure in ("setter", "lost"):
        run(work / "contexts", "16384", "0", failure)

    package = ROOT / "board/package"
    tests = ROOT / "board/scripts"
    firmware = UPSTREAM / "kits/AdrenoFirmware"
    cache = Path(os.environ.get("QCOM_MACOS_DL_DIR") or ROOT / "dl").resolve() / "q8b-adreno"
    run("clang", "-std=c11", *FLAGS, tests / "test_radxa_q8b_gmu.c", package / "RadxaQ8BGmu.c",
        package / "RadxaQ8BGmuVotes.c", *sorted(firmware.glob("Adreno*.c")), "-o", "gmu")
    run(work / "gmu")
    run("patch", "-s", "-f", "-F", "0", "-p1", "-i", PATCHES / "radxa-q8b-a690-ring.patch", cwd=context)
    run("clang++", "-std=c++23", *FLAGS, "-I", work, "-I", driver / "tests",
        "-I", context, "-I", smmu, "-I", pm4, context / "NativeAdrenoRing.cpp",
        context / "NativeAdrenoPreempt.cpp", package / "RadxaQ8BAdrenoCp.cpp",
        tests / "test_radxa_q8b_adreno_cp.cpp", "pm4.o", "-o", "cp")
    run(work / "cp")
    for peer, image in (("gmu", "a660_gmu.bin"), ("cp", "a660_sqe.fw")):
        if (cache / image).is_file():
            run(work / peer, cache / image)


def test_radxa_q8b_adreno_smmu():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-adreno-smmu-") as folder:
        build_and_test(Path(folder).resolve())


if __name__ == "__main__":
    test_radxa_q8b_adreno_smmu()
