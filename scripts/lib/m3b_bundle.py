#!/usr/bin/env python3
"""Pack the dual-boot Q8B trial as one consumable BOOT_XNU.FLAG."""

import argparse
import ctypes
import hashlib
import json
import os
from pathlib import Path
import secrets
import struct
import subprocess
import sys
import tempfile
import zlib

TOP = Path(__file__).resolve().parents[2]
UNIXNU = TOP / "third_party/UniXNU"
LZ4 = TOP / "third_party/lz4/lib"
sys.path.insert(0, str(UNIXNU / "drivers/DarwinBoot/Test"))
sys.path.insert(0, str(UNIXNU / "scripts"))
import packed_ramdisk  # noqa: E402
from unixnu.runtime import seed_uuid  # noqa: E402


def compress(data, directory):
    # Use the same pinned source as the loader. A single HC block leaves
    # enough room for the Data seed on the 256 MiB development ESP.
    libpath = directory / "libq8b-lz4.so"
    subprocess.run([os.getenv("CC", "cc"), "-O2", "-fPIC",
                    "-dynamiclib" if sys.platform == "darwin" else "-shared",
                    LZ4 / "lz4.c", LZ4 / "lz4hc.c", "-o", libpath], check=True)
    lib = ctypes.CDLL(str(libpath))
    args = [ctypes.c_void_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    lib.LZ4_compress_HC.argtypes = args + [ctypes.c_int]
    lib.LZ4_decompress_safe.argtypes = args
    buffer = ctypes.create_string_buffer(lib.LZ4_compressBound(len(data)))
    n = lib.LZ4_compress_HC(data, buffer, len(data), len(buffer), 9)
    if n <= 0:
        raise SystemExit("LZ4 compression failed")
    check = ctypes.create_string_buffer(len(data))
    if lib.LZ4_decompress_safe(buffer, check, n, len(check)) != len(data) or check.raw != data:
        raise SystemExit("LZ4 round trip failed")
    return buffer[:n]


def pack(stage, out, seconds):
    meta = json.loads((stage / "manifest.json").read_text())
    if meta["profile"] not in ("m3b-init", "m3b-resume") or "PackedRAMDisk" not in meta["adt_memory_map"]:
        raise SystemExit("Stage an M3b profile with a packed Data seed")
    for name, entry in meta["files"].items():
        if hashlib.sha256((stage / name).read_bytes()).hexdigest() != entry["sha256"]:
            raise SystemExit(f"Staging checksum mismatch for {name}")
    kernel = (stage / "kernel.macho").read_bytes()
    adt = (stage / "kernel.macho.adt").read_bytes()
    seed = (stage / "scratch-data.img").read_bytes()
    logical, regions = packed_ramdisk.regions(seed)
    identity = packed_ramdisk.seed_identity(logical, regions)
    volume_uuid = seed_uuid(UNIXNU, stage / "scratch-data.img")
    if volume_uuid.encode("ascii") not in kernel:
        raise SystemExit("Rebuild the kernel with this Data volume UUID")
    if logical != 10 * 1024**3:
        raise SystemExit("The dual-boot M3b layout requires a 10 GiB Data seed")
    request = secrets.randbits(32)
    tag = f"m3b-{request:08x}"
    base = (stage / "BOOT_ARGS.TXT").read_text().strip()
    init_args = [s for s in base.split() if s.startswith(("data-reset=", "data-init-empty="))]
    if init_args != (["data-init-empty=1"] if meta["profile"] == "m3b-init" else []):
        raise SystemExit("Restage M3b with matching blank-only initialization or resume parameters")
    if "log-reserve=1024" not in base.split():
        raise SystemExit("Restage with the 1024 MiB log reservation")
    args = (f"{base} data-fua=1 exec-log=1 storage-probe=1 log-sys=1 "
            f"launchdsuffix=release q8b-isa-log=1 build-tag={tag} autoreset={seconds}").encode("ascii")
    parts = (kernel, adt, seed, args)
    if len(args) > 990 or len(adt) > 16 * 1024**2 or any(not part for part in parts):
        raise SystemExit("Invalid M3b payload lengths")
    extra = b""
    if "GpuAddon" in meta["adt_memory_map"]:
        trust = (stage / "kernel.macho.trustcache").read_bytes()
        addon = (stage / "kernel.macho.gpuaddon").read_bytes()
        if not addon.startswith(b"NGPUADD2") or "apfs-boot-shim=1" not in base.split():
            raise SystemExit("Invalid Q8B mount runtime")
        extra = trust + addon + struct.pack("<2I", len(trust), len(addon))
    data = b"".join(parts) + extra + struct.pack("<4I", *map(len, parts))
    if len(data) > 256 * 1024**2:
        raise SystemExit("QFB2 decoded payload exceeds 256 MiB")
    out.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        work = Path(tmp)
        packed = compress(data, work)
        crc = zlib.crc32(data)
        header = struct.pack("<4s4I", b"QFB2", len(data), len(packed), crc, request)
        blob = header + packed
        info = dict(tag=tag, profile=meta["profile"], crc32=f"{crc:08x}", bytes=len(blob),
                    sha256=hashlib.sha256(blob).hexdigest(), seed_identity=identity, data_uuid=volume_uuid,
                    kernel_sha256=meta["files"]["kernel.macho"]["sha256"],
                    trustcache=meta.get("original_trustcache", meta["files"]["kernel.macho.trustcache"]["sha256"]),
                    vroot=meta["files"]["kernel.macho.vroot"]["sha256"],
                    boot_args=args.decode())
        (work / "BOOT_XNU.FLAG").write_bytes(blob)
        (work / "trial.json").write_text(json.dumps(info, indent=2) + "\n")
        for name in ("BOOT_XNU.FLAG", "trial.json"):
            (work / name).replace(out / name)
    print(f"[m3b] {tag} {len(data)} -> {len(blob)} bytes, CRC32 {crc:08x}, Data {identity}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--out", type=Path, default=TOP / "build/m3b/trial")
    parser.add_argument("--seconds", type=int, default=60)
    options = parser.parse_args()
    if not 15 <= options.seconds <= 600:
        parser.error("--seconds must be in 15..600")
    pack(options.stage, options.out, options.seconds)
