# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Stage the same pinned SC8280XP sources for XNU and both offline replays."""
import json
from pathlib import Path
import shutil
import subprocess
import sys

# UniXNU also stages these scripts under tree/scripts. Resolve the original
# device checkout even when the kernel build imports a staged copy.
BOARD = (sys.modules["qcom_macos_kernel_abi"].DEVICE if "qcom_macos_kernel_abi" in sys.modules
         else Path(__file__).resolve().parents[1])
ROOT = BOARD.parent
THIRD = ROOT / "third_party"
IRIS = THIRD / "QcomIris"
SHENG = THIRD / "UniXNU-sheng/package"
LINUX = IRIS / "deps/linux/drivers/media/platform/qcom/iris"
PATCHES = BOARD / "patches/video"
DEFINES = ("-DQCOM_IRIS_ENABLE_ENCODER=1", "-DQCOM_IRIS_HEAP_TABLES=1")
# As in the XNU build, IrisMedia's designated buffer queries value-initialize
# codec-specific fields that do not apply to the current direction.
MEDIA_CXX_FLAGS = ("-Wno-missing-field-initializers",)


def prepare(work):
    pins = json.loads((THIRD / "pins.json").read_text())
    versions = {repo["name"]: repo["commit"] for repo in pins["repositories"]}
    for name in ("QcomIris", "UniXNU-sm8550-common", "UniXNU-sheng"):
        actual = subprocess.check_output(["git", "-C", THIRD / name, "rev-parse", "HEAD"], text=True)
        if actual.strip() != versions[name]:
            raise SystemExit(f"Wrong video component revision {name}")
    subprocess.run([sys.executable, "-B", IRIS / "tools/fetch-sources.py", "--offline"], check=True)
    for name in ("src", "include", "shim", "kernel"):
        shutil.copytree(IRIS / name, work / name)
    shutil.copyfile(SHENG / "VideoProbe.cpp", work / "VideoProbe.cpp")
    for patch in sorted(PATCHES.glob("*.patch")):
        subprocess.run(["patch", "-s", "-f", "-F", "0", "-p1", "-i", patch], cwd=work, check=True)
