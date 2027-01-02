#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the board host against QEMU NVMe with isolated sparse raw images."""

import os
from pathlib import Path
import subprocess
import tempfile


def run_case(binary, sector, size, mdts, scenario, nsid=7):
    with tempfile.TemporaryDirectory(dir=binary.parent) as directory:
        disk = Path(directory) / "ssd.raw"
        serials = {"blank-serial": " " * 20, "invalid-serial": "\x7f" * 20, "tail-serial": " " * 19 + "~"}
        serial = serials.get(scenario, "Q8BTEST")
        exercise_writes = scenario not in ("empty", "multiple", "metadata") and scenario not in serials
        with disk.open("wb") as stream:
            stream.truncate(size)
            if exercise_writes:
                stream.seek(sector)
                stream.write(b"\x31" * sector)
                stream.seek(size - sector)
                stream.write(b"\x72" * sector)
        args = [
            "qemu-system-aarch64", "-machine", "virt,highmem=off", "-cpu", "cortex-a57",
            "-accel", "tcg", "-S", "-nodefaults", "-m", "64M", "-display", "none",
            "-qtest", "stdio", "-qtest-log", os.devnull,
            "-device", f"nvme,id=ctrl,addr=01.0,serial={serial},mdts={mdts}",
        ]
        if scenario != "empty":
            metadata = ",ms=8" if scenario == "metadata" else ""
            args += ["-drive", "if=none,format=raw,file=ssd.raw,id=ssd",
                     "-device", f"nvme-ns,bus=ctrl,drive=ssd,nsid={nsid},logical_block_size={sector},"
                                f"physical_block_size=4096{metadata}"]
        if scenario == "multiple":
            args += ["-drive", "if=none,format=raw,file=null-co://,id=extra",
                     "-device", "nvme-ns,bus=ctrl,drive=extra,nsid=11"]
        env = dict(os.environ, TMPDIR=directory)
        with subprocess.Popen(args, cwd=directory, env=env,
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as vm:
            try:
                subprocess.run([binary, str(sector), str(size), str(mdts), scenario, str(nsid)],
                               cwd=directory, env=env, stdin=vm.stdout, stdout=vm.stdin,
                               timeout=30, check=True)
            finally:
                vm.terminate()
                try:
                    vm.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    vm.kill()
                    vm.wait()

        # Check the backing file independently of the driver's LBA conversion.
        with disk.open("rb") as stream:
            assert stream.read(sector) == bytes(sector)
            if exercise_writes:
                assert stream.read(sector) == b"\x31" * sector
            stream.seek((size // 4096 - 64 - 129 - 1) * 4096)
            assert stream.read(4096) == bytes(4096)
            if exercise_writes:
                for block in range(129):
                    expected = bytes((block + i * 17 + 35) & 255 for i in range(256)) * 16
                    assert stream.read(4096) == expected
            else:
                assert stream.read(129 * 4096) == bytes(129 * 4096)
            assert stream.read(4096) == bytes(4096)
            stream.seek(size - sector)
            assert stream.read() == (b"\x72" * sector if exercise_writes else bytes(sector))
        print(f"PASS qtest {scenario} sector={sector} bytes={size} mdts={mdts} nsid={nsid}", flush=True)


def main():
    source = Path(__file__).resolve().with_suffix(".cpp")
    with tempfile.TemporaryDirectory(prefix="qcom-macos-nvme-") as scratch:
        binary = Path(scratch).resolve() / "host"
        env = dict(os.environ, TMPDIR=str(binary.parent),
                   CLANG_MODULE_CACHE_PATH=str(binary.parent / "modules"))

        def build(*flags, recovery=False):
            if recovery:
                env["CPATH"] = str(source.parents[1] / "package/Recovery")
            else:
                env.pop("CPATH", None)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-O2", "-pthread", *flags, source, "-o", binary], env=env, check=True)
            symbols = subprocess.check_output(["nm", "-g", binary], env=env)
            assert (b"qcom_macos_nvme_recovery_serial" in symbols) == recovery

        build()
        for sector in (512, 4096):
            for scenario in ("timeout", "required-media", "log-cid", "log-timeout", "log-fatal",
                             "log-other-status", "log-slow"):
                run_case(binary, sector, 127_984_992_256, 3, scenario)
            # Exercise CDW11 for each sector size and a partial final 4 KiB unit on 512.
            run_case(binary, sector, (1 << 33) * sector + 3 * sector, 7, "cid")
        for scenario in ("empty", "multiple", "metadata"):
            run_case(binary, 512, 64 << 20, 3, scenario)
        build("-DQCOM_MACOS_BOOT_BENCH=1")
        for sector in (512, 4096):
            for scenario in ("lost-before", "lost-wait", "sn530", "reject", "other", "preconfigured",
                             "shutdown", "shutdown-stalled", "shutdown-lost", "shutdown-budget"):
                run_case(binary, sector, 127_984_992_256, 3, scenario)
        build(recovery=True)
        for scenario in ("blank-serial", "invalid-serial", "tail-serial", "multiple", "metadata"):
            run_case(binary, 512, 64 << 20, 3, scenario, nsid=1)
        for sector in (512, 4096):
            for scenario in ("timeout", "shutdown", "shutdown-budget"):
                run_case(binary, sector, 127_984_992_256, 3, scenario, nsid=1)


if __name__ == "__main__":
    main()
