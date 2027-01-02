# SPDX-License-Identifier: BSD-2-Clause-Patent
"""MT7925 arm64e objects for the Q8B radio trial. Use the pinned, unmodified vendor blobs."""
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

# UniXNU stages a copy of board scripts under tree/scripts. The kernel
# recipe has already resolved the original device checkout at that point.
BOARD = (sys.modules["qcom_macos_kernel_abi"].DEVICE if "qcom_macos_kernel_abi" in sys.modules
         else Path(__file__).resolve().parents[1])
UPSTREAM = BOARD.parent / "third_party/WTLWireless"
PATCHES = BOARD / "patches/radio"
CORE = ("MtkChip.cpp", "MtkRegs.cpp", "MtkFw.cpp", "MtkScan.cpp", "MtkPower.cpp",
        "MtkJoin.cpp", "MtkNet.cpp", "MtkSec.cpp", "MtkBa.cpp", "MtkCrypto.c",
        "MtkSupp.c", "MtkSuper.c")
BLOBS = {
    "patch": ("WIFI_MT7925_PATCH_MCU_1_1_hdr.bin", "8eb46014d2a6b4124472eee7476d995008a6f40b1daffef87eb42f30d98699e1"),
    "ram": ("WIFI_RAM_CODE_MT7925_1_1.bin", "23ff53b4bb639b30481e2e06bb1688569ad1ba971b897936db539882abfbd120"),
    "bt": ("BT_RAM_CODE_MT7925_1_1_hdr.bin", "be7c18e37221e277baaef853be3a0ba930138ee879f336ff7b185e79ab09a5c9"),
}


def check_source():
    pins = json.loads((UPSTREAM.parent / "pins.json").read_bytes())["repositories"]
    commit = next(pin["commit"] for pin in pins if pin["name"] == UPSTREAM.name)
    if not (UPSTREAM / ".git").is_dir():
        raise SystemExit("Run make fetch to prepare WTLWireless")
    head = subprocess.check_output(["git", "-C", UPSTREAM, "rev-parse", "HEAD"], text=True).strip()
    dirty = subprocess.check_output(["git", "-C", UPSTREAM, "status", "--porcelain", "--",
                                     "src/core", "firmware/mt7925", "LICENSE", "LICENSES"])
    if head != commit or dirty:
        raise SystemExit("WTLWireless differs from third_party/pins.json")
    return commit


def firmware_assembly(work, *, bluetooth=False):
    # Prelink can relocate __TEXT constants into __NATIVE_RODATA. The fixed
    # DATA_CONST gap in 26C5035r cannot fit 1.5 MiB of additional firmware.
    assembly = [".section __TEXT,__const"]
    for kind in (("bt",) if bluetooth else ("patch", "ram")):
        name, digest = BLOBS[kind]
        blob = UPSTREAM / "firmware/mt7925" / name
        if sha256(blob.read_bytes()).hexdigest() != digest:
            raise SystemExit(f"Unexpected MT7925 firmware digest for {name}")
        label = "_mtk_fw_" + kind
        assembly.extend([".p2align 4", ".globl " + label, label + ":",
                         ".incbin " + json.dumps(str(blob)), label + "_end:",
                         ".p2align 2", ".globl " + label + "_len", label + "_len:",
                         ".long " + label + "_end-" + label,
                         ".globl " + label + "_name", label + "_name:", '.asciz "' + name + '"',
                         ".globl " + label + "_sha256", label + "_sha256:", '.asciz "' + digest + '"'])
    output = work / "mt7925.S"
    output.write_text("\n".join(assembly) + "\n")
    return output


def build_radio():
    from qcom_macos_kernel_abi import ROOT, KITS, compile_kernel, llvm, run, sdk
    from kernel_target import TRIPLE
    commit = check_source()
    output = ROOT / "build/qcom-macos-radio"
    output.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        work = Path(scratch)
        source = UPSTREAM / "src/core"
        for file in [*sorted(source.glob("*.h")), *sorted(source.glob("*.hpp")), *(source / name for name in CORE)]:
            shutil.copyfile(file, work / file.name)
        for name in ("dma", "firmware", "network"):
            run(["patch", "-s", "-f", "-F", "0", "-p1", "-d", work, "-i", PATCHES / f"qcom-macos-{name}.patch"])
        sources = [work / name for name in CORE]
        sources.extend(KITS / name for name in ("RadxaQ8BPcie.cpp", "QcomMacosMtDma.cpp",
                                                "QcomMacosAx210Fw.cpp", "QcomMacosAx210Core.cpp",
                                                "QcomMacosRadio.cpp",
                                                "QcomMacosWifi.cpp", "QcomMacosWifiEvents.cpp", "QcomMacosBtSerial.c",
                                                "RadxaQ8BLan.cpp", "RadxaQ8BLanLink.cpp", "RadxaQ8BLanPcie.cpp",
                                                "RadxaQ8BLanPhy.cpp", "RadxaQ8BLanMac.cpp"))
        flags = [f"-I{work}", f"-I{KITS}", "-g0", f"-ffile-prefix-map={work}=./mt7925",
                 f"-ffile-prefix-map={BOARD.parent}=.", "-fdebug-compilation-dir=."]

        def compile_one(path):
            target = output / (path.stem + ".o")
            # Clang records one included path per line, including transitive headers.
            includes = work / (path.name + ".includes")
            compile_kernel(path, target, [*flags, "-Xclang", "-header-include-file", "-Xclang", includes])
            if path.name == "QcomMacosRadio.cpp":
                late = output / "QcomMacosRadio.late.o"
                run([llvm / "llvm-objcopy", "--remove-section=__DATA,__mod_init_func",
                     "--globalize-symbol=__GLOBAL__sub_I_QcomMacosRadio.cpp", target, late])
                target = late
            return target, includes

        objects = []
        inputs = set(sources)
        with ThreadPoolExecutor(max_workers=6) as pool:
            for obj, includes in pool.map(compile_one, sources):
                objects.append(obj)
                for header in map(Path, includes.read_text().splitlines()):
                    if header.is_relative_to(work) or header.is_relative_to(KITS):
                        inputs.add(header)
        blob = output / "mt7925.o"
        run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c",
             firmware_assembly(work), "-o", blob])
        objects.append(blob)
        from qcom_macos_ax210_fw import AX210_BLOBS, ax210_firmware_assembly
        ax_blob = output / "ax210_wifi.o"
        run(["xcrun", "clang", "-target", TRIPLE, "-isysroot", sdk, "-mkernel", "-c",
             ax210_firmware_assembly(work, bluetooth=False, allow_missing=True), "-o", ax_blob])
        objects.append(ax_blob)
        digests = {}
        for path in sorted(inputs, key=lambda path: path.name):
            if path.name in digests:
                raise SystemExit(f"Ambiguous radio input name: {path.name}")
            digests[path.name] = sha256(path.read_bytes()).hexdigest()
        report = {"source": commit, "firmware": BLOBS, "ax210_firmware": AX210_BLOBS, "inputs": digests}
        (output / "build-report.json").write_text(json.dumps(report, indent=2) + "\n")
        return objects
