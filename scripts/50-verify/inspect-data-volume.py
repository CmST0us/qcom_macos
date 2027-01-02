#!/usr/bin/env python3
"""每次 signin 采集后、下次启动前，按 --tag 核对持久 Data，保存脱敏的 volume-state.json。"""

import argparse
from contextlib import suppress
import hashlib
import importlib
import json
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tempfile
import zlib


SCRIPTS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(SCRIPTS / folder) for folder in ("lib", "40-deploy", "50-verify")]
import apfs_data_forensics  # noqa: E402
from resident_package_policy import ACCOUNT_JOB, ACCOUNT_PROGRAM, LOGINLOG_JOB, LOGINLOG_PROGRAM  # noqa: E402

device = importlib.import_module("dualboot-trial-device")
signin = importlib.import_module("verify-two-boot-signin")
SERVICES = {
    "renderd": ("Library/GPUBundles/XnuCpuMetal.bundle/Contents/Helpers/QcomMacosRender",
                "org.unixnu.QcomMacos.renderd"),
    "account": (ACCOUNT_PROGRAM, ACCOUNT_JOB),
    "loginlog": (LOGINLOG_PROGRAM, LOGINLOG_JOB),
}


def entry(root, relative):
    """只读挂载上逐级 lstat，拒绝经中间软链或嵌套挂载访问其他目录。"""
    target = root / relative
    filesystem = root.lstat().st_dev
    path = root
    for part in Path(relative).parts:
        path = path / part
        try:
            info = path.lstat()
        except FileNotFoundError:
            return None
        if info.st_dev != filesystem or (path != target and not stat.S_ISDIR(info.st_mode)):
            raise ValueError("Data 路径跨卷或中间目录无效")
    return info


def regular(root, relative):
    info = entry(root, relative)
    return info is not None and stat.S_ISREG(info.st_mode)


def first_home(root):
    # 与 qcom_macos_account_check.c 的 FIRST_UID 一致。仅查看 Users 的直接子项。
    users = entry(root, "Users")
    if users is None:
        return None
    # 忽略属主的挂载可能把宿主 UID 映射成首个用户，先检查已知的系统目录。
    if not stat.S_ISDIR(users.st_mode) or users.st_uid != 0:
        raise ValueError("Users 目录或挂载属主信息异常")
    home = None
    for path in (root / "Users").iterdir():
        if path.name.startswith((".", "_")) or path.name.casefold() in {"shared", "guest", "deleted users"}:
            continue
        info = path.lstat()
        if info.st_dev != users.st_dev:
            raise ValueError("主目录跨卷")
        if stat.S_ISDIR(info.st_mode) and info.st_uid == 501:
            if home is not None:
                raise ValueError("首个用户的主目录不唯一")
            home = dict(uid=info.st_uid, gid=info.st_gid, mode=f"{stat.S_IMODE(info.st_mode):04o}",
                        file_id=info.st_ino)
    return home


def template_counts(root):
    relative = "Library/User Template"
    template = entry(root, relative)
    if template is None:
        return None
    if not stat.S_ISDIR(template.st_mode):
        raise ValueError("用户模板根目录无效")
    counts = dict(regular=0, symlinks=0)
    pending = [(root / relative, 0)]
    while pending:
        directory, depth = pending.pop()
        for path in directory.iterdir():
            info = path.lstat()
            if info.st_dev != template.st_dev:
                raise ValueError("用户模板跨卷")
            if stat.S_ISLNK(info.st_mode):
                counts["symlinks"] += 1
            elif stat.S_ISREG(info.st_mode):
                counts["regular"] += 1
            elif stat.S_ISDIR(info.st_mode):
                if depth >= 32:
                    raise ValueError("用户模板超出挂载工具的遍历深度")
                pending.append((path, depth + 1))
    return counts


def metadata(root):
    if not stat.S_ISDIR(root.lstat().st_mode) or not os.statvfs(root).f_flag & os.ST_RDONLY:
        raise ValueError("需要只读 Data 挂载")
    services = {}
    for name, (program, job) in SERVICES.items():
        services[name] = dict(helper=regular(root, program),
                              launch_daemon=regular(root, f"Library/LaunchDaemons/{job}.plist"))
    return dict(first_home=first_home(root), setup_done=regular(root, "private/var/db/.AppleSetupDone"),
                user_template=template_counts(root), services=services)


def check_current(trial, header):
    if device.shell("cat /proc/sys/kernel/random/boot_id") != trial["boot_id_after"]:
        raise ValueError("Ubuntu 启动标识已变化")
    if device.read_blocks(device.STORE, 1 + device.BITMAP) != header:
        raise ValueError("当前 Data 头部或位图与采集不符")
    if device.store_digest() != trial["store_after"]:
        raise ValueError("当前 Data 全区摘要与采集不符")


def collect(tag):
    trial = signin.manifest(tag)
    if (f"build-tag={tag}" not in trial["boot_args"].split() or trial["boot_id"] == trial["boot_id_after"]
            or trial["store_before"] == trial["store_after"]):
        raise ValueError("缺少独立的 signin 启动或持久化变更")
    capture = signin.CAPTURES / tag
    store = capture / "store.bin"
    info = store.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size != (1 + device.BITMAP) * device.BLOCK:
        raise ValueError("采集缺少完整的 Data 头部和位图")
    header = store.read_bytes()
    if (device.store_state(trial, header) != "data-resume"
            or struct.unpack_from("<I", header, 56)[0] != trial["store_generation"]):
        raise ValueError("Data 未初始化或代次不符")
    if device.inspect_board() != trial["boot_after"]:
        raise ValueError("Ubuntu 引导顺序与采集不符")
    device.check_fixed()
    check_current(trial, header)
    seed = Path(os.environ.get("QCOM_MACOS_DATA_RAMDISK") or device.TOP / "dl/q8b-data-seed/data.dbr")
    work = Path(tempfile.mkdtemp(prefix="qcom-macos-volume-"))
    image = work / "data.img"
    try:
        apfs_data_forensics.restore(image, seed, trial["seed_identity"], header, device.ADB,
                               device.STORE - device.USER_FIRST)
        check_current(trial, header)
        with apfs_data_forensics.volume(image) as root:
            state = metadata(root)
    finally:
        # detach 失败时，递归清理会遍历仍挂载的 Data。只回收本地镜像和空目录。
        image.unlink(missing_ok=True)
        with suppress(FileNotFoundError):
            (work / "data-ro").rmdir()
        work.rmdir()
    state.update(tag=tag, boot_id_after=trial["boot_id_after"], store_after=trial["store_after"],
                 header_sha256=hashlib.sha256(header).hexdigest(), store_generation=trial["store_generation"])
    result = capture / "volume-state.json"
    with tempfile.TemporaryDirectory(dir=capture) as staging:
        pending = Path(staging) / result.name
        pending.write_text(json.dumps(state, indent=2) + "\n")
        pending.replace(result)
    return state


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--tag", required=True, help="当前 Ubuntu 恢复后的 signin 采集标签")
    args = parser.parse_args(argv)
    if sys.platform != "darwin":
        parser.error("只读 APFS 挂载需要 macOS")
    try:
        with device.trial_lock(device.TRIAL):
            state = collect(args.tag)
    except (OSError, subprocess.SubprocessError, ValueError, KeyError, TypeError, AttributeError,
            struct.error, zlib.error) as exc:
        # 文件系统及子进程异常可能携带目录名、宿主路径或 ADB 参数。
        detail = str(exc) if type(exc) is ValueError else "采集、板端核对或只读挂载失败"
        print(f"[APFS Data] {detail}", file=sys.stderr)
        return 1
    print(json.dumps(state, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
