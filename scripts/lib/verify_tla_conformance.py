#!/usr/bin/env python3
"""Run TLC exhaustive checks on specs/tla/*.tla and verify static conformance with code/scripts/configs."""
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SPECS_DIR = REPO_ROOT / "specs" / "tla"
SPECS = ("UfsPartitionSafety", "UfsOwnershipHandoff", "BootPipelineLifecycle")


def find_tla2tools() -> Path | None:
    candidates = [
        os.environ.get("TLA2TOOLS_JAR", ""),
        str(Path.home() / ".local/share/tla/tla2tools.jar"),
        "/opt/homebrew/share/tla/tla2tools.jar",
        "/opt/tla/tla2tools.jar",
        str(REPO_ROOT / "tools/tla2tools.jar"),
    ]
    for c in candidates:
        if c and Path(c).is_file():
            return Path(c)
    return None


def run_tlc_specs() -> list[str]:
    errors = []
    jar = find_tla2tools()
    tlc_bin = shutil.which("tlc")
    if not jar and not tlc_bin:
        return ["未找到 tla2tools.jar 或 tlc；可设置 TLA2TOOLS_JAR 或放到 ~/.local/share/tla/tla2tools.jar"]

    with tempfile.TemporaryDirectory(prefix="q8b-tlc-") as tmp:
        for spec in SPECS:
            tla = SPECS_DIR / f"{spec}.tla"
            cfg = SPECS_DIR / f"{spec}.cfg"
            if not tla.is_file() or not cfg.is_file():
                errors.append(f"缺少规约文件: {tla} 或 {cfg}")
                continue
            metadir = str(Path(tmp) / spec)
            if jar:
                cmd = ["java", "-XX:+UseParallelGC", "-cp", str(jar), "tlc2.TLC", "-cleanup", "-deadlock", "-workers", "2", "-metadir", metadir, "-config", str(cfg), str(tla)]
            else:
                cmd = [tlc_bin, "-cleanup", "-deadlock", "-workers", "2", "-metadir", metadir, "-config", str(cfg), str(tla)]
            res = subprocess.run(cmd, capture_output=True, text=True)
            out = res.stdout + "\n" + res.stderr
            if res.returncode != 0 or "Model checking completed. No error has been found." not in out:
                errors.append(f"TLC FAIL ({spec}, rc={res.returncode}):\n{out[-2000:]}")
            else:
                m = re.search(r"(\d+ states generated, \d+ distinct states found.*)", out)
                summary = m.group(1) if m else "PASS"
                print(f"[tla] PASS {spec}: {summary}")
    return errors


def check_static_conformance() -> list[str]:
    errs = []

    def must(cond: bool, msg: str):
        if not cond:
            errs.append(f"CONFORMANCE FAIL: {msg}")
        else:
            print(f"[tla-check] PASS {msg}")

    standalone_cfg = (REPO_ROOT / "configs/q8b_macos27_edl_standalone_defconfig").read_text(encoding="utf-8")
    must("Q8B_EFI_FIRST_LBA=256" in standalone_cfg and "Q8B_EFI_LAST_LBA=131327" in standalone_cfg,
         "standalone defconfig efi LBA == 256..131327 (512 MiB)")
    must("Q8B_ESP_SIZE_MIB=512" in standalone_cfg, "standalone defconfig ESP == 512 MiB")
    must("Q8B_USERDATA_FIRST_LBA=131328" in standalone_cfg and "Q8B_USERDATA_LAST_LBA=31246079" in standalone_cfg,
         "standalone defconfig userdata LBA == 131328..31246079")

    dualboot_cfg = (REPO_ROOT / "configs/q8b_macos27_dualboot_dev_defconfig").read_text(encoding="utf-8")
    must("Q8B_USERDATA_FIRST_LBA=23658752" in dualboot_cfg and "Q8B_USERDATA_BLOCKS=7587328" in dualboot_cfg,
         "dualboot defconfig userdata LBA == 23658752..31246079 (7587328 blocks)")

    q8b_start = (REPO_ROOT / "firmware/loader/q8b_start.c").read_text(encoding="utf-8")
    must("AUTO_BOOT.FLAG" in q8b_start and "STANDALONE_AUTO" in q8b_start, "q8b_start.c supports persistent AUTO_BOOT.FLAG")
    must("BOOT_XNU.FLAG" in q8b_start and "ONE_SHOT" in q8b_start, "q8b_start.c supports one-shot BOOT_XNU.FLAG")

    mk_edl = (REPO_ROOT / "scripts/lib/mk_edl_bundle.py").read_text(encoding="utf-8")
    must('physical_partition_number="0"' in mk_edl and 'physical_partition_number="1"' not in mk_edl,
         "mk_edl_bundle.py targets physical_partition_number=\"0\" ONLY")
    must('SECTOR_SIZE_IN_BYTES="{sector}"' in mk_edl and "Q8B_SECTOR_SIZE" in mk_edl,
         "mk_edl_bundle.py honors 4096-byte UFS sector size")

    dockerfile = (REPO_ROOT / "docker/Dockerfile").read_text(encoding="utf-8")
    must("AS sdk-lite" in dockerfile and "AS full-xnu" in dockerfile, "docker/Dockerfile defines sdk-lite and full-xnu stages")

    envsetup = (REPO_ROOT / "envsetup.sh").read_text(encoding="utf-8")
    must(all(fn in envsetup for fn in ("q8b_lunch", "q8b_make", "q8b_flash")),
         "envsetup.sh provides q8b_lunch, q8b_make, q8b_flash")

    ufs_log = (REPO_ROOT / "board/scripts/q8b_ufs_log.c").read_text(encoding="utf-8")
    must(bool(re.search(r"#define\s+Q8B_LBA_HDR\s+16U", ufs_log)), "q8b_ufs_log.c Q8B_LBA_HDR == 16U")
    must(bool(re.search(r"#define\s+Q8B_LBA_LOG_END\s+255U", ufs_log)), "q8b_ufs_log.c Q8B_LBA_LOG_END == 255U")
    must("q8b_ufs_log_panic_dump" in ufs_log, "q8b_ufs_log.c defines q8b_ufs_log_panic_dump")

    native_ufs = (REPO_ROOT / "board/drivers/ShengUfs/NativeUfs.cpp").read_text(encoding="utf-8")
    smmu_hdr = (REPO_ROOT / "board/drivers/ShengUfs/SmmuTakeover.h").read_text(encoding="utf-8")
    must("mapPhys (0x15000000ULL, 0x100000, keep)" in native_ufs, "NativeUfs.cpp maps 1 MiB SMMU window")
    must("smmuBypassStream (0xe0," in native_ufs, "NativeUfs.cpp uses SC8280XP UFS SID 0xe0")
    must("0xd0000)" not in smmu_hdr and "0xd0000U" not in native_ufs and "0xd0000," not in native_ufs,
         "No remaining 0xd0000 SMMU span cap in ShengUfs")
    must("(p.pages + banks) * 4096 > 0x100000" in smmu_hdr, "SmmuTakeover.h uses 0x100000 SMMU bound")

    boot_reset = (REPO_ROOT / "board/package/BootReset.c").read_text(encoding="utf-8")
    panic_block_idx = boot_reset.find("case kPEPanicRestartCPU:")
    panic_block = boot_reset[panic_block_idx:] if panic_block_idx >= 0 else ""
    idx_flush = panic_block.find("boot_log_panic_flush();")
    idx_dump = panic_block.find("q8b_ufs_log_panic_dump(")
    idx_reset = panic_block.find("PsciSystemReset", max(0, idx_dump))
    must(0 <= idx_flush < idx_dump < idx_reset, "BootReset.c orders boot_log_panic_flush -> q8b_ufs_log_panic_dump -> PsciSystemReset")
    must("EfiResetWarm" not in boot_reset, "BootReset.c does not reference EfiResetWarm")

    common_sh = (REPO_ROOT / "scripts/lib/common.sh").read_text(encoding="utf-8")
    must("native-ufs-coherent=0" in common_sh, "common.sh enforces native-ufs-coherent=0")
    must("window-auto=0" in common_sh, "common.sh enforces window-auto=0")
    code_lines = "\n".join(line for line in common_sh.splitlines() if not line.lstrip().startswith("#"))
    must("armcpu-spi-ipi=1" not in code_lines, "common.sh never emits armcpu-spi-ipi=1")

    flash_esp = (REPO_ROOT / "scripts/40-deploy/flash-esp.sh").read_text(encoding="utf-8")
    must("losetup -f --show --sector-size 512" in flash_esp, "flash-esp.sh mounts ESP with --sector-size 512")
    must("losetup -d" in flash_esp, "flash-esp.sh detaches loop device")

    boot_once = (REPO_ROOT / "scripts/40-deploy/boot-once.sh").read_text(encoding="utf-8")
    must("efibootmgr -n" in boot_once, "boot-once.sh uses volatile efibootmgr -n")
    boot_once_code = "\n".join(line for line in boot_once.splitlines() if not line.lstrip().startswith("#"))
    must("efibootmgr -o" not in boot_once_code, "boot-once.sh never modifies BootOrder (-o)")

    flash_ud = (REPO_ROOT / "scripts/40-deploy/flash-userdata.sh").read_text(encoding="utf-8")
    must("sda-gpt-orig.bin" in flash_ud and "sda1-efi-orig.img.gz" in flash_ud, "flash-userdata.sh checks backups before writing")
    must("Q8B_USERDATA_BLOCKS" in flash_ud and "Q8B_USERDATA_BLOCKS=7587328" in common_sh and "userdata" in flash_ud,
         "flash-userdata.sh verifies sda3 userdata and 7587328 4K blocks")

    return errs


def main() -> int:
    errs = run_tlc_specs()
    errs.extend(check_static_conformance())
    if errs:
        for e in errs:
            print(e, file=sys.stderr)
        return 1
    print("[tla] ALL TLA+ MODELS AND STATIC CONFORMANCE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
