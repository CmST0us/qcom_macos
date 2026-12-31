# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build and run the Q8B MT7925 offline models. Only test binaries run."""

from contextlib import chdir
from hashlib import sha256
import json
import os
from pathlib import Path
import platform
import shutil
import subprocess
import sys
import tempfile
import tomllib
from unittest.mock import patch

from q8b_radio import BOARD, BLOBS, CORE, PATCHES, UPSTREAM, build_radio, check_source, firmware_assembly
from q8b_ax210_fw import AX210_BLOBS, ax210_firmware_assembly, firmware_dir, has_ax210_firmware


SCRIPTS = BOARD / "scripts"
RUNTIME = BOARD / "runtime"
HCI = (RUNTIME / "q8b_btusb_hci.c", RUNTIME / "q8b_btusb_intel.c")
PROTOCOL = (*HCI, RUNTIME / "q8b_btusb_peer.c")
USB = ("-framework", "Foundation", "-framework", "IOKit", "-framework", "IOUSBHost")
NETWORK = ("-framework", "SystemConfiguration", "-framework", "CoreFoundation", "-lresolv")
MACOS = platform.system() == "Darwin"
ARM64 = platform.machine() in ("arm64", "aarch64")


def run(*args, cwd):
    subprocess.run(args, cwd=cwd, check=True, timeout=60)


def prepare(work):
    print(f"[q8b-radio] WTLWireless {check_source()}", flush=True)
    core = work / "core"
    core.mkdir()
    source = UPSTREAM / "src/core"
    for path in (*source.glob("*.h"), *source.glob("*.hpp"), *(source / name for name in CORE)):
        shutil.copyfile(path, core / path.name)
    for name in ("dma", "firmware", "network"):
        run("patch", "-s", "-f", "-F", "0", "-p1", "-i", PATCHES / f"q8b-{name}.patch", cwd=core)

    # The production generator checks each digest and uses mt7925.S for both images.
    wifi = firmware_assembly(core)
    bt = firmware_assembly(work, bluetooth=True)
    ax210_bt = ax210_firmware_assembly(work, bluetooth=True, elf=not MACOS, allow_missing=True)
    if not MACOS:
        # MtkCoreApi only passes opaque packet pointers through callbacks.
        # Keep this declaration inside the offline fixture's include tree.
        (core / "sys").mkdir()
        (core / "sys/kernel_types.h").write_text("#pragma once\ntypedef struct mbuf *mbuf_t;\n")
        # ELF uses .rodata and C symbols without the Mach-O leading underscore.
        lines = wifi.read_text().splitlines()
        lines[0] = ".section .rodata"
        lines = [line if line.startswith(".incbin ") else line.replace("_mtk_fw_", "mtk_fw_")
                 for line in lines]
        lines.append('.section .note.GNU-stack,"",%progbits')
        wifi.write_text("\n".join(lines) + "\n")
    return core, wifi, bt, ax210_bt


def build_and_test(out, core, wifi, bt, ax210_bt, *, cross=False):
    out.mkdir()
    flags = ["-Wall", "-Wextra", "-Werror", "-O2"]
    tools = []
    if MACOS:
        tools = ["xcrun", "--sdk", "macosx"]
        if cross:
            flags += ["-target", "arm64e-apple-macos27.0"]
        else:
            flags += ["-arch", "arm64" if ARM64 else "x86_64",
                      "-fsanitize=address,undefined", "-fno-sanitize-recover=all"]
    cc = [*tools, "clang", "-std=gnu11", *flags]
    cxx = [*tools, "clang++", "-std=c++17", *flags, "-I", core]

    def link(source, *inputs):
        exe = out / source.stem
        compiler = cxx if source.suffix == ".cpp" else cc
        run(*compiler, source, *inputs, "-o", exe, cwd=out)
        if cross:
            # -verify_arch can reject thin arm64e binaries with versioned ABI bits.
            arch = subprocess.check_output([*tools, "lipo", "-archs", exe], text=True, timeout=10)
            if arch.strip() != "arm64e":
                raise SystemExit(f"{exe.name}: expected arm64e, got {arch.strip()}")
        return exe

    def test(source, *inputs, args=()):
        exe = link(SCRIPTS / source, *inputs)
        if not cross:
            run(exe, *args, cwd=out)

    print(f"[q8b-radio] {out.name}", flush=True)
    test("test_q8b_pcie.cpp")
    test("test_q8b_lan_link.cpp")
    test("test_q8b_lan_pcie.cpp")
    test("test_q8b_lan_phy.cpp")
    test("test_q8b_lan_mac.cpp")
    test("test_q8b_lan_interface.cpp", "-pthread")
    if ARM64 or cross:
        test("test_q8b_mtdma.cpp", "-pthread")
    else:
        print("SKIP MT7925 DMA and MMIO require AArch64 barriers", flush=True)
    test("test_q8b_mtmcu.cpp", core / "MtkChip.cpp", wifi)
    crypto = out / "join-crypto.o"
    run(*cc, "-c", core / "MtkCrypto.c", "-o", crypto, cwd=out)
    supp = out / "ax210-supp.o"
    run(*cc, "-c", core / "MtkSupp.c", "-o", supp, cwd=out)
    test("test_q8b_wifi_join.cpp", crypto)
    ax_exe = link(SCRIPTS / "test_q8b_ax210.cpp", BOARD / "package/Q8BAx210Fw.cpp",
                  BOARD / "package/Q8BAx210Core.cpp", crypto, supp)
    if not cross:
        run(ax_exe, cwd=BOARD.parent)
    test("test_q8b_ble_peer.c")
    image = UPSTREAM / "firmware/mt7925" / BLOBS["bt"][0]
    test("test_q8b_btusb.c", *PROTOCOL, args=(image,))
    if has_ax210_firmware(bluetooth=True):
        ax_root = firmware_dir()
        test("test_q8b_btusb_intel.c", *HCI,
             args=(ax_root / AX210_BLOBS["bt_sfi"][0], ax_root / AX210_BLOBS["bt_ddc"][0]))
    else:
        print("SKIP Intel AX210 BT firmware loader test requires dl/q8b-ax210", flush=True)
    test("test_q8b_bt_h4.c", RUNTIME / "q8b_bt_h4.c", *HCI, "-pthread")
    test("test_q8b_bt_serial.c", "-pthread")
    if not MACOS:
        print("SKIP IOUSBHost, SystemConfiguration and arm64e builds require macOS", flush=True)
        return

    test("test_q8b_btusb_host.m", "-fobjc-arc", *PROTOCOL, *USB)
    test("test_q8b_bt_compat.c", "-framework", "CoreFoundation", "-framework", "IOKit")
    test("test_q8b_bt_crash.m", "-fobjc-arc", "-framework", "Foundation")
    test("test_q8b_radio_net.c", *NETWORK)
    test("test_q8b_wifi_wire.cpp")
    test("test_q8b_wifi_user_request.cpp")
    test("test_q8b_wifi.cpp")
    test("test_q8b_wifi_events.cpp")
    test("test_q8b_radio_cw.m", "-fobjc-arc", "-framework", "Foundation", "-framework", "CoreFoundation",
         "-framework", "SystemConfiguration")
    # Link the real programs separately. They access hardware and must never run here.
    transport = ("-fobjc-arc", RUNTIME / "q8b_btusb_host.m", *PROTOCOL, *USB)
    link(RUNTIME / "q8b_btusb_cli.c", *transport)
    if cross:
        link(RUNTIME / "q8b_bluetool.c", "-fblocks", "-fstack-protector-strong")
        link(RUNTIME / "q8b_radio.m", RUNTIME / "q8b_radio_net.c", RUNTIME / "q8b_bt_system.m",
             RUNTIME / "q8b_radio_cw.m", RUNTIME / "q8b_cw_log.m", RUNTIME / "q8b_bt_h4.c",
             RUNTIME / "q8b_bt_compat.c", RUNTIME / "q8b_bt_crash.m",
             *transport, bt, ax210_bt, *NETWORK, "-framework", "OSLog",
             "-framework", "CoreWLAN", "-framework", "IOBluetooth")
        print("PASS arm64e macOS 27 offline models, BT USB CLI, BlueTool and radio helper linked", flush=True)
    else:
        link(RUNTIME / "q8b_ble_peer.m", "-fobjc-arc", "-framework", "Foundation",
             "-framework", "CoreBluetooth")


def check_report(output):
    inputs = json.loads((output / "build-report.json").read_bytes())["inputs"]
    if list(inputs) != sorted(inputs) or any(Path(name).name != name for name in inputs):
        raise SystemExit("Expected sorted, path-independent radio input names")
    headers = ("Q8BBtAddress.h", "Q8BEthernet.h", "Q8BPcie.h", "Q8BPciePhy.h",
               "Q8BPcieWindow.h", "Q8BPcieOutbound.h", "Q8BAx210Regs.h", "Q8BAx210Fw.h", "Q8BAx210Core.h",
               "Q8BLan.h", "Q8BLanLink.h", "Q8BLanLinkPhy.h",
               "Q8BLanPcie.h", "Q8BLanPhy.h", "Q8BLanMac.h", "Q8BLanInterface.h",
               "Q8BWifi.h", "Q8BWifiRequest.h", "Q8BWifiEvents.h", "Q8BWifiWire.h", "Q8BWifiJoin.h", "Q8BNetworkLog.h")
    for name in headers:
        if inputs.get(name) != sha256((BOARD / "package" / name).read_bytes()).hexdigest():
            raise SystemExit(f"Missing or stale radio header digest: {name}")
    unused = {"MtkUserClient.hpp", "WTLWirelessEth.hpp", "Q8BAdreno.h"} & inputs.keys()
    if unused:
        raise SystemExit(f"Unused radio inputs: {sorted(unused)}")


def check_kernel(work):
    profile = tomllib.loads((BOARD / "board.toml").read_text())["board"]["os_profile"]
    tree = BOARD.parent / "build/adreno/unixnu/q8b" / profile / "q8b_macos/tree"
    recipes = tree / "build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"
    if not all((recipes / name).is_file() for name in (
        "iokit/DEVELOPMENT/IOPlatformExpert.cpo.json", "bsd/DEVELOPMENT/bsd_init.o.json"
    )):
        print("SKIP arm64e kernel objects require the Adreno XNU C and C++ compile records", flush=True)
        return

    # q8b_kernel_abi reads the XNU recipes at import time. Keep their include
    # paths, but direct build_radio's build directory and report to scratch.
    (work / "build").mkdir()
    (work / ".cache").symlink_to(os.path.relpath(tree / ".cache", work))
    with chdir(tree), patch.object(sys, "path", sys.path.copy()), patch.dict(
        os.environ, UNIXNU_XNU_ARCH="arm64e", UNIXNU_IOS_VERSION="27.0",
        HOMEBREW_NO_AUTO_UPDATE="1", HOMEBREW_NO_ANALYTICS="1"
    ):
        import q8b_kernel_abi
        from kernel_target import check_object

        with patch.object(q8b_kernel_abi, "ROOT", work):
            objects = build_radio()
        check_report(work / "build/q8b-radio")
        for obj in objects:
            check_object(obj.read_bytes(), obj.name)
        print(f"PASS {len(objects)} arm64e radio kernel objects", flush=True)


def test_q8b_radio():
    with tempfile.TemporaryDirectory(prefix="q8b-radio-") as folder:
        work = Path(folder).resolve()
        with patch.dict(os.environ, TMPDIR=str(work), CLANG_MODULE_CACHE_PATH=str(work / "modules"),
                        GIT_OPTIONAL_LOCKS="0", GIT_NO_LAZY_FETCH="1", GIT_ALLOW_PROTOCOL=""):
            inputs = prepare(work)
            build_and_test(work / f"{platform.system()}-{platform.machine()}", *inputs)
            if MACOS:
                build_and_test(work / "arm64e", *inputs, cross=True)
                check_kernel(work)


if __name__ == "__main__":
    test_q8b_radio()
