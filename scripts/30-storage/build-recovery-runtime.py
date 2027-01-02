#!/usr/bin/env python3
"""Assemble the RAM-only recovery payload and its separately signed provisioning job."""
from __future__ import annotations

import argparse
from bisect import bisect_right
import hashlib
import json
from pathlib import Path
import plistlib
import runpy
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "scripts/lib"))
import apfs_partition as apfs
from apfs_seed_layout import BLOCKS, PAGE, ZERO, packed_ramdisk
from artifact_publish import media_writer, publication, write_receipt
from recovery_media import RUNTIME_FILES
from stage_payload import (BOARD_DIR, UNIXNU_DIR, UNIXNU_WORK, config, devicetree, memory_map_keys,
                           seed_volume_uuid, sha256_file, validate_adreno_inputs, validate_install_seed)
from resident_package_policy import ADRENO_MEMORY_MIB, validate_original_trust, validate_sidecars


LABEL = "org.unixnu.QcomMacos.recovery"
PROGRAM = "Library/PrivilegedHelperTools/qcom_macos_recovery_data"
TOOLS = UNIXNU_DIR / "scripts"
BASE = ROOT / "build/data-boot/runtime"
RECOVERY = ROOT / "build/recovery"


def verify_seed(blob):
    """The RAM workspace must never carry a commissioning account."""
    validate_install_seed(blob)
    logical, extents = packed_ramdisk.regions(blob)
    if logical != BLOCKS * PAGE:
        raise ValueError("Recovery RAM disk does not match the RamBlock logical window")
    starts = [base for base, _ in extents]

    def read(addr):
        if not 0 <= addr < BLOCKS:
            raise ValueError("APFS RAM read outside disk")
        pos = addr * PAGE
        item = bisect_right(starts, pos) - 1
        if item < 0:
            return ZERO
        base, data = extents[item]
        offset = pos - base
        return bytes(data[offset:offset + PAGE]) if offset < len(data) else ZERO

    apfs._check_template(read, apfs._template_records(read, BLOCKS))
    return seed_volume_uuid(blob)


def prepare_boot_files(out, seed):
    tree = RECOVERY / "unixnu"
    work = tree / UNIXNU_WORK.relative_to(UNIXNU_DIR / "out")
    kernel = work / "kernel/kernel.macho"
    policies = work / "tree/build/sheng-source-storage/root-policies.bin"
    validate_adreno_inputs(tree, {"kernel.macho": {"sha256": sha256_file(kernel)},
                                  "kernel.macho.vroot": {"sha256": sha256_file(policies)}})
    if seed.is_symlink() or not seed.is_file() or seed.stat().st_size > 256 << 20:
        raise ValueError("Invalid Recovery RAM workspace")
    shutil.copyfile(seed, out / "SEED.DBR")
    uuid = verify_seed((out / "SEED.DBR").read_bytes())
    binary = kernel.read_bytes()
    for required in (uuid.encode(), b"Q8BRecoveryInitialize", b"Q8BRecoveryComplete", b"q8b-recovery",
                     b"writable RAM Data online", b"[q8b-nvme-pcie]"):
        if required not in binary:
            raise ValueError(f"Wrong Recovery kernel, missing {required!r}")
    (out / "KERNEL.BIN").write_bytes(binary)
    shutil.copyfile(policies, out / "ROOT.BIN")
    shutil.copyfile(ROOT / "build/firmware/DarwinBoot.efi", out / "DARWIN.EFI")
    ctx = config.Context(SimpleNamespace(command="payload", config=None, device=str(BOARD_DIR),
                                         out=str(tree), target=None, jobs=None, os=None,
                                         local_module=None, local=None))
    ctx.board["payload"]["adt"]["owned_memory_size"] = hex(ADRENO_MEMORY_MIB << 20)
    adt = devicetree.generate(devicetree.compile_hardware(ctx), ctx.board, unique_chip_id="00000001",
                              data=True, trust=True, addon=True, root_policies=True)
    if memory_map_keys(adt, ADRENO_MEMORY_MIB, native=True, legacy=True) != {
            "PackedRAMDisk", "RootPolicies", "GpuAddon", "TrustCache"}:
        raise ValueError("Unexpected Recovery handoff map")
    (out / "TREE.ADT").write_bytes(adt)
    return uuid


def prepare_service(work, out):
    graphics = runpy.run_path(str(Path(__file__).with_name("build-graphics-runtime.py")))
    helper = graphics["diagnostic_program"](work, LABEL, PROGRAM, "qcom_macos_recovery_data.c",
                                           ("-framework", "IOKit", "-framework", "CoreFoundation"),
                                           standard="c11")
    jobs = work / "jobs"
    jobs.mkdir()
    job = dict(Label=LABEL, ProgramArguments=["/" + PROGRAM, "--startup"],
               RunAtLoad=True, KeepAlive=False, LaunchOnlyOnce=True, ProcessType="Interactive",
               StandardOutPath="/dev/console", StandardErrorPath="/dev/console")
    (jobs / (LABEL + ".plist")).write_bytes(plistlib.dumps(job))
    trust = BASE / "kernel.macho.trustcache"
    base = BASE / "kernel.macho.gpuaddon"
    validate_sidecars(base.read_bytes(), trust.read_bytes())
    subprocess.run([sys.executable, TOOLS / "addon-add-dir.py", base, out / "ADDON.BIN",
                    "Library/LaunchDaemons", jobs, "Library/PrivilegedHelperTools", work / "helpers"], check=True)
    subprocess.run([sys.executable, TOOLS / "trust-append-module.py", trust, out / "TRUST.BIN", helper], check=True)
    signed = (out / "TRUST.BIN").read_bytes()
    if bytes.fromhex(helper) not in signed:
        raise ValueError("Missing Recovery helper signature")
    validate_original_trust(signed, sha256_file(BASE / "original.trustcache"))
    return helper


def build(seed):
    target = RECOVERY / "runtime"
    if target.is_symlink():
        raise ValueError("Refusing redirected Recovery payload directory")
    with media_writer(target), publication(target, commit_last=("runtime.json",)) as staged:
        uuid = prepare_boot_files(staged, seed)
        with tempfile.TemporaryDirectory(prefix=".job-", dir=staged) as work:
            helper = prepare_service(Path(work), staged)
        files = {name: {"bytes": (staged / name).stat().st_size, "sha256": sha256_file(staged / name)}
                 for name in RUNTIME_FILES}
        metadata = dict(format="q8b-recovery-runtime-v1", board="Radxa Dragon Q8B", system_build="26C5035r",
                        workspace_uuid=uuid, template_sha256=apfs.TEMPLATE_DIGEST, helper_cdhash=helper, files=files)
        write_receipt(staged / "runtime.json", json.dumps(metadata, sort_keys=True, indent=2) + "\n")
    print(f"[Recovery] verified RAM workspace {uuid}, provisioning helper {helper}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--seed", type=Path, required=True)
    build(parser.parse_args().seed)
