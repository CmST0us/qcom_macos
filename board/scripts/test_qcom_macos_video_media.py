# SPDX-License-Identifier: GPL-2.0-only
"""Run the Q8B media device against the pinned HFI, session and buffer code offline."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

from radxa_q8b_iris import DEFINES, IRIS, LINUX, MEDIA_CXX_FLAGS, prepare


def test_qcom_macos_video_media():
    with tempfile.TemporaryDirectory(prefix="qcom-macos-video-media-") as directory:
        work = Path(directory).resolve()
        env = dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"))

        def run(*args):
            subprocess.run(args, check=True, cwd=work, env=env, timeout=60)

        prepare(work)
        # Match the VT replay. The minimal Linux build image ships clang without compiler-rt.
        sanitize = ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"] if sys.platform == "darwin" else []
        flags = ["-O1", "-Wall", "-Werror", *sanitize, *DEFINES, "-Ikernel", "-I", IRIS / "tests/kernel-stub",
                 "-Iinclude", "-Ishim", "-I", LINUX]
        objects = []
        for source in (LINUX / "iris_vpu_buffer.c", Path("src/IrisBuffers.c"),
                       Path("src/IrisHfi.c"), Path("src/IrisSession.c")):
            obj = source.stem + ".o"
            run("clang", "-std=gnu11", *flags, "-c", source, "-o", obj)
            objects.append(obj)
        cxx = ["clang++", "-std=gnu++20", "-Wextra", "-Wno-unused-parameter", *flags]
        run(*cxx, *MEDIA_CXX_FLAGS, "-c", "kernel/IrisMedia.cpp", "-o", "IrisMedia.o")
        run(*cxx, Path(__file__).resolve().with_suffix(".cpp"), "IrisMedia.o", *objects, "-o", "media")
        run(work / "media")


if __name__ == "__main__":
    test_qcom_macos_video_media()
