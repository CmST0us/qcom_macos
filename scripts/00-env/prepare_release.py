"""Populate a Q8B checkout from pinned sources and the original release inputs."""
import argparse
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
SCRIPTS = ROOT / "scripts"
sys.path[:0] = [str(SCRIPTS / name) for name in ("00-env", "lib", "20-kernel")]

import adreno_firmware
import adsp_firmware
import dependencies
import iris_firmware
import installer_tool_sources
from build_graph import Digests
from build_plan import IPSW, UNIXNU
from prepare_unixnu import ensure_directory
from ufs_layout import ARCHIVE, LOADER, TOOL_PINS

EDL_URL = "https://github.com/strongtz/edl-ng/releases/download/v1.6.0/edl-ng-dist.zip"
# The upstream profile pins the decompressed kernel and three volume images.
# Pin the remaining small 26C5035r IPSW members here, including on cache hits.
IPSW_FILES = {
    "DeviceTree.k114cap.im4p": "7810505c5da4894725aed79b21ba673d651fc9fddaf04aafce58ab6f8cd65797",
    "141-22106-021.dmg.trustcache": "ec5028bf90a6341a267f37356573a007fdbb9b5a2574eb9eae019715b589523c",
    "141-22145-021.dmg.aea.trustcache": "613d7972025f35c9b22993032fb4643fc7d9df9253778d6cd0734af9a19dff99",
    "141-22233-021.dmg.aea.trustcache": "6bc49e0dffade1c61401fd3e087636627f1ae7eca26df9b8890b1cb78ffb2963",
}


def board_files(transport="edl"):
    usb = runpy.run_path(str(SCRIPTS / "10-firmware/usb-fastboot.py"))["BLOBS"]
    intel = runpy.run_path(str(ROOT / "board/scripts/qcom_macos_ax210_fw.py"))["AX210_BLOBS"]
    files = {
        **{Path("q8b-adreno") / name: pin for name, (_, pin) in adreno_firmware.FIRMWARE.items()},
        **{Path("q8b-ax210") / name: pin for name, pin in intel.values()},
        Path("q8b-video") / iris_firmware.NAME: iris_firmware.SHA256,
        **{Path("q8b-usb") / name: pin for name, (_, pin) in usb.items()},
    }
    if transport != "tcp":
        files[Path("q8b-261015") / LOADER] = TOOL_PINS[LOADER]
    return files


def verify(path, expected):
    if path.is_symlink() or not path.is_file() or Digests().file(path, path.stat()) != expected:
        raise ValueError(f"文件类型或 SHA-256 不符，请核对 {path}")


def import_files(source, destination, pins):
    """Check the published bytes on reuse. Publish new files only after checking the copy."""
    missing = [source / name for name in pins if not (destination / name).exists()
               and not (source / name).is_file()]
    if missing:
        raise ValueError("缺少原件，请核对 --firmware-dir 和 --system-dir\n  " + "\n  ".join(map(str, missing)))
    destination.mkdir(parents=True, exist_ok=True)
    for name, digest in pins.items():
        target = destination / name
        ensure_directory(destination, Path(name).parent)
        if target.exists() or target.is_symlink():
            verify(target, digest)
            continue
        with tempfile.TemporaryDirectory(dir=target.parent) as scratch:
            candidate = Path(scratch) / target.name
            # Use a copy-on-write clone where the source volume supports it.
            if sys.platform == "darwin":
                subprocess.run(["cp", "-c", (source / name).resolve(), candidate], check=True)
            else:
                shutil.copyfile(source / name, candidate)
            verify(candidate, digest)
            os.link(candidate, target)
    print(f"[prepare] 已核验 {len(pins)} 份原件  {destination}", flush=True)


def prepare_edl():
    path = ensure_directory(ROOT, Path("docker/vendor")) / ARCHIVE
    if path.exists() or path.is_symlink():
        verify(path, TOOL_PINS[ARCHIVE])
        return
    with tempfile.TemporaryDirectory(dir=path.parent) as scratch:
        candidate = Path(scratch) / ARCHIVE
        subprocess.run(["curl", "-q", "-fLsS", "--retry", "3", "--connect-timeout", "20",
                        "--max-time", "300", "-o", candidate, EDL_URL], check=True)
        verify(candidate, TOOL_PINS[ARCHIVE])
        os.link(candidate, path)


def fetch_feeds(ctx):
    from unixnu import feeds

    modules = feeds.resolve(ctx)
    locked = feeds.lock_read(ctx)
    requested = {m.name: feeds.pinned_revision(ctx, m, locked) for m in modules.values() if m.origin == "git"}
    if requested != locked or "edk2" not in locked:
        raise ValueError("上游源码与 board/unixnu.lock 不一致，请核对版本与本地覆盖项")
    # The upstream fetch command can rewrite the board lock. Use its fetch
    # primitive and compare the complete set of resolved commits instead.
    if feeds.fetch(ctx, modules) != locked:
        raise ValueError("下载的源码与 board/unixnu.lock 不一致")
    for module in modules.values():
        if module.origin == "git":
            dependencies.prepare_feed(module.path, locked[module.name], module.source.get("submodules"))
    return modules["refer", "edk2"].path


def build_darwinboot(edk):
    from unixnu.util import clang_bin, git

    tools = edk / "BaseTools"
    conf = ensure_directory(ROOT, Path("build/darwinboot/Conf"))
    for name in ("target", "tools_def", "build_rule"):
        shutil.copyfile(tools / "Conf" / (name + ".template"), conf / (name + ".txt"))
    epoch = git(UNIXNU / "drivers/DarwinBoot", "log", "-1", "--format=%ct").strip()
    env = dict(os.environ, UNIXNU_EDK2=str(edk), CONF_PATH=str(conf), CLANG_BIN=clang_bin(conf.parent / "llvm"),
               TARGET="DEBUG", SOURCE_DATE_EPOCH=epoch, JOBS="6")
    subprocess.run(["make", "-C", tools / "Source/C", "-j" + env["JOBS"]], env=env, check=True)
    subprocess.run(["bash", "scripts/build-darwinboot.sh"], cwd=UNIXNU, env=env, check=True)


def prepare_system(system_dir):
    from extract_raw_windows import DMGS, inputs
    from unixnu import cli

    profile, _, _ = inputs()
    images = {name: profile["root"][kind.lower() + "_image_sha256"] for kind, name in DMGS.items()}
    import_files(system_dir, ensure_directory(ROOT, IPSW), images)
    ctx = cli.Context(cli.parser().parse_args(["ipsw", "fetch", "-D", "board", "--out", str(UNIXNU / "out")]))
    edk = fetch_feeds(ctx)
    assets = {**IPSW_FILES, "kernelcache.decompressed": profile["kernel"]["prelink"]["kernelcache_sha256"]}
    if any(not (IPSW / name).is_file() for name in assets):
        cli.cmd_ipsw(ctx)
    for name, digest in assets.items():
        verify(IPSW / name, digest)
    build_darwinboot(edk)


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--firmware-dir", required=True, type=Path)
    parser.add_argument("--system-dir", required=True, type=Path)
    parser.add_argument("--transport", choices=("edl", "cable", "tcp"), default="edl")
    args = parser.parse_args()
    if sys.platform != "darwin" or sys.version_info < (3, 11):
        raise ValueError("请在 macOS 上使用 Python 3.11+ 运行准备命令，推荐 QCOM_MACOS_PYTHON=python3.13")
    os.chdir(ROOT)
    downloads = Path(os.environ.get("QCOM_MACOS_DL_DIR") or ROOT / "dl").resolve()
    inputs = board_files(args.transport)
    adsp = Path("q8b-audio") / adsp_firmware.NAME
    if (args.firmware_dir / adsp).is_file():
        inputs[adsp] = adsp_firmware.SHA256
    import_files(args.firmware_dir, downloads, inputs)
    adsp_firmware.stage(downloads / adsp)
    dependencies.prepare_dependencies()
    if args.transport != "tcp":
        prepare_edl()
    installer_tool_sources.prepare(cable=args.transport != "tcp")
    # Import the pinned upstream Python modules only after source verification.
    sys.path.insert(0, str(ROOT / UNIXNU / "scripts"))
    from unixnu.util import Error
    try:
        prepare_system(args.system_dir)
    except Error as error:
        raise ValueError(str(error)) from error
    # A small, clean RAM workspace belongs to Recovery. Only the board formats the real Data volume.
    seed = Path("q8b-data-seed/data.dbr")
    if not (downloads / seed).is_file():
        if (args.firmware_dir / seed).is_file():
            source = args.firmware_dir / seed
            import_files(args.firmware_dir, downloads, {seed: Digests().file(source, source.stat())})
        else:
            env = dict(os.environ, QCOM_MACOS_DL_DIR=str(downloads), QCOM_MACOS_PYTHON=sys.executable)
            for key in ("QCOM_MACOS_DATA_RAMDISK", "QCOM_MACOS_LAB_USER", "QCOM_MACOS_LAB_PASSWORD", "QCOM_MACOS_DATA_GIB"):
                env.pop(key, None)
            subprocess.run(["bash", "scripts/30-storage/make-data-seed.sh"], env=env, check=True)
    print(f"[prepare] PASS  transport={args.transport}")


if __name__ == "__main__":
    try:
        main()
    except (dependencies.DependencyError, OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"[prepare] {error}")
