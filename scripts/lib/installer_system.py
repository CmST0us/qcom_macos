"""Prepare the pinned System image from Apple or local files on the installation host."""
from __future__ import annotations

from contextlib import suppress
import hashlib
import os
from pathlib import Path
import sys
import tempfile

from artifact_publish import media_writer
import installer_ipsw
import shngroot


def cache_directory():
    override = os.environ.get("QCOM_MACOS_CACHE_DIR")
    if override:
        return Path(override).expanduser()
    if sys.platform == "darwin":
        root = Path.home() / "Library/Caches"
    elif sys.platform == "win32":
        root = Path(os.environ.get("LOCALAPPDATA") or Path.home() / "AppData/Local")
    else:
        root = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
    return root / "QcomMacos"


def image_path(info, output=None):
    return (output or cache_directory()).expanduser() / f"macos-system-{info['system']['sha256']}.img"


def uses_managed_cache(image, info, *, media, source):
    """An explicitly selected raw file belongs to the user, even at the cache path."""
    if image != image_path(info):
        return False
    if not (media or source):
        return True
    original = select(info, media=media, source=source)
    return isinstance(original, str) or original.resolve() != image.resolve()


def remove_cached_image(system):
    # A concurrent download can replace the file while the user is deciding.
    with media_writer(system.source):
        system.check_inputs()
        system.source.unlink()


def configured_source(info):
    return os.environ.get("QCOM_MACOS_SYSTEM_URL") or info.get("system_url")


def select(info, *, media=None, source=None, output=None):
    """Explicit inputs take priority. Only an automatic choice may select the default cache."""
    if media:
        return Path(media).expanduser()
    if not source:
        candidate = image_path(info, output)
        if candidate.is_file():
            return candidate
        if output and image_path(info).is_file():
            return image_path(info)
        source = configured_source(info) or "apple"
    if source == "apple":
        return info["system"]["ipsw"]["url"]
    if "://" in source:
        installer_ipsw.apple_url(source)
        return source
    return Path(source).expanduser()


def _windows(profile):
    return [shngroot.Window(row["name"], row["size"], row["sha256"], row["table_sha256"])
            for row in profile["images"]]


def check_recipe(info):
    system = info["system"]
    profile = system["ipsw"]
    if (profile["build"] != info["system_build"] or system["format"] != "SHNGROOT-v2"
            or tuple(item["component"] for item in profile["images"]) != installer_ipsw.COMPONENTS):
        raise ValueError("Apple 恢复包版本或组件与启动环境不符。")
    installer_ipsw.published_url(profile["url"])
    shngroot.layout(_windows(profile))


def _local_images(directory, profile):
    images = {}
    for row in profile["images"]:
        path = directory / row["filename"]
        if not path.is_file() or path.stat().st_size != row["size"]:
            raise ValueError(f"请提供同版原始镜像 {row['filename']}，长度 {row['size']} 字节。")
        images[row["name"]] = path
    return images


def _kind(source):
    if isinstance(source, str):
        return "ipsw"
    if source.is_dir():
        return "images"
    if not source.is_file():
        raise FileNotFoundError(f"找不到系统文件 {source}")
    return "ipsw" if source.suffix.lower() == ".ipsw" else "raw"


def _check_local(source, kind, info):
    if isinstance(source, str):
        return
    system = info["system"]
    profile = system["ipsw"]
    if kind == "images":
        _local_images(source, profile)
    elif kind == "ipsw":
        installer_ipsw.check_local(source, profile)
    else:
        header, _ = shngroot.layout(_windows(profile))
        with source.open("rb") as stream:
            if source.stat().st_size != system["bytes"] or stream.read(len(header)) != header:
                raise ValueError("系统镜像大小或镜像头与安装器版本不符。")


def preview(source, info):
    """Describe the request without downloading or expanding any System payload."""
    _check_local(source, _kind(source), info)
    origin = "Apple IPSW 按需获取 OS、SystemOS 和 App" if isinstance(source, str) else str(source)
    return f"{info['system_build']} · {origin} · System {info['system']['bytes']} B"


def _matches(path, system, *, output=None):
    if not path.is_file() or path.stat().st_size != system["bytes"]:
        return False
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while block := stream.read(shngroot.CHUNK):
            digest.update(block)
            if output is not None:
                output.write(block)
    return digest.hexdigest() == system["sha256"]


def verify_image(path, info):
    if not _matches(path, info["system"]):
        raise ValueError("原始系统镜像大小或 SHA-256 与安装器版本不符。")


def _assemble(source, kind, staged, parts, profile, progress, tools):
    if kind == "images":
        images = _local_images(source, profile)
    else:
        if parts.is_symlink():
            raise ValueError("系统下载缓存需要独立目录。")
        parts.mkdir(exist_ok=True)
        images = installer_ipsw.extract_images(source, profile, parts, tools=tools, progress=progress)
    try:
        shngroot.assemble_system(images, _windows(profile), staged, progress=progress)
    except ValueError:
        # A corrupted cached window must be fetched again on retry.
        if kind == "ipsw":
            for path in images.values():
                path.unlink(missing_ok=True)
        raise


def prepare(source, info, *, tools=None, output=None, progress=print):
    """Use explicit raw inputs in place. Download publishes an image in the chosen directory."""
    system = info["system"]
    target = image_path(info, output)
    kind = _kind(source)
    if kind == "raw" and source == target:
        # We hashed the complete image at publication. Each transfer checks
        # every requested chunk against the installer's SYSTEM.IDX.
        _check_local(source, kind, info)
        progress(f"[System] 复用同版系统缓存 {source}")
        return source
    if kind == "raw" and (output is None or (target.exists() and target.samefile(source))):
        verify_image(source, info)
        progress(f"[System] 直接使用已核对的镜像 {source}")
        return source.resolve()

    parts = target.with_suffix(".parts")
    with media_writer(target):
        if _matches(target, system):
            _check_local(source, kind, info)
            progress(f"[System] 复用同版系统缓存 {target}")
            return target
        with tempfile.TemporaryDirectory(dir=target.parent) as folder:
            staged = Path(folder) / target.name
            if kind == "raw":
                with staged.open("xb") as output_file:
                    if not _matches(source, system, output=output_file):
                        raise ValueError("System 镜像 SHA-256 与安装器版本不符。")
            else:
                _assemble(source, kind, staged, parts, system["ipsw"], progress, tools)
            staged.replace(target)
        if kind == "ipsw":
            for row in system["ipsw"]["images"]:
                (parts / row["filename"]).unlink(missing_ok=True)
            with suppress(OSError):
                parts.rmdir()
    progress(f"[System] 已缓存 {system['bytes']} B · SHA-256 {system['sha256']}")
    return target
