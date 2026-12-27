#!/usr/bin/env python3
"""Stage bootable Q8B payload artifacts with strict ADT memory-map <-> sidecar parity verification."""
import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path
from types import SimpleNamespace

import m4_standalone

REPO_ROOT = Path(__file__).resolve().parents[2]
UNIXNU_DIR = REPO_ROOT / "third_party" / "UniXNU"
BOARD_DIR = REPO_ROOT / "board"
UNIXNU_WORK = UNIXNU_DIR / "out" / "q8b" / "macos-27.3-26C5035r" / "q8b_macos"
IPSW_DIR = UNIXNU_DIR / "out" / "ipsw" / "26C5035r"

sys.path.insert(0, str(UNIXNU_DIR / "scripts"))
from unixnu import config, devicetree, runtime as unixnu_runtime  # noqa: E402


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_adt_node(buf: bytes, off: int = 0):
    nprops, nchildren = struct.unpack_from("<II", buf, off)
    off += 8
    props = {}
    for _ in range(nprops):
        key = buf[off:off + 32].split(b"\0", 1)[0].decode()
        plen, = struct.unpack_from("<I", buf, off + 32)
        val = buf[off + 36:off + 36 + plen]
        off += 36 + ((plen + 3) & ~3)
        props[key] = val
    children = []
    for _ in range(nchildren):
        child, off = parse_adt_node(buf, off)
        children.append(child)
    return (props, children), off


def memory_map_keys(adt_bytes: bytes, memory_mib=None) -> set[str]:
    tree, end = parse_adt_node(adt_bytes)
    if end != len(adt_bytes):
        raise RuntimeError(f"ADT trailing bytes: parsed {end}, total {len(adt_bytes)}")
    for props, children in tree[1]:
        if props.get("name", b"").rstrip(b"\0") == b"chosen":
            if memory_mib and (props.get("darwinboot-memory-size") != struct.pack("<Q", memory_mib << 20)
                               or props.get("darwinboot-memory-excluded") != bytes(64 * 16)):
                raise RuntimeError("ADT memory span or EFI exclusion table mismatch")
            for cprops, _ in children:
                if cprops.get("name", b"").rstrip(b"\0") == b"memory-map":
                    return {k for k in cprops if k != "name"}
    raise RuntimeError("ADT missing /chosen/memory-map")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--profile", required=True, choices=("single", "smp", "m3b-init", "m3b-resume", "m4-init"))
    ap.add_argument("--boot-args", required=True)
    ap.add_argument("--boot-mode", default="oneshot", choices=("auto", "oneshot"))
    ap.add_argument("--kernel", type=Path, default=UNIXNU_WORK / "kernel" / "kernel.macho")
    ap.add_argument("--vroot", type=Path, default=UNIXNU_WORK / "tree" / "build" / "sheng-source-storage" / "root-policies.bin")
    ap.add_argument("--trust-cache", type=Path, default=None, help="Pre-built trustcache bundle; omit to bundle IPSW trust caches")
    ap.add_argument("--data-ramdisk", type=Path, default=None, help="Optional scratch-data.img / data.dbr")
    ap.add_argument("--mount-runtime", type=Path, help="Q8B APFS helper and its matching trust bundle")
    ap.add_argument("--usb-host", action="store_true", help="Enable USB-A on the standalone M4 desktop")
    diagnostic = ap.add_mutually_exclusive_group()
    diagnostic.add_argument("--trial-bootlog", action="store_true", help="Stage the one-shot RAM log collector")
    diagnostic.add_argument("--trial-account", action="store_true", help="Stage the one-shot RAM account observer")
    diagnostic.add_argument("--trial-auth", action="store_true", help="Stage one-shot account and login log observers")
    ap.add_argument("--unixnu-out", type=Path, default=UNIXNU_DIR / "out")
    ap.add_argument("--unique-chip-id", default="00000001")
    ap.add_argument("--memory-mib", choices=(6144, 12256), type=int, help="Fixed Q8B memory span for M4")
    ap.add_argument("--out-dir", type=Path, default=None)
    args = ap.parse_args()

    out_dir = args.out_dir or (REPO_ROOT / "build" / "stage" / args.profile)
    out_dir.mkdir(parents=True, exist_ok=True)
    if not args.kernel.is_file():
        raise SystemExit(f"missing kernel: {args.kernel}")
    if not args.vroot.is_file():
        raise SystemExit(f"missing vroot bundle: {args.vroot}")
    if "armcpu-spi-ipi=1" in args.boot_args.split():
        raise SystemExit("REFUSED: armcpu-spi-ipi=1 is invalid on SC8280XP (max_intid=992)")
    if "native-ufs-coherent=0" not in args.boot_args.split():
        raise SystemExit("REFUSED: native-ufs-coherent=0 is required to keep CB[0] bypass read-only")

    m4 = args.profile == "m4-init"
    if args.usb_host and not m4:
        raise SystemExit("M4_USB=1 requires the m4-init profile for a resident image")
    if (args.trial_bootlog or args.trial_account or args.trial_auth) and (
            args.profile != "m3b-resume" or args.boot_mode != "oneshot"):
        raise SystemExit("Diagnostic jobs require a one-shot M3b resume trial")
    persistent = args.profile.startswith("m3b-") or m4
    if m4 and args.boot_mode != "auto":
        raise SystemExit("The standalone M4 profile requires auto boot")
    if persistent:
        if not args.data_ramdisk or not args.mount_runtime or args.trust_cache:
            raise SystemExit("Persistent Data requires a packed seed and the mount runtime's own trust cache")
        with args.data_ramdisk.open("rb") as stream:
            header = stream.read(24)
            if header != struct.pack("<8sIIQ", b"DBRDISK1", 1, 4096, 10 * 1024**3):
                raise SystemExit("Q8B M3b requires a 10 GiB DBRDISK1 seed with 4 KiB pages")
            seed = header + stream.read()
        data_uuid = unixnu_runtime.seed_uuid(UNIXNU_DIR, SimpleNamespace(read_bytes=lambda: seed))
        kernel = args.kernel.read_bytes()
        if data_uuid.encode() not in kernel:
            raise SystemExit("M3b kernel was built for a different Data volume")
        if args.trial_auth:
            m4_standalone.validate_auth_kernel(kernel)
        if args.profile in ("m3b-init", "m4-init") and b"data-init-empty" not in kernel:
            raise SystemExit("Run make m3b-kernel to build the blank-only Data initializer")
        if any(a.startswith(("data-reset=", "log-reserve=")) for a in args.boot_args.split()):
            raise SystemExit("M3b must preserve existing overlays")
        args.boot_args += " log-reserve=1024 apfs-boot-shim=1"
        if m4:
            m4_standalone.validate_kernel(kernel, usb_host=args.usb_host)
            # Leave the GOP exclusively to the compositor after serial handoff.
            args.boot_args = args.boot_args.replace("vc-text=1", "vc-text=0")
            args.boot_args += " " + m4_standalone.GRAPHICS_ARGS
            if args.usb_host:
                args.boot_args += " q8b-usb=1"
            m4_standalone.validate_boot_args(args.boot_args, usb_host=args.usb_host)
    elif args.mount_runtime:
        raise SystemExit("The APFS runtime requires a persistent Data profile")

    # An interrupted staging cannot be mistaken for the last complete payload.
    (out_dir / "manifest.json").unlink(missing_ok=True)
    for stale in ("scratch-data.img", "kernel.macho.gpuaddon", "kernel.macho.trustcache.json"):
        (out_dir / stale).unlink(missing_ok=True)
    if persistent:
        (out_dir / "kernel.macho").write_bytes(kernel)
        (out_dir / "scratch-data.img").write_bytes(seed)
        del kernel, seed
    else:
        shutil.copyfile(args.kernel, out_dir / "kernel.macho")
    shutil.copyfile(args.vroot, out_dir / "kernel.macho.vroot")

    trust_out = out_dir / "kernel.macho.trustcache"
    runtime = args.mount_runtime
    if runtime:
        args.trust_cache = runtime / trust_out.name
        shutil.copyfile(runtime / "kernel.macho.gpuaddon", out_dir / "kernel.macho.gpuaddon")
    if args.trust_cache is not None:
        if not args.trust_cache.is_file():
            raise SystemExit(f"missing trust cache: {args.trust_cache}")
        shutil.copyfile(args.trust_cache, trust_out)
        if m4:
            m4_standalone.validate_runtime(out_dir, runtime / "original.trustcache")
        elif runtime:
            m4_standalone.validate_sidecars((out_dir / "kernel.macho.gpuaddon").read_bytes(),
                                             trust_out.read_bytes(), activation=args.trial_bootlog,
                                             login=args.trial_account, auth=args.trial_auth)
    else:
        ipsw_tcs = [
            IPSW_DIR / "141-22106-021.dmg.trustcache",
            IPSW_DIR / "141-22145-021.dmg.aea.trustcache",
            IPSW_DIR / "141-22233-021.dmg.aea.trustcache",
        ]
        for tc in ipsw_tcs:
            if not tc.is_file():
                raise SystemExit(f"missing IPSW trust cache: {tc}")
        subprocess.run(
            [sys.executable, str(UNIXNU_DIR / "scripts" / "bundle-ipsw-trust.py"), str(trust_out), *[str(p) for p in ipsw_tcs]],
            check=True,
        )

    has_data = args.data_ramdisk is not None
    if has_data and not persistent:
        if not args.data_ramdisk.is_file():
            raise SystemExit(f"missing data ramdisk: {args.data_ramdisk}")
        shutil.copyfile(args.data_ramdisk, out_dir / "scratch-data.img")

    ctx_args = SimpleNamespace(
        command="payload",
        config=None,
        device=str(BOARD_DIR),
        out=str(args.unixnu_out.resolve()),
        target=None,
        jobs=None,
        os=None,
        local_module=None,
        local=None,
    )
    ctx = config.Context(ctx_args)
    if args.memory_mib:
        # The tested 16 GiB board has a separate bank at 0x800000000.
        # Use only the lower contiguous window. DarwinBoot constructs the
        # exclusion list from the final EFI map after allocating the image.
        adt_config = ctx.board["payload"]["adt"]
        if (args.profile != "m3b-resume" or args.boot_mode != "oneshot" or
                "window-auto=0" not in args.boot_args.split() or
                adt_config.get("owned_memory_excluded_ranges") != 64):
            raise SystemExit("Memory trials require Q8B one-shot mode and EFI range exclusions")
        adt_config["owned_memory_size"] = hex(args.memory_mib << 20)
    dtb = devicetree.compile_hardware(ctx)
    adt = devicetree.generate(
        dtb,
        ctx.board,
        unique_chip_id=args.unique_chip_id,
        data=has_data,
        trust=True,
        addon=bool(runtime),
        root_policies=True,
    )
    adt_path = out_dir / "kernel.macho.adt"
    adt_path.write_bytes(adt)

    # Verify AdtSidecarConsistency invariant (BootPipelineLifecycle.tla)
    mm_keys = memory_map_keys(adt, args.memory_mib)
    expected_keys = {"TrustCache", "RootPolicies"}
    if runtime:
        expected_keys.add("GpuAddon")
    if has_data:
        expected_keys.add("PackedRAMDisk" if ctx.board["payload"]["adt"].get("packed_data_ramdisk") else "RAMDisk")
    if mm_keys != expected_keys:
        raise SystemExit(f"ADT memory-map mismatch: got {sorted(mm_keys)}, expected {sorted(expected_keys)}")
    if (out_dir / "kernel.macho.gpuaddon").exists() != ("GpuAddon" in mm_keys):
        raise SystemExit("ADT GpuAddon sidecar parity violated")
    if (out_dir / "scratch-data.img").exists() != has_data:
        raise SystemExit("ADT Data sidecar parity violated")

    (out_dir / "BOOT_ARGS.TXT").write_text(args.boot_args.strip() + "\n", encoding="utf-8")
    flag_name = "AUTO_BOOT.FLAG" if args.boot_mode == "auto" else "BOOT_XNU.FLAG"
    other_flag = "BOOT_XNU.FLAG" if flag_name == "AUTO_BOOT.FLAG" else "AUTO_BOOT.FLAG"
    (out_dir / other_flag).unlink(missing_ok=True)
    (out_dir / flag_name).write_text("1", encoding="utf-8")

    files = {}
    for name in ("kernel.macho", "kernel.macho.adt", "kernel.macho.trustcache", "kernel.macho.vroot", "BOOT_ARGS.TXT", flag_name):
        p = out_dir / name
        files[name] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}
    if has_data:
        p = out_dir / "scratch-data.img"
        files["scratch-data.img"] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}
    if runtime:
        p = out_dir / "kernel.macho.gpuaddon"
        files[p.name] = {"bytes": p.stat().st_size, "sha256": sha256_file(p)}

    manifest = {
        "profile": args.profile,
        "boot_mode": args.boot_mode,
        "flag_file": flag_name,
        "boot_args": args.boot_args.strip(),
        "adt_memory_map": sorted(mm_keys),
        "unique_chip_id": args.unique_chip_id,
        "files": files,
    }
    if runtime:
        manifest["original_trustcache"] = sha256_file(runtime / "original.trustcache")
        manifest["data_volume_uuid"] = data_uuid
    if args.memory_mib:
        manifest["memory_mib"] = args.memory_mib
    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    print(f"[stage] PASS: {out_dir} (memory-map={sorted(mm_keys)})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
