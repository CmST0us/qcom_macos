"""Create Recovery media from the portable Installer's verified release files."""
from __future__ import annotations

from functools import partial
import hashlib
import mmap
from pathlib import Path

from nvme_install import _open_input, _revision
import recovery_media as media
from release_names import RECOVERY_IMAGES


def _embedded_runtime(reset, revision, runtime):
    """Read the System index and file table written by embed-recovery.py."""
    media.check_runtime(runtime)
    marker = b"Q8BCableIndexV01"
    files = {}
    with _open_input(reset, revision) as stream, mmap.mmap(stream.fileno(), 0, access=mmap.ACCESS_READ) as app:
        start = app.find(marker)
        if start < 0:
            raise ValueError("Missing embedded Recovery runtime")
        start += len(marker)
        table = start + media.INDEX_BYTES
        offset = table + len(media.RUNTIME_FILES) * media.RUNTIME_ENTRY.size
        if offset > len(app) or hashlib.sha256(app[start:table]).hexdigest() != media.SYSTEM_INDEX_SHA256:
            raise ValueError("Truncated Recovery table or incompatible System index")
        # The embedded table and the FAT file order both follow RUNTIME_FILES,
        # independent of the JSON key order. PE section padding can follow the files.
        for name in media.RUNTIME_FILES:
            size, digest = media.RUNTIME_ENTRY.unpack_from(app, table)
            if runtime["files"][name] != {"bytes": size, "sha256": digest.hex()}:
                raise ValueError(f"Recovery runtime receipt mismatch: {name}")
            files[name] = media.RuntimeExtent(reset, offset, size, digest)
            offset += size
            table += media.RUNTIME_ENTRY.size
    return files


def create(kind: str, out: Path, *, loader: Path, boot: Path = None, system: Path = None,
           reset: Path = None, runtime: dict = None) -> dict:
    """Publish an IMG, release.json and SHA256SUMS and return the release manifest.

    The Installer supplies the universal ESP verified at packaging. Rescue takes
    SYSTEM.IDX. Install reads a raw System image or a directory of System segments.
    """
    if kind not in RECOVERY_IMAGES:
        raise ValueError(f"Unknown Recovery media kind: {kind}")
    inputs = {loader: _revision(loader)}
    if kind == "minimal":
        return media.publish(kind, out, partial(media.make_minimal, loader=loader, require_ufs=True), inputs=inputs)
    if boot is None or system is None:
        raise ValueError(f"Recovery {kind} requires the boot ESP and System source")
    inputs[boot] = _revision(boot, media.BOOT_BYTES)
    if kind == "rescue":
        inputs[system] = _revision(system, media.INDEX_BYTES)
        options = dict(repair_only=True, index_only=True)
        runtime = None
    else:
        if reset is None or runtime is None:
            raise ValueError("Recovery install requires the reset EFI and runtime receipt")
        reader = media.SystemReader(system, expected_sha256=media.IMAGE_SHA256, size=media.SYSTEM_BYTES)
        inputs.update(reader._revision)
        inputs[reset] = _revision(reset)
        options = dict(runtime=_embedded_runtime(reset, inputs[reset], runtime))

    build = partial(media.make_image, loader=loader, boot=boot, system=system, verified_inputs=inputs,
                    ufs_esp=True, require_ufs=True, expected_sha256=media.IMAGE_SHA256, **options)
    return media.publish(kind, out, build, inputs=inputs, runtime=runtime)
