#!/usr/bin/env python3
"""为已确认许可的全新 Q8B 安装生成一次性私有 Data 镜像。

默认由 UniXNU 在终端询问管理员信息。兼容预置跳过设置助理，登录仍需密码，
上游账户不含 Secure Token。仅将输出用于本次安装的可写 Data 差分。
"""
import argparse
from contextlib import contextmanager, redirect_stderr, redirect_stdout
import getpass
import importlib.util
import json
import os
from pathlib import Path
import plistlib
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from uuid import UUID
import warnings

SCRIPTS = Path(__file__).resolve().parents[1]
ROOT = SCRIPTS.parent
MAKER = ROOT / "third_party/UniXNU/scripts/make-macos-data-seed.py"
if __name__ == "__main__":
    sys.dont_write_bytecode = True
sys.path[:0] = [str(SCRIPTS / "30-storage"), str(SCRIPTS / "lib")]
from ufs_layout import FULL  # noqa: E402

growth = importlib.import_module("grow-data-seed")


def load_maker():
    # Only the pinned scripts supply macos_account and the home/setup policy.
    saved_path, saved_flag = sys.path.copy(), sys.dont_write_bytecode
    try:
        sys.dont_write_bytecode = True
        sys.path.insert(0, str(MAKER.parent))
        spec = importlib.util.spec_from_file_location("macos_data_seed", MAKER)
        module = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(module)
        return module
    finally:
        sys.path[:] = saved_path
        sys.dont_write_bytecode = saved_flag


maker = load_maker()
TEMPLATE_GIB = 3  # Smallest whole-GiB input accepted by the pinned macOS seed tool.
USER_TEMPLATE = Path(maker.USER_TEMPLATE)
HOME_PARTS = ("Non_localized", "English.lproj")
NODE = Path(maker.DSLOCAL)
SETUP = Path("private/var/db/.AppleSetupDone")
PREFERENCES = Path(maker.LOGINWINDOW_PREFS)
MANAGED = Path(maker.SETUP_SKIP)


class InstallError(ValueError):
    """Only fixed, non-personal diagnostics may be displayed."""


class Parser(argparse.ArgumentParser):
    def error(self, message):
        # argparse normally reproduces rejected arguments, including NAME:PASSWORD.
        super().error("参数无效，请用 --help 查看个人安装参数")


def valid_name(name):
    return (isinstance(name, str) and re.fullmatch(r"[A-Za-z][A-Za-z0-9_.-]{0,31}", name)
            and name.lower() not in {"root", "daemon", "nobody", "guest", "shared"})


def unique_fields(pairs):
    record = dict(pairs)
    if len(record) != len(pairs):
        raise InstallError("账户 JSON 有重复字段")
    return record


def account_input(user, user_stdin, *, interactive=False):
    if user_stdin:
        if sys.stdin.isatty():
            raise InstallError("--user-stdin 只接受非终端输入")
        record = json.load(sys.stdin, object_pairs_hook=unique_fields)
        if not isinstance(record, dict) or record.keys() - {"name", "real_name", "password"}:
            raise InstallError("账户 JSON 字段无效")
    elif user is not None:
        if not valid_name(user):
            raise InstallError("登录短名无效")
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            password = getpass.getpass("新管理员密码（隐藏输入） ")
            if not password or password != getpass.getpass("再次输入密码 "):
                raise InstallError("需要两次输入一致的非空密码")
        record = {"name": user, "password": password}
    elif interactive:
        args = argparse.Namespace(user=None, user_stdin=False, interactive_user=True,
                                  real_name=None, skip_setup=True, auto_login=False)
        with warnings.catch_warnings():
            warnings.simplefilter("error", getpass.GetPassWarning)
            maker.read_account(Parser(), args)
        name, password = args.user.split(":", 1)
        record = dict(name=name, real_name=args.real_name, password=password)
    else:
        return None
    name, password = record.get("name"), record.get("password")
    display = record.get("real_name", name)
    if (not valid_name(name) or not isinstance(password, str) or not password or "\0" in password
            or not isinstance(display, str) or not display.strip() or any(ord(c) < 32 for c in display)):
        raise InstallError("个人账户输入无效")
    return record


def make_template(image, path, volume, record):
    command = [sys.executable, "-E", "-s", "-S", "-B", "-Werror::getpass.GetPassWarning",
               str(MAKER), str(image), str(path), "--gib", str(TEMPLATE_GIB),
               "--volume-uuid", volume, "--skip-setup"]
    if record is None:
        command.append("--interactive-user")
        options = dict(stdin=subprocess.DEVNULL)
    else:
        command.append("--user-stdin")
        options = dict(input=json.dumps(record).encode("ascii"))
    # The interactive maker opens its controlling terminal itself. Only the
    # maker receives the private pipe. Its subprocess diagnostics stay private.
    try:
        subprocess.run(command, check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       env={"PATH": os.confstr("CS_PATH"), "TMPDIR": str(path.parent)}, **options)
    except subprocess.CalledProcessError:
        raise InstallError("上游个人制卷失败，请核对终端输入、系统镜像与属主权限") from None
    if record is not None:
        return record["name"], record.get("real_name", record["name"])
    return None


def entry(root, relative):
    """Never follow a link, including when checking for a missing destination."""
    info = root.lstat()
    relative = Path(relative)
    if not stat.S_ISDIR(info.st_mode) or relative.is_absolute() or ".." in relative.parts:
        raise InstallError("目录根无效或路径越界")
    device = info.st_dev
    path, parts = root, relative.parts
    for index, part in enumerate(parts):
        path = path / part
        try:
            info = path.lstat()
        except FileNotFoundError:
            return None
        if (info.st_dev != device or stat.S_ISLNK(info.st_mode)
                or (index < len(parts) - 1 and not stat.S_ISDIR(info.st_mode))):
            raise InstallError("安装目录包含软链、非目录父项或跨卷路径")
    return info


def require_file(root, relative, uid, mode=None):
    info = entry(root, relative)
    if (not info or not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or info.st_uid != uid
            or (uid == 0 and mode is not None and info.st_gid != 0)
            or info.st_mode & 0o022 or (mode is not None and stat.S_IMODE(info.st_mode) != mode)):
        raise InstallError("Data 普通文件、属主或权限无效")


def read_plist(root, relative, mode=None):
    require_file(root, relative, 0, mode)
    data, _ = growth.read_regular(root / relative, 1 << 20)
    record = plistlib.loads(data)
    if not isinstance(record, dict):
        raise InstallError("Data 记录格式无效")
    return record


def validate_permissions(data):
    # add_home strips the leading slash from Apple's home-relative paths
    # and calls chmod on the result. Validate before giving it any paths.
    rules = plistlib.loads(data)
    if not isinstance(rules, list):
        raise InstallError("用户模板权限表格式无效")
    for rule in rules:
        if not isinstance(rule, dict) or not isinstance(rule.get("Paths", []), list):
            raise InstallError("用户模板权限条目无效")
        paths = rule.get("Paths", [])
        for path in paths:
            if (not isinstance(path, str) or "\0" in path or "\\" in path
                    or path.startswith("//") or ".." in Path(path).parts):
                raise InstallError("用户模板权限路径越界")
        if rule.get("Command") == "CHMOD":
            mode = rule.get("Argument")
            if (not isinstance(mode, str) or not re.fullmatch(r"0?1?[0-7]{3}", mode)
                    or not paths or any(not Path(p.lstrip("/")).parts for p in paths)):
                raise InstallError("用户模板 CHMOD 目标或模式无效")


def template_files(root):
    """Check both source trees, including empty directories and zero-byte files."""
    contents = {}
    for part in HOME_PARTS:
        base = USER_TEMPLATE / part
        info = entry(root, base)
        if not info or not stat.S_ISDIR(info.st_mode):
            raise InstallError("缺少同版 IPSW 的用户模板目录")
        pending = [base]
        while pending:
            directory = pending.pop()
            for child in (root / directory).iterdir():
                relative = directory / child.name
                info = entry(root, relative)
                if info is None:
                    raise InstallError("读取期间用户模板发生变化")
                if stat.S_ISDIR(info.st_mode):
                    pending.append(relative)
                elif not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
                    raise InstallError("用户模板只能包含单链接普通文件和目录")
                # The English overlay wins, exactly as in add_home.
                contents[relative.relative_to(base)] = child
    return contents


def stage_template(root, work):
    # Never pass a caller-mutable tree or a link back to the host to ditto.
    staged = work / "template"
    permissions = USER_TEMPLATE / "__permissions.plist"
    try:
        entry(root, permissions)
        if root.resolve(strict=True) / USER_TEMPLATE in work.parents:
            raise InstallError("私有输出目录不能位于用户模板内")
        data, _ = growth.read_regular(root / permissions, 1 << 20)
        validate_permissions(data)
        template_files(root)
        (staged / USER_TEMPLATE).mkdir(parents=True)
        (staged / permissions).write_bytes(data)
        for part in HOME_PARTS:
            relative = USER_TEMPLATE / part
            shutil.copytree(root / relative, staged / relative, symlinks=True)
        template_files(staged)
    except InstallError:
        raise
    except (OSError, ValueError, plistlib.InvalidFileException):
        raise InstallError("无法安全读取同版用户模板或 __permissions.plist") from None
    return staged


def verify_tree(root, *, personal, expected=None):
    if entry(root, maker.KCPASSWORD) is not None:
        raise InstallError("拒绝自动登录配置")
    if entry(root, PREFERENCES) is not None:
        prefs = read_plist(root, PREFERENCES)
        if any(key.casefold().startswith("autologin") for key in prefs):
            raise InstallError("拒绝自动登录偏好")
    homes = entry(root, "Users")
    users = NODE / "users"
    directory = entry(root, users)
    if (not homes or not directory or homes.st_uid or directory.st_uid
            or not stat.S_ISDIR(homes.st_mode) or not stat.S_ISDIR(directory.st_mode)):
        raise InstallError("Data 用户目录或挂载属主无效")
    accounts = []
    for file in (root / users).iterdir():
        if file.suffix != ".plist":
            continue
        relative = users / file.name
        record = read_plist(root, relative)
        if not personal and expected and any(alias.casefold() == expected[0].casefold()
                                             for alias in record.get("name", [])):
            raise InstallError("登录短名与已有系统账户冲突")
        uid, = record["uid"]
        if int(uid) >= 500:
            accounts.append((relative, record))
    owned = [p.name for p in (root / "Users").iterdir() if p.lstat().st_uid == 501]
    if not personal:
        if accounts or owned or entry(root, SETUP) is not None or entry(root, MANAGED) is not None:
            raise InstallError("需要未配置账户的空白安装大卷")
        return
    if len(accounts) != 1:
        raise InstallError("需要唯一的个人管理员")
    relative, record = accounts[0]
    verify_admin(root, relative, record, owned, expected)


def verify_admin(root, relative, record, owned, expected):
    require_file(root, relative, 0, 0o600)
    name, = record["name"]
    display, = record["realname"]
    guid, = record["generateduid"]
    shadow, = record["ShadowHashData"]
    if (not valid_name(name) or not isinstance(display, str) or not display.strip()
            or (expected is not None and (name, display) != expected)
            or relative.stem != name or owned != [name] or not UUID(guid).int
            or record["uid"] != ["501"] or record["gid"] != ["20"]
            or record["home"] != [str(Path(os.sep) / "Users" / name)]
            or record["passwd"] != ["********"] or not isinstance(shadow, bytes) or not shadow
            or not any(item.startswith(";ShadowHash;") for item in record["authentication_authority"])):
        raise InstallError("管理员记录与个人模板不一致")
    for group in ("admin", "staff"):
        members = read_plist(root, NODE / "groups" / (group + ".plist"), 0o600)
        if (not isinstance(members["users"], list) or not isinstance(members["groupmembers"], list)
                or members["users"].count(name) != 1 or members["groupmembers"].count(guid) != 1):
            raise InstallError("管理员或 staff 组成员不一致")
    home = Path("Users") / name
    info = entry(root, home)
    if (not info or not stat.S_ISDIR(info.st_mode) or (info.st_uid, info.st_gid) != (501, 20)
            or stat.S_IMODE(info.st_mode) != 0o750):
        raise InstallError("个人主目录属主或权限无效")
    require_file(root, home / ".skipbuddy", 501)
    require_file(root, SETUP, 0, 0o644)
    if read_plist(root, MANAGED, 0o644).get("SkipSetupItems") != maker.SETUP_SKIP_ITEMS:
        raise InstallError("个人模板缺少初装设置")


def check_destinations(root, name):
    # add_user rewrites both group files. A pre-existing account, alias or
    # home must never be overwritten, even on a case-insensitive Data volume.
    for path in (NODE / "users" / (name + ".plist"), Path("Users") / name, SETUP, MANAGED):
        if entry(root, path) is not None:
            raise InstallError("个人账户、主目录或初装目标已存在")
    for group in ("admin", "staff"):
        read_plist(root, NODE / "groups" / (group + ".plist"))
    for path in (Path("Library"), MANAGED.parent, SETUP.parent, NODE / "groups", NODE / "users", Path("Users")):
        info = entry(root, path)
        if not info and path == MANAGED.parent:
            continue
        if not info or not stat.S_ISDIR(info.st_mode) or info.st_uid or info.st_mode & 0o022:
            raise InstallError("Data 初装目标目录或属主无效")


def personalize(root, template, record):
    name = record["name"]
    expected = name, record.get("real_name", name)
    verify_tree(root, personal=False, expected=expected)
    check_destinations(root, name)
    maker.write_root(root / SETUP, b"", 0o644)
    maker.add_user(root / NODE, name, record["password"], real_name=record.get("real_name"))
    settings = plistlib.dumps({"SkipSetupItems": maker.SETUP_SKIP_ITEMS}, fmt=plistlib.FMT_XML)
    maker.write_root(root / MANAGED, settings, 0o644)
    maker.add_home(template, root, name)
    # The upstream log cleanup may touch .fseventsd/no_log before removing it.
    for path in (".fseventsd", ".Spotlight-V100"):
        info = entry(root, path)
        if info and not stat.S_ISDIR(info.st_mode):
            raise InstallError("Data 临时日志目录无效")
    if entry(root, ".fseventsd/no_log"):
        require_file(root, ".fseventsd/no_log", 0)
    maker.remove_volume_logs(root)
    return expected


def verify_home(root, template, name):
    home = Path("Users") / name
    for relative, source in template_files(template).items():
        info = entry(root, home / relative)
        if not info or (info.st_uid, info.st_gid) != (501, 20):
            raise InstallError("个人主目录模板文件缺失或属主不匹配")
        if source.is_dir() and stat.S_ISDIR(info.st_mode):
            continue
        if (not stat.S_ISREG(info.st_mode) or info.st_nlink != 1 or not source.is_file()
                or info.st_size != source.stat().st_size or (root / home / relative).read_bytes() != source.read_bytes()):
            raise InstallError("个人主目录内容与同版模板不符")


@contextmanager
def mounted(raw, seed, *, writable, fsck=False):
    point = raw.parent / "mounted"
    point.mkdir()
    with growth.attach(raw, seed, writable=writable) as (store, reference):
        if fsck:
            raw_device = Path(os.sep) / "dev" / ("r" + store)
            subprocess.check_output(["fsck_apfs", "-n", str(raw_device)], timeout=180)
        container, = growth.query("diskutil", "apfs", "list", "-plist", reference)["Containers"]
        volume, = container["Volumes"]
        device = volume["DeviceIdentifier"]
        if (container["ContainerReference"] != reference or container["APFSContainerUUID"].upper() != seed.container
                or container["CapacityCeiling"] != seed.size
                or [p["DeviceIdentifier"] for p in container["PhysicalStores"]] != [store]
                or not re.fullmatch(reference + r"s[1-9][0-9]*", device)
                or volume["APFSVolumeUUID"].upper() != seed.volume or volume.get("MountPoint")):
            raise InstallError("Data 卷与临时映像不一致")
        try:
            mode = [] if writable else ["readOnly"]
            subprocess.check_output(["diskutil", "mount", *mode, "nobrowse", "-mountOptions",
                                     "owners,nodev,nosuid,noexec", "-mountPoint", str(point), device], timeout=90)
            info = growth.query("diskutil", "info", "-plist", str(point))
            if (info["DeviceIdentifier"] != device or info["ParentWholeDisk"] != reference
                    or info["MountPoint"] != str(point) or info["VolumeUUID"].upper() != seed.volume
                    or not os.path.ismount(point)):
                raise InstallError("挂载点与私有 Data 分身身份不匹配")
            if (info.get("GlobalPermissionsEnabled") is not True or info.get("WritableVolume") is not writable
                    or bool(os.statvfs(point).f_flag & os.ST_RDONLY) == writable):
                raise InstallError("Data 分身未启用 owners 或挂载读写状态不符")
            yield point
        except PermissionError:
            raise InstallError("无法按原属主访问 Data 目录服务或初装目标，请核对管理员授权") from None
        finally:
            if os.path.ismount(point):
                subprocess.check_output(["diskutil", "unmount", str(point)], timeout=90)
    if point.exists():
        point.rmdir()


def inspect_volume(work, seed, extents, *, personal, expected=None, template=None):
    # The M5 public package gate must also recognize the marker without mounting.
    configured = any(SETUP.name.encode() in bytes(data) for _, data in extents)
    if configured != personal:
        raise InstallError("空白安装卷与个人安装卷的初装标志不匹配")
    raw = work / ("verify.raw" if personal else "blank.raw")
    growth.unpack(raw, seed.size, extents)
    # Only the full OS path runs fsck on its packed result inside growth.grow.
    with mounted(raw, seed, writable=False, fsck=not personal or template is not None) as point:
        verify_tree(point, personal=personal, expected=expected)
        if personal and template is not None:
            verify_home(point, template, expected[0])
    return raw


def private_directory(output):
    parent = output.parent
    info = parent.lstat()
    if (not stat.S_ISDIR(info.st_mode) or stat.S_IMODE(info.st_mode) != 0o700
            or info.st_uid not in (os.geteuid(), int(os.environ.get("SUDO_UID", os.getuid())))):
        raise InstallError("输出目录须由调用者独占并具有 0700 权限")
    directory = parent.resolve(strict=True)
    if directory == ROOT or ROOT in directory.parents:
        raise InstallError("请使用项目目录外的私有临时目录")
    if os.path.lexists(output):
        raise InstallError("个人制卷需要全新的输出路径")
    return directory, info


def require_host():
    if sys.platform != "darwin" or os.geteuid() != 0:
        raise InstallError("上游保留系统模板属主需要 macOS 管理员授权的 root 环境")


def publish(result, output, owner):
    # Bind the commit to the checked directory and publish only the DBR.
    # The grow receipt and personal template stay inside the private scratch tree.
    directory = os.open(output.parent, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW)
    try:
        current = os.fstat(directory)
        if (not os.path.samestat(owner, current) or current.st_uid != owner.st_uid
                or stat.S_IMODE(current.st_mode) != 0o700):
            raise InstallError("输出目录已变化")
        growth.check_unchanged(result.path, result.info)
        if owner.st_uid != result.info.st_uid:
            os.chown(result.path, owner.st_uid, -1, follow_symlinks=False)
        growth.sync_file(result.path)
        growth.rename_exclusive(result.path, output, directory)
        os.fsync(directory)
    finally:
        os.close(directory)


@contextmanager
def private_work(directory):
    work = Path(tempfile.mkdtemp(prefix="q8b-personal-", dir=directory))
    with private_commands(work):
        complete = False
        try:
            yield work
            complete = True
        finally:
            # Never recurse into a live mount, even when detach failed.
            if os.path.ismount(work / "mounted") or (
                    not complete and any(growth.image_records(path) for path in work.glob("*.raw"))):
                raise InstallError("私有 Data 分身尚未卸载或分离，已保留临时目录，请先卸载") from None
            shutil.rmtree(work)


@contextmanager
def private_commands(work):
    # The imported maker invokes ditto/chown with inherited descriptors.
    # Python's redirect_stderr alone would expose home paths in child errors.
    previous = os.environ.copy()
    with open(os.devnull, "w") as quiet, redirect_stdout(quiet), redirect_stderr(quiet):
        saved = os.dup(2)
        try:
            os.dup2(quiet.fileno(), 2)
            os.environ.clear()
            os.environ.update(PATH=os.confstr("CS_PATH"), TMPDIR=str(work))
            yield
        finally:
            os.environ.clear()
            os.environ.update(previous)
            os.dup2(saved, 2)
            os.close(saved)


def from_image(image, info, original, candidate, record):
    path = candidate.parent / "template.dbr"
    expected = make_template(image.resolve(strict=True), path, original.volume, record)
    growth.check_unchanged(image, info)
    source = growth.read_seed(path)[0]
    if (source.size != TEMPLATE_GIB << 30 or source.volume != original.volume
            or source.info.st_uid != os.geteuid() or stat.S_IMODE(source.info.st_mode) != 0o600):
        raise InstallError("个人模板的大小、卷 UUID 或权限不匹配")
    report = growth.grow(path, FULL.data_bytes, candidate)
    result, extents = growth.read_seed(candidate)
    if report != dict(growth.check_result(source, result, FULL.data_bytes), reused=False):
        raise InstallError("个人大卷的生成回执不匹配")
    return result, extents, expected, source


def from_template(template, raw, original, candidate, record):
    with mounted(raw, original, writable=True) as point:
        expected = personalize(point, template, record)
    metadata = growth.packed_ramdisk.pack(raw, candidate)
    result, extents = growth.read_seed(candidate)
    growth.check_result(original, result, FULL.data_bytes)
    if metadata["encoded_sha256"] != result.sha256 or metadata["sha256"] != result.identity:
        raise InstallError("个人大卷打包摘要或逻辑身份不匹配")
    return result, extents, expected, original


def install(base, output, image=None, *, template=None, user=None, user_stdin=False):
    require_host()
    directory, owner = private_directory(output)
    if (image is None) == (template is None):
        raise InstallError("请指定一个 OS 镜像或同版用户模板")
    if image is not None:
        image_info = image.lstat()
        if not stat.S_ISREG(image_info.st_mode) or not image_info.st_size:
            raise InstallError("需要原生 OS 磁盘映像普通文件")
    original, extents = growth.read_seed(base)
    if original.size != FULL.data_bytes:
        raise InstallError("空白 Data 容量与 GPT v2 不符")
    with private_work(directory) as work:
        staged = stage_template(template, work) if template is not None else None
        # Drain a controlled input pipe before any disk utilities can inherit it.
        record = account_input(user, user_stdin, interactive=staged is not None)
        raw = inspect_volume(work, original, extents, personal=False)
        del extents
        candidate = work / "personal.dbr"
        if staged is not None:
            result, extents, expected, source = from_template(staged, raw, original, candidate, record)
        else:
            result, extents, expected, source = from_image(image, image_info, original, candidate, record)
        del record
        if (result.identity == original.identity or result.sha256 == original.sha256
                or stat.S_IMODE(result.info.st_mode) != 0o600 or result.info.st_uid != os.geteuid()):
            raise InstallError("个人大卷的逻辑身份或权限不匹配")
        inspect_volume(work, result, extents, personal=True, expected=expected, template=staged)
        if source is not original:
            growth.check_unchanged(source.path, source.info)
        growth.check_unchanged(base, original.info)
        publish(result, directory / output.name, owner)


def main(argv=None):
    parser = Parser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--base", required=True, type=Path, help="GPT v2 原始空白大卷 DBR")
    parser.add_argument("--output", required=True, type=Path, help="项目外既有 0700 私有临时目录中的新 DBR")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--os", type=Path, help="原生 OS DMG")
    source.add_argument("--template", type=Path, metavar="DIR", help="同版 IPSW 用户模板根目录，内含 Library/User Template")
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--user", help="登录短名，密码在终端隐藏输入两次")
    group.add_argument("--user-stdin", action="store_true", help="从受控管道读取上游账户 JSON")
    args = parser.parse_args(argv)
    mask = os.umask(0o077)
    try:
        install(args.base, args.output, args.os, template=args.template, user=args.user, user_stdin=args.user_stdin)
    except InstallError as error:
        print(str(error), file=sys.stderr)
        return 1
    except (Exception, SystemExit, KeyboardInterrupt):
        print("个人制卷失败，请核对输入、挂载状态与卷校验结果", file=sys.stderr)
        return 1
    finally:
        os.umask(mask)
    print("个人 Data 制卷通过，仅供本机本次初装使用。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
