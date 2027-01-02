"""Acquire the release's compressed System image into a shared local cache."""
from base64 import b64encode
import hashlib
from http.client import HTTPException
import os
from pathlib import Path
import re
import stat
from urllib.error import HTTPError
from urllib.parse import unquote_to_bytes, urlsplit
from urllib.request import Request, urlopen


CHUNK = 4 << 20
REPORT_INTERVAL = 64 << 20


def published_url(value):
    """A persistent download address is public, unlike the caller's one-time source."""
    url = urlsplit(value)
    if (url.scheme not in ("http", "https") or not url.hostname or url.username is not None
            or url.query or url.fragment or not url.path.endswith(".xz")):
        raise ValueError("请提供公开的 HTTP(S) XZ 地址，移除凭据、查询参数和片段。")
    return value


def _lock(stream):
    # The lock keeps its own inode across replacement of both cache files.
    if os.name == "nt":
        import msvcrt
        stream.seek(0)
        msvcrt.locking(stream.fileno(), msvcrt.LK_LOCK, 1)
    else:
        import fcntl
        fcntl.flock(stream, fcntl.LOCK_EX)


def _digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(CHUNK):
            digest.update(chunk)
    return digest


def _matches(path, size, expected):
    return path.is_file() and path.stat().st_size == size and _digest(path).hexdigest() == expected


def _http(source, offset, size):
    try:
        url = urlsplit(source)
        if url.scheme not in ("http", "https") or not url.hostname:
            raise ValueError
        credentials, separator, host = url.netloc.rpartition("@")
        request = Request(url._replace(netloc=host, fragment="").geturl())
        if separator:
            token = b64encode(unquote_to_bytes(credentials)).decode("ascii")
            request.add_unredirected_header("Authorization", "Basic " + token)
        if offset:
            request.add_header("Range", f"bytes={offset}-")
        response = urlopen(request, timeout=60)
    except HTTPError as error:
        error.close()
        if offset and error.code == 416:
            return _http(source, 0, size)
        raise OSError(f"System XZ 下载失败 (HTTP {error.code})") from None
    except (OSError, HTTPException, ValueError):
        # urllib errors can include a signed URL, userinfo or a server-supplied reason.
        raise OSError("System XZ 下载失败，请检查 HTTP(S) 地址和网络。") from None

    if response.status == 200:
        return response, 0
    if response.status == 206 and response.headers.get("Content-Range") == f"bytes {offset}-{size - 1}/{size}":
        return response, offset
    response.close()
    if offset:
        return _http(source, 0, size)
    raise ValueError("System XZ HTTP 响应范围与发布包不符。")


def _copy(stream, part, offset, digest, size, progress):
    if not offset:
        digest = hashlib.sha256()
    progress(f"[System XZ] {offset}/{size} B")
    next_report = offset + REPORT_INTERVAL
    with part.open("ab" if offset else "wb") as target:
        written = offset
        while True:
            try:
                chunk = stream.read(min(CHUNK, size - written + 1))
            except (OSError, HTTPException):
                raise OSError("System XZ 读取中断，可重新获取以续传。") from None
            if not chunk:
                break
            if written + len(chunk) > size:
                target.truncate(0)
                raise ValueError("System XZ 超出发布包指定的大小。")
            target.write(chunk)
            digest.update(chunk)
            written += len(chunk)
            if written >= next_report:
                progress(f"[System XZ] {written}/{size} B")
                next_report += REPORT_INTERVAL
    if written != size or part.stat().st_size != size:
        raise OSError(f"System XZ 获取中断，已保存 {written}/{size} B，可续传。")
    return digest.hexdigest()


def _stage(source, part, size, expected, progress):
    offset = 0
    digest = None
    if part.exists() or part.is_symlink():
        info = part.lstat()
        if not stat.S_ISREG(info.st_mode) or info.st_nlink != 1:
            raise ValueError("System XZ 续传文件必须是独立的普通文件。")
        if 0 < info.st_size <= size:
            digest = _digest(part)
            if info.st_size < size:
                offset = info.st_size
            elif digest.hexdigest() == expected:
                return

    remote = "://" in source or source.lower().startswith(("http:", "https:"))
    if remote:
        stream, offset = _http(source, offset, size)
    else:
        local = Path(source).expanduser()
        if local.stat().st_size != size or not local.is_file() or (part.exists() and part.samefile(local)):
            raise ValueError("System XZ 本地文件或大小与发布包不符。")
        stream = local.open("rb")
    with stream:
        if not remote:
            stream.seek(offset)
        actual = _copy(stream, part, offset, digest, size, progress)
    if actual != expected:
        part.unlink()
        if offset:
            # A stale or damaged prefix cannot be identified until the final hash.
            return _stage(source, part, size, expected, progress)
        raise ValueError("System XZ SHA-256 与发布包不符。")


def acquire(source: str, destination: Path, index: dict, *, progress=print) -> Path:
    """Return a verified cache hit or atomically install a local or HTTP(S) XZ."""
    size = index.get("compressed_bytes")
    expected = index.get("compressed_sha256")
    if (type(size) is not int or size <= 0 or not isinstance(expected, str)
            or not re.fullmatch("[0-9a-f]{64}", expected)):
        raise ValueError("System XZ 发布元数据无效。")
    if _matches(destination, size, expected):
        progress("[System XZ] 已校验并复用同版缓存。")
        return destination

    destination.parent.mkdir(parents=True, exist_ok=True)
    part = destination.with_name(destination.name + ".part")
    with destination.with_name("." + destination.name + ".lock").open("a+b") as lock:
        _lock(lock)
        if not _matches(destination, size, expected):
            if os.fspath(source) == str(destination):
                raise ValueError("本地 System XZ 与发布摘要不符，请提供正确的文件或下载源。")
            _stage(os.fspath(source), part, size, expected, progress)
            part.replace(destination)
    progress(f"[System XZ] {size} B，SHA-256 已核对。")
    return destination
