#!/usr/bin/env python3
"""Run TLC exhaustive checks on specs/tla/*.tla and verify static conformance with code/scripts/configs."""
from __future__ import annotations

import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[2]
SPECS_DIR = REPO_ROOT / "specs" / "tla"
SPECS = (
    "UfsPartitionSafety",
    "UfsOwnershipHandoff",
    "BootPipelineLifecycle",
    "FastbootProtocol",
    "UsbFastbootLifecycle",
    "FastbootBootLifecycle",
    "M3bDataBoot",
    "M4Display",
    "M4RamTrial",
    "M4Console",
    "M4BenchCycle",
    "M4Snapshot",
    "M5Adreno",
    "M5Dpu",
    "M5VBlank",
    "M6Radio",
    "M6Lan",
    "M7Video",
)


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


def run_tlc_specs(specs: tuple[str, ...] | None = None) -> list[str]:
    errors = []
    if specs is None:
        specs = SPECS
    jar = find_tla2tools()
    if jar:
        tlc = ["java", "-XX:+UseParallelGC", "-cp", str(jar.resolve()), "tlc2.TLC"]
    elif tlc_bin := shutil.which("tlc"):
        tlc = [os.path.abspath(tlc_bin)]
    else:
        return ["未找到 tla2tools.jar 或 tlc；可设置 TLA2TOOLS_JAR 或放到 ~/.local/share/tla/tla2tools.jar"]

    for spec in specs:
        tla = SPECS_DIR / f"{spec}.tla"
        cfg = SPECS_DIR / f"{spec}.cfg"
        if not tla.is_file() or not cfg.is_file():
            errors.append(f"缺少规约文件: {tla} 或 {cfg}")
            continue
        # TLC also writes counterexamples beside the module, outside -metadir.
        # Give each run its own sources and cwd. TLC checks deadlocks by default.
        with tempfile.TemporaryDirectory(prefix=f"q8b-tlc-{spec}-") as tmp:
            shutil.copy(tla, tmp)
            shutil.copy(cfg, tmp)
            cmd = [*tlc, "-workers", "2", "-config", cfg.name, tla.name]
            res = subprocess.run(cmd, cwd=tmp, capture_output=True, text=True)
        out = res.stdout + "\n" + res.stderr
        if res.returncode != 0 or "Model checking completed. No error has been found." not in out:
            # The property name precedes the trace, which can span many states.
            errors.append(f"TLC FAIL ({spec}, rc={res.returncode}):\n{out.strip()}")
        else:
            m = re.search(r"(\d+ states generated, \d+ distinct states found.*)", out)
            summary = m.group(1) if m else "PASS"
            print(f"[tla] PASS {spec}: {summary}")
    return errors


def source_order_checker(model: str, root: Path, errors: list[str]):
    """Check source order only. Device responses and successful shutdown need trial evidence."""
    def ordered(path: str, *markers: str):
        try:
            source = (root / path).read_text(encoding="utf-8")
        except OSError as error:
            errors.append(f"CONFORMANCE FAIL: {model} {path}: {error.strerror}")
            return
        if path.endswith(".patch"):
            # Removed lines cannot witness a check in the patched driver.
            source = "\n".join(line[1:] for line in source.splitlines() if line.startswith(("+", " ")))
        for marker in markers:
            _, found, source = source.partition(marker)
            if not found:
                errors.append(f"CONFORMANCE FAIL: {model} {path} missing or out of order: {marker}")
                return

    return ordered


def check_radio_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("M6Radio", REPO_ROOT / "board", errors)
    ordered("patches/xnu-12377/q8b-radio-dma.patch", "base <= (1ULL << 32) - Q8B_RADIO_POOL_SIZE",
            "held == Q8B_RADIO_POOL_SIZE / PAGE_SIZE", "q8b_radio_pool_va = phystokv(base)")
    ordered("package/Q8BMtDma.cpp", "pa < 0x80000000u", "uint64_t(pa) + bytes > (1ULL << 32)",
            "ml_vtophys(va + off) != pa + off", "__atomic_store_n(&state, Ready")
    ordered("package/Q8BRadio.cpp", "if (!q8b_mt_dma_pool_init(", "return false;", "q8b_pcie_wifi_start()")
    ordered("patches/radio/q8b-firmware.patch", "ringReset(rxData)", "if (!q8b_pcie_wifi_master(true))",
            "GLO_TX_DMA_EN | GLO_RX_DMA_EN);")
    ordered("patches/radio/q8b-firmware.patch", "q8b_pcie_wifi_master(false)", "if (!idle || !masterOff) return;",
            "ringFree(txData)", "quiesced = true")
    ordered("package/Q8BConsole.cpp", 'PE_parse_boot_argn("q8b-radio"', "&& radio) networkAllowed = false")
    ordered("package/Q8BEthernet.cpp", "q8b_wireless_port()", "if (!wireless ||", '"Q8BTransport", "MT7925-PCIe"')
    ordered("runtime/q8b_btusb_host.m", "[reader stop]", "[interface destroy]")
    ordered("runtime/q8b_btusb_host.m", "bt->open_cleanup_error = [host close]",
            "int q8b_btusb_close(", "return [host close]")
    ordered("runtime/q8b_btusb_host.m", "rc = q8b_btusb_load_wmt(", "rc = q8b_btusb_probe(",
            "@finally", "closed = q8b_btusb_close(&bt)", "if (closed ||", "result->interface_id = interface_id")
    ordered("runtime/q8b_radio.m", "static int h4_bluetooth(", "rc = q8b_btusb_open(", "bt.open_cleanup_error",
            "rc = q8b_btusb_load_wmt(", "rc = q8b_btusb_reopen(", "rc = q8b_btusb_resume_hci(",
            'open("/dev/q8b-bth4"', "q8b_btusb_complete(&bt, 0x1009", "ioctl(port, Q8B_BT_H4_READY",
            'write(STDOUT_FILENO, "R", 1)', "q8b_bt_h4_run(&bt, port,", "close(port)",
            "closed = q8b_btusb_close(&bt)", "if (!rc) rc = closed")
    ordered("runtime/q8b_btusb_host.m", "int q8b_btusb_reopen(", "rc = q8b_btusb_close(bt)",
            "if (rc)", "open_session(bt, true, interface_id)")
    ordered("runtime/q8b_btusb_host.m", "IORegistryEntryGetRegistryEntryID(service, &interfaceID)",
            "expectedID && interfaceID != expectedID", "initWithIOService:service",
            "openedID != expectedID", "desc->bInterfaceNumber != 0")
    ordered("runtime/q8b_btusb_hci.c", "int q8b_btusb_resume_hci(", "int rc = identify(bt)",
            "if (rc) return rc", "return reset_and_identify(")
    ordered("runtime/q8b_bt_h4.c", "q8b_btusb_send(", "++h->commands", "q8b_btusb_event(", "++h->events")
    ordered("runtime/apfs_boot_util.c", "static void load_radio_firmware(", '"--preload"', "posix_spawn(",
            "waitpid(", "if (options.wmt_only || options.h4) load_radio_firmware(")
    ordered("runtime/q8b_radio.m", "static int preload(", "rc = q8b_btusb_load(", "auto_usb && !result.bluetooth_only",
            "q8b_bt_compat(result.interface_id", "if (probe.cleanup_rc || stop_requested) return 3",
            "if (!rc && result.interface_id && !stop_requested)", "rc = q8b_bt_publish(")
    ordered("runtime/q8b_radio.m", "if (options.wmt_only || options.h4) {", 'sysctlbyname("kern.q8b_bt_handoff"',
            "if (!rc) q8b_bt_observe(seconds, &stop_requested, ready_ms)", "return rc;")
    ordered("runtime/q8b_radio.m", "rc = q8b_btusb_run_cancelable(", "result.nonce_reads && result.write_acks",
            "rc == 0 || rc == -ENOENT", "result.scan.stopped", "q8b_bt_publish(", "q8b_bt_observe(")
    ordered("runtime/q8b_bt_system.m", "int q8b_bt_publish(", "q8b_btusb_system_owner()", "system=handoff owner=")
    ordered("runtime/q8b_btusb_peer.c", "++out->nonce_reads", "send_att(bt, handle, response + 1",
            "read_att(bt, handle, 0x13", "if (!rc) ++out->write_acks")
    ordered("runtime/q8b_radio_net.c", "state = probe(", "after = inspect(", "!same_path(&path, &current)",
            "[q8b-net] stage=online dhcp=1")
    ordered("package/Q8BRadio.cpp", 'self->quiesce("shutdown")', "self->quiesced", "record(8, result ? -1 : 0)")
    ordered("package/Q8BRadio.cpp", "q8b_radio_shutdown()", "__atomic_store_n(&stopping", "__atomic_load_n(&finished",
            "[q8b-radio] stop timeout")
    ordered("package/Q8BUsb.cpp", "q8b_usb_shutdown()", "__atomic_store_n(&retire", "__atomic_load_n(&workerDone",
            "USB MP removal pending at reboot")
    ordered("package/BootLog.c", "static void clean_reboot(", "q8b_radio_shutdown();", "q8b_usb_shutdown();",
            "q8b_gpu_shutdown();", "reboot_kernel(")
    if not errors:
        print("[tla-check] PASS M6Radio source order (DMA, port, USB handoff, network, ATT, shutdown)")
    return errors


def check_lan_conformance() -> list[str]:
    errors = []
    ordered = source_order_checker("M6Lan", REPO_ROOT, errors)
    lan = "board/package/Q8BLan.cpp"
    pcie = "board/package/Q8BLanPcie.cpp"
    mac = "board/package/Q8BLanMac.cpp"
    replay = "scripts/lib/m6_lan.py"

    ordered(pcie, "bool closeMaster()", "for (auto &window : pf)", "!command(window, busMaster, 0)",
            "for (auto &window : pf)", "!drainTransactions(window, false)",
            "!command(downstream, busMaster, 0)", "!command(upstream, busMaster, 0)",
            "return command(root, busMaster, 0) && ok")
    ordered(pcie, "bool Q8BLanBridge::prepare()", "!assignBars(0) || !assignBars(1)", "!validMapping()",
            "!translate()", "prepared = true", "bool Q8BLanBridge::master(", "if (!portMask) return closeMaster()",
            "validMapping() && translationValid()", "command(root, busMaster, busMaster)",
            "command(pf[i], busMaster, (portMask & (1u << i)) ? busMaster : 0)", "closeMaster();")
    ordered(lan, "memory->prepare() == kIOReturnSuccess", "bool start(unsigned port)", "!allocate()",
            "phy.start(", "length >= Q8BLanMac::kDmaBytes", "mac.start(", "release();")
    ordered(lan, "bool update()", "q8b_lan_publish(", "phy.link()", "q8b_lan_link(index, unsigned(speed), &active)",
            "mac.setLink(active)", "void report()", "failed ? 0 : mac.speed()", "void pollPorts()",
            "if (port.failed)", "q8b_lan_link(i, 0)", "port.mac.stop()", "port.report()")
    ordered(mac, "kPage = 16384", "bool Q8BLanMac::start(", "PAGE_SIZE != kPage",
            "dmaPA > (1ull << 36) - kDmaBytes", "ml_vtophys(dmaVA + offset) != dmaPA + offset",
            "if (reset() && configure()) return true")
    ordered(mac, "bool Q8BLanMac::disable()", "gate(kDmaTx, kTxStopped)", "gate(kDmaRx, kRxStopped)",
            "waitFor(kStatus, pendingStop_", "pendingStop_ = 0", "bool Q8BLanMac::stop()",
            "if (!needsReset_ && !disable()) return false", "if (!reset()) return false", "dma_ = nullptr")
    ordered(lan, "void worker(", "bridge.prepare()", "ports[1].start(1)) ready |= 2",
            "ports[0].start(0)) ready |= 1", "ready && running() && bridge.master(ready)", "pollPorts();",
            'if (running()) failure = "link-lost"', "shutdownPorts();", "__atomic_store_n(&phase, Finished")
    ordered(lan, "void shutdownPorts()", "q8b_lan_link_up() && (port.mac.stop()",
            "idle |= 1u << i", "masterOff = bridge.master(0)", "if (!masterOff || idle != ready) return;",
            "ports[i].release()", "q8b_lan_stop_status(", "!= Finished) return 0",
            "!failure && ready && ready == idle && masterOff")
    ordered(replay, "def _stop(", "stop=1 ready={mask} idle={mask} master=0", "for mask in (1 << port, 3)",
            "def _carrier(", "if int(mac) != port:", "if not bridge or ready:", "active.clear()",
            "def _check_report(", "flags != _STAGES.get(stage)", 'row["bound"] != row["dns"]',
            'row["online"] != 1', 'row["http"] != 200', 'row["content"] != 1')
    ordered(replay, "def _probes(", 'if row["port"] != port:', "continue", "_check_report(row)",
            'errors + delta - row["online"]', "successes.append(at)", "successes.clear()",
            "len(successes) < 2", "exit_at - successes[-1] > _FRESH", "1 <= successes[-1] - successes[-2] <= _FRESH",
            "def _traffic(", "after.tx <= before.tx or after.rx <= before.rx", "start = after.at",
            "def verify(", "_carrier(events, port,", "_probes(notes, port,", "_traffic(active, successes)",
            "_stop(directory, tag, port)")
    if not errors:
        print("[tla-check] PASS M6Lan source order (shared bridge, DMA, stop, per-port probes and traffic)")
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
    must("ENTER_FASTBOOT.FLAG" in q8b_start and "BOOT_FAIL.CNT" in q8b_start and "Q8BFastboot.efi" in q8b_start,
         "q8b_start.c integrates ENTER_FASTBOOT.FLAG, BOOT_FAIL.CNT failsafe, and Q8BFastboot.efi")

    q8b_probe = (REPO_ROOT / "firmware/probe/q8b_probe.c").read_text(encoding="utf-8")
    must("EfiResetWarm" not in q8b_probe, "q8b_probe.c does not reference EfiResetWarm")

    fb_proto = (REPO_ROOT / "firmware/fastboot/fb_proto.c").read_text(encoding="utf-8")
    fb_main = (REPO_ROOT / "firmware/fastboot/q8b_fastboot.c").read_text(encoding="utf-8")
    fb_stor = (REPO_ROOT / "firmware/fastboot/fb_storage.c").read_text(encoding="utf-8")
    must("scan_gpt_on_disk" in fb_stor and "hdr[0] != 'E'" in fb_stor and "hdr[4] != 'P'" in fb_stor and "hdr[7] != 'T'" in fb_stor,
         "fb_storage.c performs dynamic GPT partition discovery (EFI PART)")
    must("TLA+" not in fb_proto and "TLA+" not in fb_stor and "TLA+" not in fb_main,
         "Q8BFastboot runtime contains zero hardcoded TLA+ gatekeeper denials")
    must("EfiResetWarm" not in fb_main and "EfiResetWarm" not in fb_stor,
         "Q8BFastboot does not reference EfiResetWarm")

    mk_esp = (REPO_ROOT / "scripts/lib/mk_esp_image.py").read_text(encoding="utf-8")
    must("Q8BFastboot.efi" in mk_esp, "mk_esp_image.py bundles Q8BFastboot.efi into ESP")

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
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--model", choices=SPECS, help="仅运行指定的 TLC 模型和该模型专属的源码检查")
    model = parser.parse_args().model
    specs = (model,) if model else SPECS
    errs = run_tlc_specs(specs)
    if "M6Radio" in specs:
        errs.extend(check_radio_conformance())
    if "M6Lan" in specs:
        errs.extend(check_lan_conformance())
    if not model:
        errs.extend(check_static_conformance())
    if errs:
        for e in errs:
            print(e, file=sys.stderr)
        return 1
    if not model:
        print("[tla] ALL TLA+ MODELS AND STATIC CONFORMANCE CHECKS PASSED")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
