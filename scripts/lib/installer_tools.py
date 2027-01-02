"""Resolve native Installer binaries by the computer running the application."""
from __future__ import annotations

import hashlib
from pathlib import Path
import platform
import sys
import zipfile


IPSW_TARGETS = ("macos-arm64", "linux-arm64", "linux-x64", "windows-arm64", "windows-x64")
FASTBOOT_TARGETS = ("macos-universal2", "linux-arm64", "linux-x64")


def host():
    system = {"darwin": "macos", "linux": "linux", "win32": "windows"}.get(sys.platform)
    machine = platform.machine().lower()
    arch = {"arm64": "arm64", "aarch64": "arm64", "x86_64": "x64", "amd64": "x64"}.get(machine)
    if not system or not arch:
        raise ValueError(f"安装器缺少适用于 {sys.platform}/{machine} 的主机工具。")
    return system, arch


def member(tool, target):
    filename = tool + ".exe" if target.startswith("windows-") else tool
    return f"tools/{target}/{filename}"


def copy_checked(source, expected, name, output=None):
    digest = hashlib.sha256()
    while chunk := source.read(4 << 20):
        digest.update(chunk)
        if output is not None:
            output.write(chunk)
    if digest.hexdigest() != expected:
        raise ValueError(f"Installation payload digest mismatch: {name}")


class HostTools:
    """Only the native binaries needed by the current operation leave the pyz."""

    def __init__(self, archive: zipfile.ZipFile, work: Path, info: dict):
        self.archive = archive
        self.work = work.resolve()
        self.hashes = info["sha256"]

    def executable(self, tool):
        system, arch = host()
        if tool == "fastboot" and system == "macos":
            arch = "universal2"
        name = member(tool, f"{system}-{arch}")
        if name not in self.hashes:
            raise ValueError(f"此安装包缺少 {system}/{arch} 的 {tool}。")
        path = self.work / Path(name).name
        with self.archive.open(name) as source, path.open("xb") as output:
            copy_checked(source, self.hashes[name], name, output)
        path.chmod(0o700)
        return path

    def verify(self, *, cable):
        files = [member("ipsw", target) for target in IPSW_TARGETS]
        files.append("licenses/ipsw/LICENSE")
        if cable:
            files.extend(member("fastboot", target) for target in FASTBOOT_TARGETS)
            files.extend(("licenses/fastboot/LICENSE", "licenses/fastboot/NOTICE"))
        for name in files:
            with self.archive.open(name) as source:
                copy_checked(source, self.hashes[name], name)
