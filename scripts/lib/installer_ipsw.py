"""取出 Installer 所需的三个 IPSW 成员，最终镜像摘要由组装器核对。"""
from contextlib import nullcontext
from importlib import import_module
from pathlib import Path, PurePosixPath
import plistlib
import shutil
import stat
import subprocess
import sys
import tempfile
import time
from urllib.parse import urlsplit
from xml.parsers.expat import ExpatError
import zipfile
import zlib


COMPONENTS = ("OS", "Cryptex1,SystemOS", "Cryptex1,AppOS")
CHUNK = 4 << 20


def apple_url(source):
    """校验 Apple 官方 HTTPS 地址，地址无效时抛出 ValueError。"""
    try:
        url = urlsplit(source)
        if (url.scheme == "https" and url.username is None and url.port in (None, 443)
                and url.path.lower().endswith(".ipsw")
                and ("." + (url.hostname or "")).endswith((".apple.com", ".cdn-apple.com"))):
            return
    except ValueError:
        pass
    raise ValueError("请提供 Apple 官方 HTTPS 恢复包地址。")


def published_url(source):
    """Only persist stable public URLs in the installer manifest."""
    apple_url(source)
    url = urlsplit(source)
    if url.query or url.fragment:
        raise ValueError("请提供公开的 Apple IPSW 地址，移除查询参数和片段。")
    return source


def _unixnu_ipsw():
    lib = Path(__file__).resolve().parent
    if lib.name != "lib" or lib.parent.name != "scripts":
        return import_module("unixnu.ipsw")

    # 源码树与 pyz 使用同一份 UniXNU，仅在导入期间加入子仓库脚本目录。
    scripts = str(lib.parent.parent / "third_party/UniXNU/scripts")
    sys.path.insert(0, scripts)
    try:
        return import_module("unixnu.ipsw")
    finally:
        sys.path.remove(scripts)


def _remote(source, progress):
    ipsw = _unixnu_ipsw()

    class AppleRanges(ipsw.RangeFile):
        # 上游重试日志含服务器原文。每次只请求一次，在此重试并只报告状态码。
        def _request(self, start=None, end=None, stop=None):
            for attempt in range(4):
                try:
                    return super()._request(start, end, stop)
                except ipsw.Error as error:
                    code = getattr(error.__cause__, "code", None)
                    if attempt == 3 or code not in (None, 408, 425, 429, 500, 502, 503, 504):
                        status = f" (HTTP {code})" if isinstance(code, int) else ""
                        raise OSError(f"IPSW 下载失败{status}，重新运行可续传。") from None
                    delay = 2 ** attempt
                    progress(f"[IPSW] 分段下载中断，{delay} 秒后重试 ({attempt + 2}/4)。")
                    if stop is None:
                        time.sleep(delay)
                    else:
                        stop.wait(delay)
                except ValueError:
                    raise ValueError("Apple 恢复包地址无效。") from None

    return AppleRanges(source, retries=1)


def _id(value):
    return int(value, 16) if isinstance(value, str) else value


def _members(archive, profile):
    try:
        info = archive.getinfo("BuildManifest.plist")
        if info.file_size > 128 << 20:
            raise ValueError
        manifest = plistlib.loads(archive.read(info))
        products = manifest["SupportedProductTypes"]
        matches = (manifest["ProductVersion"] == profile["version"]
                   and manifest["ProductBuildVersion"] == profile["build"]
                   and isinstance(products, list) and profile["product"] in products)
        identity = next((item for item in manifest["BuildIdentities"]
                         if item["Info"].get("RestoreBehavior") == "Erase"
                         and item["Info"].get("DeviceClass") == profile["device_class"]
                         and _id(item.get("ApChipID")) == profile["chip_id"]
                         and _id(item.get("ApBoardID")) == profile["board_id"]), None)
    except (KeyError, TypeError, AttributeError, ValueError, ExpatError):
        raise ValueError("IPSW 缺少有效的 BuildManifest.plist。") from None
    if not matches:
        raise ValueError("IPSW 的系统版本、构建号或产品与安装包不符。")
    if identity is None:
        raise ValueError("IPSW 中找不到与设备、芯片和板号匹配的 Erase 构建。")

    members = []
    for image in profile["images"]:
        try:
            path = identity["Manifest"][image["component"]]["Info"]["Path"]
            entry = archive.getinfo(path)
        except (KeyError, TypeError):
            raise ValueError(f"IPSW 缺少 {image['component']}。") from None
        name = image["filename"]
        member = PurePosixPath(path)
        if member.is_absolute() or ".." in member.parts or member.name not in (name, name + ".aea"):
            raise ValueError(f"IPSW 中的 {image['component']} 文件名与安装包不符。")
        if (entry.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED)
                or entry.flag_bits & 1 or entry.compress_size <= 0
                or (entry.compress_type == zipfile.ZIP_STORED and entry.compress_size != entry.file_size)
                or (not path.endswith(".aea") and entry.file_size != image["size"])):
            raise ValueError(f"IPSW 中的 {image['component']} 格式或大小与安装包不符。")
        members.append(entry)
    return members


def check_local(path, profile):
    """Read the restore manifest without extracting members or contacting Apple."""
    with zipfile.ZipFile(path) as archive:
        _members(archive, profile)


def _ready(path, size):
    if path.is_symlink() or not path.is_file() or path.stat().st_size != size:
        return False
    with path.open("rb") as stream:
        stream.seek(32)
        return stream.read(4) == b"NXSB"


def _transfer(stream, entry, part, label, progress):
    """ZipFile.open 已读完局部头。按压缩字节续传，避免 ZipExtFile.seek 重读整个前缀。"""
    total = entry.compress_size
    stored = entry.compress_type == zipfile.ZIP_STORED
    if part.exists() or part.is_symlink():
        info = part.lstat()
        if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
            raise ValueError("IPSW 续传文件必须是独立的普通文件。")
        if info.st_size > total:
            part.unlink()

    remote = hasattr(stream, "prefetch")
    with part.open("a+b") as target:
        offset = target.tell()
        action = "下载" if remote else "读取"
        if offset:
            action = "复用" if offset == total else "续传"
        progress(f"{label} {action} {offset}/{total} B")
        crc = 0
        if stored and offset:
            target.seek(0)
            while block := target.read(CHUNK):
                crc = zlib.crc32(block, crc)

        start = stream.tell() + offset
        stream.seek(start)
        window = stream.prefetch(start, total - offset, workers=4) if remote and offset < total else nullcontext()
        with window:
            done = offset
            started = reported = time.monotonic()
            while done < total:
                block = stream.read(min(CHUNK, total - done))
                if not block:
                    raise OSError(f"{label} 读取中断，重新运行可续传。")
                target.write(block)
                if stored:
                    crc = zlib.crc32(block, crc)
                done += len(block)
                now = time.monotonic()
                if done == total or now - reported >= 3:
                    speed = (done - offset) / max(now - started, 0.001)
                    progress(f"{label} {done / total:.1%}  {done / 2**20:.1f}/{total / 2**20:.1f} MiB"
                             f"  {speed / 2**20:.1f} MiB/s")
                    reported = now
    if stored and crc != entry.CRC:
        raise zipfile.BadZipFile


def _payload(archive, stream, entry, part, output, label, progress):
    resumed = part.is_file() and part.stat().st_size > 0
    while True:
        try:
            with archive.open(entry):
                _transfer(stream, entry, part, label, progress)
            if entry.compress_type == zipfile.ZIP_STORED:
                return part
            # 用原始 ZipInfo 从本地压缩流解包并检查 CRC，续传无需重放网络前缀。
            progress(f"{label} 正在解压 ZIP 成员…")
            with part.open("rb") as raw, zipfile.ZipExtFile(raw, "r", entry) as src, output.open("wb") as dst:
                shutil.copyfileobj(src, dst, CHUNK)
            return output
        except (zipfile.BadZipFile, EOFError, zlib.error):
            part.unlink(missing_ok=True)
            if not resumed:
                raise ValueError(f"{label} ZIP 成员损坏，请重新获取。") from None
            resumed = False
            progress(f"{label} 续传数据损坏，正在重新获取该成员。")


def _prepare(archive, stream, entry, image, target, progress, ipsw):
    label = f"[IPSW {image['name']}]"
    aea = entry.filename.endswith(".aea")

    # 保留原始 AEA 文件名供 ipsw 使用。其余中间文件均不以 .dmg 结尾。
    suffix = ".aea" if aea and entry.compress_type == zipfile.ZIP_STORED else ".part"
    part = target.with_name(target.name + suffix)
    with tempfile.TemporaryDirectory(dir=target.parent) as directory:
        output = Path(directory) / target.name
        member = output.with_suffix(".dmg.aea") if aea else output
        payload = _payload(archive, stream, entry, part, member, label, progress)
        if aea:
            progress(f"{label} 正在用内置 ipsw 展开 AEA…")
            try:
                subprocess.run([ipsw, "fw", "aea", str(payload.resolve()), "-o", directory], check=True,
                               stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except OSError as error:
                raise OSError(f"{label} 无法启动内置 ipsw，{error.strerror}。") from None
            except subprocess.SubprocessError:
                raise OSError(f"{label} 内置 ipsw 展开 AEA 失败，请检查网络后重试。") from None
            payload = output
        if not _ready(payload, image["size"]):
            raise ValueError(f"{label} 展开结果与所需的原始 APFS 镜像大小或 NXSB 不符。")
        payload.replace(target)
        part.unlink(missing_ok=True)


def extract_images(source, profile, work, *, tools, progress=print) -> dict:
    """返回按 profile 排列的原始 DMG 路径。调用方持有 work 的锁并负责最终清理。"""
    images = profile["images"]
    if (tuple(image["component"] for image in images) != COMPONENTS
            or len({image["name"] for image in images}) != len(images)
            or len({image["filename"] for image in images}) != len(images)):
        raise ValueError("安装包的 IPSW 镜像清单无效。")
    targets = {}
    pending = set()
    for image in images:
        name, filename = image["name"], image["filename"]
        if Path(filename).name != filename or "\\" in filename or not filename.endswith(".dmg"):
            raise ValueError("安装包的 IPSW 镜像文件名无效。")
        targets[name] = Path(work) / filename
        if not _ready(targets[name], image["size"]):
            pending.add(name)
        else:
            progress(f"[IPSW {name}] 复用已有原始镜像。")

    if isinstance(source, str):
        apple_url(source)
        if not pending:
            return targets
        progress("[IPSW] 正在读取 Apple 在线恢复包清单…")
        stream = _remote(source, progress)
    else:
        try:
            stream = source.open("rb")
        except OSError:
            raise OSError("无法打开本地 IPSW，请检查文件路径和读取权限。") from None
    try:
        with stream, zipfile.ZipFile(stream) as archive:
            members = _members(archive, profile)
            needed = [(entry, image) for entry, image in zip(members, images) if image["name"] in pending]
            ipsw = None
            if any(entry.filename.endswith(".aea") for entry, _ in needed):
                if tools is None:
                    raise ValueError("请从 QcomMacos Installer 运行，使用内置 ipsw 展开 AEA。")
                ipsw = tools.executable("ipsw")
            total = sum(entry.compress_size for entry, _ in needed)
            progress(f"[IPSW] 待处理 {len(pending)} 个组件，压缩大小合计 {total / 1e9:.2f} GB。")
            for entry, image in needed:
                _prepare(archive, stream, entry, image, targets[image["name"]], progress, ipsw)
    except (zipfile.BadZipFile, EOFError, zlib.error):
        raise ValueError("IPSW 恢复包损坏或格式无效。") from None
    return targets
