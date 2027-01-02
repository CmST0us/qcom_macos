# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host IOKit, SMMU and fence peers for the Q8B client in an isolated build."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
UNIXNU = ROOT / "third_party/UniXNU"
PATCHES = ROOT / "board/patches/gpu"
FLAGS = ("-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
         "-fno-sanitize-recover=all")


def build_and_test(work):
    env = dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"))

    def run(*args, cwd=work):
        subprocess.run(args, cwd=cwd, env=env, check=True, timeout=60)

    def stage(source, *patches):
        copy = work / source.name
        copy.mkdir()
        for item in source.iterdir():
            if item.suffix in (".cpp", ".c", ".inc", ".h"):
                shutil.copyfile(item, copy / item.name)
        for name in patches:
            run("patch", "-f", "-s", "-F", "0", "-p1", "-i",
                PATCHES / f"radxa-q8b-a690-{name}.patch", cwd=copy)
        return copy

    tests = UNIXNU / "drivers/Adreno740/tests"
    driver = stage(tests.parent, "context", "ring", "client")
    smmu = stage(UNIXNU / "kits/ArmSmmu4K", "smmu")
    pm4 = UNIXNU / "kits/AdrenoPM4"
    for header in ("IOKit/IOLib.h", "IOKit/IOTypes.h", "IOKit/IOReturn.h",
                   "IOKit/IOBufferMemoryDescriptor.h", "kern/task.h", "sys/resource_private.h"):
        shim = work / header
        shim.parent.mkdir(exist_ok=True)
        shim.write_text('#include "XnuMemoryFixture.h"\n')

    sources = [smmu / f"ArmSmmu4K{part}.c" for part in ("", "Context", "Program", "Streams", "Live")]
    sources.append(pm4 / "AdrenoPM4.c")
    units = ("Memory", "SmmuMemory", "SmmuContext", "Vm", "GpuContext", "Ring", "Preempt",
             "Submit", "Timer", "UserClient")
    sources += [driver / f"NativeAdreno{unit}.cpp" for unit in units]
    sources += [tests / "HostKernelHooks.cpp", Path(__file__).with_suffix(".cpp").resolve()]
    objects = []
    for source in sources:
        obj = work / (source.stem + ".o")
        compiler = ("clang", "-std=c11") if source.suffix == ".c" else ("clang++", "-std=c++23")
        run(*compiler, *FLAGS, "-I", work, "-I", tests, "-I", driver, "-I", smmu,
            "-I", pm4, "-c", source, "-o", obj)
        objects.append(obj)
    run("clang++", *FLAGS, *objects, "-o", work / "clients")
    for mode in ("3", "4"):
        run(work / "clients", mode)
    for scenario in ("idle", "pending", "gate", "fence", "busy", "fault", "offline", "pointer", "gx", "vm",
                     "gmu-failed", "gmu-skipped"):
        run(work / "clients", "3" if scenario == "pending" else "4", scenario)
    for scenario in ("stop-open", "stop-close", "stop-submit", "stop-issued", "stop-collect",
                     "scan-probe", "scan", "scan-vblank", "scan-failed", "scan-leased", "scan-stop"):
        run(work / "clients", "4", scenario)


def test_radxa_q8b_adreno_client():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-adreno-client-") as folder:
        build_and_test(Path(folder).resolve())


if __name__ == "__main__":
    test_radxa_q8b_adreno_client()
