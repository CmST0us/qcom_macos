#!/usr/bin/env python3
"""Download & decrypt IPSW OS/SystemOS/App DMGs via UniXNU and dump raw windows into build/raw-windows/."""
import hashlib
import sys
from pathlib import Path
from types import SimpleNamespace

REPO_ROOT = Path(__file__).resolve().parents[2]
UNIXNU_DIR = REPO_ROOT / "third_party" / "UniXNU"
BOARD_DIR = REPO_ROOT / "board"
OUT_DIR = REPO_ROOT / "build" / "raw-windows"

sys.path.insert(0, str(UNIXNU_DIR / "scripts"))
from unixnu import config, ipsw, userdata  # noqa: E402


def make_args():
    ns = SimpleNamespace(
        command="userdata",
        config=None,
        device=str(BOARD_DIR),
        os=None,
        out=str(UNIXNU_DIR / "out"),
        jobs=None,
        local=None,
        local_module=None,
        uefi=None,
        clang_bin=None,
        edk2=None,
        kernel_sdk=None,
        kernel_tools=None,
        kernelcache=None,
        skip_prelink=False,
        skip_preflight=False,
        kernel=None,
        kernel_arg=None,
        boot_menu_theme=None,
        trust_cache=None,
        owner_trust_cache=None,
        skip_setup=False,
        data_ramdisk=None,
        init_data=False,
        gpu_addon=None,
        gpu_backend=None,
        unique_chip_id=None,
        ipsw=None,
        dry_run=False,
        object=[],
        target=None,
    )
    for kind in config.LOCAL_KINDS:
        setattr(ns, f"local_{kind}", None)
    return ns


def main() -> int:
    ctx = config.Context(make_args())
    src = ipsw.Ipsw(ctx)
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    expected = ctx.board["root"]
    for win in ctx.board["userdata"]["windows"]:
        name = win["name"]
        comp = win["component"]
        print(f"=== Extracting {name} ({comp}) ===", flush=True)
        dmg = src.disk_image(comp)
        size = userdata.image_size(dmg)
        raw_path = OUT_DIR / f"{name}.raw"
        digest = hashlib.sha256()
        done = 0
        with raw_path.open("wb") as out:
            for chunk in userdata.disk_blocks(dmg, size):
                digest.update(chunk)
                out.write(chunk)
                done += len(chunk)
        got_sha = digest.hexdigest()
        want_sha = expected[f"{name.lower()}_image_sha256"]
        want_uuid = expected[f"{name.lower()}_volume_uuid"]
        print(f"{name}: {done} bytes, dmg={dmg.name}, sha256={got_sha}", flush=True)
        if got_sha != want_sha:
            raise SystemExit(f"SHA256 MISMATCH for {name}: got {got_sha}, expected {want_sha}")
        print(f"{name}: PASS SHA256 matches {want_uuid}", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
