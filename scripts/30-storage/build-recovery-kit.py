#!/usr/bin/env python3
"""Package a portable wired installer and same-build EFI updater for Q8B J3 NVMe."""
from __future__ import annotations

import argparse
import ctypes
import errno
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import zipfile

ROOT = Path(__file__).resolve().parents[2]
LIB = ROOT / "scripts/lib"
sys.path.insert(0, str(LIB))
from apfs_partition import HEADER, MAX_IMAGE  # noqa: E402
from artifact_publish import media_writer, publication  # noqa: E402
from mk_esp_image import ADRENO_PAYLOAD, USB_RESCUE, run_mtools  # noqa: E402
from nvme_install import _check_inputs, _digest, _open_input, _revision  # noqa: E402
from nvme_layout import NvmeLayout  # noqa: E402
import recovery_kit as kit  # noqa: E402
from recovery_media import SYSTEM_INDEX_SHA256  # noqa: E402
from release_names import previous_names  # noqa: E402
from shngroot import IMAGE, IMAGE_SHA256  # noqa: E402
from ufs_layout import BLOCK, DATA_IMAGE  # noqa: E402


MODULES = ("recovery_kit", "release_names", "storage_plan", "storage_tcp", "nvme_install", "nvme_layout", "storage_geometry",
           "apfs_partition", "shngroot", "ufs_layout", "ufs_sparse")
LICENSES = {"UniXNU": "third_party/UniXNU/LICENSE", "DarwinBoot": "third_party/UniXNU/drivers/DarwinBoot/LICENSE",
            "lz4": "third_party/lz4/lib/LICENSE"}
OUTPUTS = (*kit.PAYLOADS, kit.ARCHIVE, kit.MANIFEST, kit.SUMS)


def check_recovery(path, revision):
    """Reject other EFI programs and emulation builds without the production system pin."""
    if not 0 < revision[2] <= 8 << 20:
        raise ValueError(f"Invalid {kit.RECOVERY} length")
    with _open_input(path, revision) as stream:
        image = stream.read(revision[2])
    pe = int.from_bytes(image[60:64], "little")
    markers = ("Q8B Recovery started", "Wired install", "Wired update", "Q8B listening 54572")
    if (not image.startswith(b"MZ") or pe < 64 or image[pe:pe + 6] != b"PE\0\0\x64\xaa"
            or image[pe + 24:pe + 26] != b"\x0b\x02" or image[pe + 92:pe + 94] != b"\x0a\0"
            or any(marker.encode("utf-16le") not in image for marker in markers)
            or bytes.fromhex(SYSTEM_INDEX_SHA256) not in image):
        raise ValueError(f"Expected the production AArch64 {kit.RECOVERY} for {kit.BUILD}")


def check_data(path, revision, layout):
    if not HEADER.size < revision[2] <= MAX_IMAGE:
        raise ValueError("Expected a compact APFS Data simg")
    with _open_input(path, revision) as stream:
        header = stream.read(HEADER.size)
    if len(header) != HEADER.size:
        raise ValueError("Truncated APFS sparse header")
    pages = HEADER.unpack(header)[6]
    if pages != layout.data_pages:
        raise ValueError(f"APFS Data capacity mismatch: need {layout.data_bytes} bytes, got {pages * BLOCK}")


def check_esp_files(esp):
    """Reject additional files such as boot logs or a copy of the board's configuration."""
    allowed = {"::/EFI/", "::/EFI/BOOT/", "::/EFI/BOOT/BOOTAA64.EFI", "::/EFI/UniXNU/",
               "::/EFI/UniXNU/Drivers/", "::/EFI/UniXNU/Drivers/DarwinBoot.efi", "::/EFI/Q8B/"}
    for name in (*ADRENO_PAYLOAD, *USB_RESCUE, "Q8BStart.efi", "Q8BFastboot.efi",
                 "Q8BProbe.efi", "Q8BUfsProbe.efi", "Q8BRamTest.efi", "NVME-LICENSE.TXT"):
        allowed.add("::/EFI/Q8B/" + name)
    listing = run_mtools(["mdir", "-a", "-b", "-/", "-i", str(esp), "::/"])
    if not listing.strip() or not set(listing.upper().splitlines()) <= {name.upper() for name in allowed}:
        raise ValueError("Unexpected files on ESP. Use the clean production esp.img and its esp.json.")


def verify_release(system, esp):
    # Reopen the real FAT, receipt and signed policies on the build host.
    # The staged ZIP's dry run hashes the complete raw system before publication.
    install = runpy.run_path(str(ROOT / "scripts/40-deploy/install-nvme.py"))
    inputs = install["verify_media"](system, esp, full_hash=False)
    check_esp_files(esp)
    _check_inputs(inputs)
    return inputs


def clone_system(source, destination):
    """Create a private copy-on-write file. Let the caller budget for a full copy on fallback."""
    if sys.platform == "darwin":
        clonefile = ctypes.CDLL(None, use_errno=True).clonefile
        clonefile.argtypes = (ctypes.c_char_p, ctypes.c_char_p, ctypes.c_uint32)
        clonefile.restype = ctypes.c_int
        # sys/clonefile.h: CLONE_NOFOLLOW | CLONE_NOOWNERCOPY
        if clonefile(os.fsencode(source), os.fsencode(destination), 0x0001 | 0x0002):
            code = ctypes.get_errno()
            raise OSError(code, os.strerror(code))
        return True
    if sys.platform == "linux":
        import fcntl

        if hasattr(fcntl, "FICLONE"):
            with source.open("rb") as reader, destination.open("xb") as writer:
                fcntl.ioctl(writer.fileno(), fcntl.FICLONE, reader.fileno())
            return True
    return False


def stage_system(source, destination, size, copy_system, remaining):
    revision = _revision(source, size)
    cloned = False
    if not copy_system:
        try:
            cloned = clone_system(source, destination)
        except OSError as error:
            if error.errno not in (errno.EXDEV, errno.EOPNOTSUPP, errno.ENOTSUP, errno.ENOTTY,
                                   errno.EINVAL, errno.ENOSYS, errno.EPERM, errno.EACCES):
                raise
    required = remaining if cloned else size + remaining
    free = shutil.disk_usage(destination.parent).free
    if free < required:
        raise OSError(errno.ENOSPC, f"Insufficient free space for the Recovery kit: need {required} bytes, "
                                    f"available {free} bytes")
    if not cloned:
        shutil.copyfile(source, destination)
    _check_inputs({source: revision})
    _revision(destination, size)
    if source.samefile(destination):
        raise ValueError("Staged SHNGROOT must be independent of the original file")
    print(f"[Recovery] SHNGROOT {'cloned' if cloned else 'copied'}  {size} bytes", flush=True)


def write_zip(path, layout, files):
    # The fixed module list excludes build tools, board configuration and local paths.
    entry = ("from recovery_kit import main\n"
             f"raise SystemExit(main({layout.sector_size}, {layout.sector_count}, {files!r}))\n")
    with zipfile.ZipFile(path, "x") as archive:
        archive.writestr(zipfile.ZipInfo("__main__.py"), entry)
        for module in MODULES:
            name = module + ".py"
            archive.writestr(zipfile.ZipInfo(name), (LIB / name).read_bytes())
        for name, source in LICENSES.items():
            archive.writestr(zipfile.ZipInfo(f"licenses/{name}.txt"), (ROOT / source).read_bytes())


def stage(directory, system, esp, recovery_efi, data_image, layout, copy_system):
    inputs = {recovery_efi: _revision(recovery_efi), data_image: _revision(data_image)}
    check_recovery(recovery_efi, inputs[recovery_efi])
    check_data(data_image, inputs[data_image], layout)
    inputs.update(verify_release(system, esp))
    size = layout.root_blocks * BLOCK
    # Include the compact Data image, ESP, Recovery and room for the ZIP and receipts.
    remaining = sum(inputs[path][2] for path in (data_image, esp, recovery_efi)) + (1 << 20)
    stage_system(system, directory / IMAGE, size, copy_system, remaining)
    files = {IMAGE: dict(bytes=size, sha256=IMAGE_SHA256)}
    for name, source in ((kit.ESP, esp), (kit.RECOVERY, recovery_efi), (DATA_IMAGE, data_image)):
        revision = inputs[source]
        with _open_input(source, revision) as reader, (directory / name).open("xb") as writer:
            digest = _digest(reader, revision[2], output=writer)
        files[name] = dict(bytes=revision[2], sha256=digest)
    archive = directory / kit.ARCHIVE
    write_zip(archive, layout, files)
    metadata = kit.manifest(layout, files)
    (directory / kit.MANIFEST).write_bytes(metadata)
    (directory / kit.SUMS).write_bytes(kit.checksums(archive, _revision(archive), metadata, files))
    staged = {directory / name: _revision(directory / name) for name in OUTPUTS}
    subprocess.run([sys.executable, "-I", "-B", "-S", kit.ARCHIVE, "install", "--dry-run"],
                   cwd=directory, check=True)
    _check_inputs(inputs)
    _check_inputs(staged)


def build(out, *, system, esp, recovery_efi, data_image, layout, copy_system=False):
    sources = (system, esp, esp.with_suffix(".json"), recovery_efi, data_image)
    if out.is_symlink() or any(path.resolve().is_relative_to(out.resolve()) for path in sources):
        raise ValueError("Choose a separate Recovery kit output directory")
    with media_writer(out):
        retired = previous_names(OUTPUTS)
        owned = set(OUTPUTS) | retired
        if out.exists() and any(path.name not in owned or path.is_symlink() or not path.is_file()
                                for path in out.iterdir()):
            raise ValueError("Recovery kit output contains unrelated files. Choose a dedicated directory.")
        with publication(out, commit_last=(kit.ARCHIVE, kit.MANIFEST, kit.SUMS), optional=retired) as directory:
            stage(directory, system, esp, recovery_efi, data_image, layout, copy_system)
    print(f"[Recovery] PASS  {out / kit.ARCHIVE}  Data {layout.data_bytes} bytes")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--out", type=Path, required=True, help="dedicated portable output directory")
    parser.add_argument("--system", type=Path, required=True, help="complete raw userdata-root.img")
    parser.add_argument("--esp", type=Path, required=True, help="production esp.img with adjacent esp.json")
    parser.add_argument("--recovery-efi", type=Path, required=True, help=f"production {kit.RECOVERY}")
    parser.add_argument("--data-image", type=Path, required=True, help="matching unconfigured APFS simg")
    parser.add_argument("--sector-size", type=int, required=True, choices=(512, 4096))
    parser.add_argument("--sector-count", type=int, required=True, help="exact native sector count for the V1 kit")
    parser.add_argument("--copy-system", action="store_true", help="skip filesystem cloning and copy raw SHNGROOT")
    args = parser.parse_args()
    try:
        build(args.out, system=args.system, esp=args.esp, recovery_efi=args.recovery_efi,
              data_image=args.data_image, layout=NvmeLayout(args.sector_size, args.sector_count),
              copy_system=args.copy_system)
    except (OSError, ValueError, RuntimeError, KeyError, TypeError, subprocess.CalledProcessError) as error:
        if isinstance(error, OSError) and (error.errno in (errno.ENOSPC, getattr(errno, "EDQUOT", -1))
                                           or getattr(error, "winerror", None) in (39, 112)):
            parser.exit(1, f"[Recovery] Output volume full or quota exceeded. {error.strerror}\n")
        parser.exit(1, f"[Recovery] {error}\n")


if __name__ == "__main__":
    main()
