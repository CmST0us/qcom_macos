# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pinned Intel AX210 (ty-a0-gf-a0 / ibt-0041-0041) firmware assembly helpers."""
from hashlib import sha256
import json
import os
from pathlib import Path
import sys

BOARD = (sys.modules["qcom_macos_kernel_abi"].DEVICE if "qcom_macos_kernel_abi" in sys.modules
         else Path(__file__).resolve().parents[1])

AX210_BLOBS = {
    "ucode": (
        "iwlwifi-ty-a0-gf-a0-72.ucode",
        "aab2f7dfddb0db3ecd096910e552ba53f07200179382c2725e29b6b00409cd4f",
    ),
    "pnvm": (
        "iwlwifi-ty-a0-gf-a0.pnvm",
        "1d9aaf7c2d5bae0cf974a2297164b220473e631bee5aca3453cc2a6959743799",
    ),
    "bt_sfi": (
        "ibt-0041-0041.sfi",
        "568943aa48fbcbfb9018acdc5d95e7680f23db99157d03a1accc7ec2aea44c96",
    ),
    "bt_ddc": (
        "ibt-0041-0041.ddc",
        "fe272982577efdc289cfe3e8bedafca607c0b7d6c9df1aab1880e22ef930d077",
    ),
}


def firmware_dir():
    override = os.environ.get("QCOM_MACOS_AX210_FIRMWARE")
    if override:
        return Path(override)
    dl = os.environ.get("QCOM_MACOS_DL_DIR")
    if dl:
        return Path(dl) / "q8b-ax210"
    return BOARD.parent / "dl/q8b-ax210"


def has_ax210_firmware(*, bluetooth=False):
    root = firmware_dir()
    kinds = ("bt_sfi", "bt_ddc") if bluetooth else ("ucode", "pnvm")
    return all((root / AX210_BLOBS[k][0]).is_file() for k in kinds)


def verify_blob(kind):
    name, digest = AX210_BLOBS[kind]
    blob = firmware_dir() / name
    if not blob.is_file():
        raise SystemExit(f"Missing AX210 firmware {blob}")
    if sha256(blob.read_bytes()).hexdigest() != digest:
        raise SystemExit(f"Unexpected AX210 firmware digest for {name}")
    return blob, name, digest


def ax210_firmware_assembly(work, *, bluetooth=False, elf=False, allow_missing=False):
    kinds = ("bt_sfi", "bt_ddc") if bluetooth else ("ucode", "pnvm")
    prefix = "" if elf else "_"
    assembly = [".section .rodata" if elf else ".section __TEXT,__const"]
    present = has_ax210_firmware(bluetooth=bluetooth)
    if not present and not allow_missing:
        for kind in kinds:
            verify_blob(kind)
    for kind in kinds:
        label = prefix + "ax210_fw_" + kind
        if present:
            blob, name, digest = verify_blob(kind)
            assembly.extend([
                ".p2align 4",
                ".globl " + label,
                label + ":",
                ".incbin " + json.dumps(str(blob)),
                label + "_end:",
                ".p2align 2",
                ".globl " + label + "_len",
                label + "_len:",
                ".long " + label + "_end-" + label,
                ".globl " + label + "_name",
                label + "_name:",
                '.asciz "' + name + '"',
                ".globl " + label + "_sha256",
                label + "_sha256:",
                '.asciz "' + digest + '"',
            ])
        else:
            name, digest = AX210_BLOBS[kind]
            assembly.extend([
                ".p2align 4",
                ".globl " + label,
                label + ":",
                ".byte 0",
                ".p2align 2",
                ".globl " + label + "_len",
                label + "_len:",
                ".long 0",
                ".globl " + label + "_name",
                label + "_name:",
                '.asciz "' + name + '"',
                ".globl " + label + "_sha256",
                label + "_sha256:",
                '.asciz "' + digest + '"',
            ])
    if elf:
        assembly.append('.section .note.GNU-stack,"",%progbits')
    output = work / ("ax210_bt.S" if bluetooth else "ax210_wifi.S")
    output.write_text("\n".join(assembly) + "\n")
    return output
