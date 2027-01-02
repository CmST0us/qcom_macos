#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the Q8B PCIe2a and NVMe transport with the selected XNU ABI."""
from pathlib import Path
import os
import tempfile

from qcom_macos_kernel_abi import ROOT, KITS, compile_cpp, run
from kernel_target import check_object


output = ROOT / "build/radxa-q8b-nvme"
output.mkdir(parents=True, exist_ok=True)
flags = ["-g0"]
if os.getenv("QCOM_MACOS_BOOT_BENCH") == "1":
    flags.append("-DQCOM_MACOS_BOOT_BENCH=1")
if os.getenv("QCOM_MACOS_RECOVERY_BUILD") == "1":
    flags.append("-DQCOM_MACOS_RECOVERY_BUILD=1")
with tempfile.TemporaryDirectory(dir=output) as directory:
    objects = []
    for name in ("RadxaQ8BNvmePcie", "QcomMacosNvmeHost"):
        obj = Path(directory) / (name + ".o")
        compile_cpp(KITS / (name + ".cpp"), obj, flags)
        check_object(obj.read_bytes(), obj.name)
        objects.append(obj)
    archive = Path(directory) / "libRadxaQ8BNvme.a"
    run(["xcrun", "ar", "rcs", archive, *objects])
    archive.replace(output / archive.name)
print(f"PASS: built {output / archive.name}")
