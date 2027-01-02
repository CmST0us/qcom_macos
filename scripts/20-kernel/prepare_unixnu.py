"""Cache the public XNU headers and prepare a build-local UniXNU workspace."""
import argparse
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
from urllib.parse import quote
import venv


TOP = Path(__file__).absolute().parents[2]
DRIVERKIT_TAG = "xnu-12377.121.6"
TRUSTCACHE_TAG = "xnu-8796.101.5"
TRUSTCACHE_DIR = Path("EXTERNAL_HEADERS/TrustCache")
TRUSTCACHE_INDEX = "xnu-trustcache-8796.101.5.json"
# UniXNU's directory_entries serializes the GitHub response with json.dumps and a newline.
INDEXES = {
    "xnu-driverkit-12377.121.6.json": (
        DRIVERKIT_TAG, "iokit/DriverKit", "528c9943282c687bd9080a211cd2d216342aace2a483cd59ff206374aae24c22"),
    "xnu-driverkit-crypto-12377.121.6.json": (
        DRIVERKIT_TAG, "iokit/DriverKit/crypto", "4434d5d38f431dab5ef2e86206e902ebdd3a530f970bc8107106b3e4f07c1e25"),
    TRUSTCACHE_INDEX: (
        TRUSTCACHE_TAG, str(TRUSTCACHE_DIR), "23966a6abefed07e5330d52d3addc8f4d58d0767e5007d69516558e5c063fa6c"),
}
HEADERS = {
    "API.h": "a8e2994a5b6ec61e3aaab6516d82041f629322a76bb4ee1339a172aaea14417a",
    "RawTypes.h": "03e945ba48a3b3400012d42fc1b97fb70bc59835985c2921e8173369e40301bf",
    "Return.h": "d15cae97bb0c7cfa690b6ffa71805c7aa0c774e7c0bd23095d6684f564674b44",
    "Types.h": "68f179189fb0f5e37f6898c8a0daa80e44b4a05c5a7834e4ae68e05f1ef99c4a",
    "TypesConfig.h": "bb46daeff6efe7a7bc701741cbc73690b3ee5036aeac7096cbf269b751f0d1d3",
}


def ensure_directory(root, relative):
    for name in relative.parts:
        root = root / name
        if name == ".." or root.is_symlink():
            raise ValueError(f"Refusing redirected directory: {root}")
        root.mkdir(exist_ok=True)
    return root


@contextmanager
def directory_lock(directory):
    lock = os.open(directory, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(lock, fcntl.LOCK_EX)
        yield
    finally:
        os.close(lock)


def publish(path, data):
    if not path.is_symlink() and path.is_file() and path.read_bytes() == data:
        return
    with tempfile.TemporaryDirectory(dir=path.parent) as temporary:
        candidate = Path(temporary) / path.name
        candidate.write_bytes(data)
        candidate.replace(path)


def download(url):
    return subprocess.check_output(["curl", "-q", "-fsSL", "--retry", "3", "--connect-timeout", "15",
                                    "--max-time", "60", "--max-filesize", "1048576", url])


def cached_input(path, expected, url, original, *, git_blob=None):
    if path.is_symlink() or (path.exists() and not path.is_file()):
        raise ValueError(f"Expected a regular cache file: {path}")
    data = path.read_bytes() if path.is_file() else None
    refresh = data is None or hashlib.sha256(data).hexdigest() != expected
    if refresh:
        data = original.read_bytes() if original is not None else download(url)
        if original is None and path.suffix == ".json":
            data = (json.dumps(json.loads(data)) + "\n").encode()
        if hashlib.sha256(data).hexdigest() != expected:
            raise ValueError(f"SHA-256 mismatch for {path.name} from {original or url}")
    if git_blob is not None:
        blob = hashlib.sha1(f"blob {len(data)}\0".encode() + data).hexdigest()
        if blob != git_blob:
            raise ValueError(f"Git blob mismatch for {path.name}")
    if refresh:
        publish(path, data)
    return data


def cache_headers(downloads, previous=None):
    downloads.mkdir(parents=True, exist_ok=True)
    cache = ensure_directory(downloads, Path("q8b-xnu-headers"))
    headers = ensure_directory(cache, Path(TRUSTCACHE_TAG) / TRUSTCACHE_DIR)
    indexes = {}
    with directory_lock(cache):
        for name, (tag, folder, digest) in INDEXES.items():
            url = f"https://api.github.com/repos/apple-oss-distributions/xnu/contents/{folder}?ref={tag}"
            original = previous / "sources" / name if previous else None
            indexes[name] = json.loads(cached_input(cache / name, digest, url, original))
        for entry in indexes[TRUSTCACHE_INDEX]:
            header = entry["name"]
            original = previous / "xnu-work" / TRUSTCACHE_DIR / header if previous else None
            cached_input(headers / header, HEADERS[header], entry["download_url"], original, git_blob=entry["sha"])
    return cache, indexes


def stage_indexes(tree, cache, indexes):
    # patches.prepare replaces xnu-work before invoking prepare-xnu-source.py from tree.
    # Its urllib reader accepts relative file: URLs and still checks each restored git blob.
    sources = ensure_directory(tree, Path(".cache/sources"))
    for name, entries in indexes.items():
        tag = INDEXES[name][0]
        root = os.path.relpath(cache.resolve() / tag, tree.resolve()) if tag == TRUSTCACHE_TAG else "refer/xnu"
        local = [dict(entry, download_url="file:" + quote(f"{root}/{entry['path']}")) for entry in entries]
        publish(sources / name, (json.dumps(local) + "\n").encode())


def link_inputs(unixnu, out):
    links = {out / name: unixnu / "out" / name for name in ("feeds", "ipsw")}
    for link, target in links.items():
        if not target.is_dir():
            raise ValueError(f"Missing UniXNU input: {target}")
        if not link.is_symlink() and link.exists():
            raise ValueError(f"Refusing to replace non-symlink: {link}")
    for link, target in links.items():
        relative = os.path.relpath(target, out.resolve())
        if link.is_symlink() and os.readlink(link) == relative:
            continue
        with tempfile.TemporaryDirectory(dir=out) as temporary:
            candidate = Path(temporary) / link.name
            candidate.symlink_to(relative)
            candidate.replace(link)


def usable_venv(path):
    config = (path / "pyvenv.cfg").read_text(errors="replace")
    if not any(line.startswith("command = ") and line.endswith(f" {path}") for line in config.splitlines()):
        return False
    python = path / "bin/python3"
    if not python.is_file() or not os.access(python, os.X_OK) or not python.samefile(sys._base_executable):
        return False
    probe = subprocess.run([python, "-I", "-B", "-c", "import sys, tomllib; print(sys.prefix)"],
                           text=True, capture_output=True)
    return probe.returncode == 0 and probe.stdout.strip() == str(path)


def prepare_venv(path):
    if path.exists() and not path.is_symlink():
        config = path / "pyvenv.cfg"
        if config.is_symlink() or not config.is_file():
            raise ValueError(f"Refusing to replace unknown Python directory: {path}")
        if usable_venv(path):
            return
        known = {"pyvenv.cfg", "bin", "include", "lib", "lib64", ".gitignore"}
        if any(item.name not in known for item in path.iterdir()):
            raise ValueError(f"Refusing to remove unrelated files in {path}")
    # Activation scripts embed the final prefix. Keep the old environment until the probe succeeds.
    with tempfile.TemporaryDirectory(dir=path.parent) as temporary:
        previous = Path(temporary) / "previous"
        if os.path.lexists(path):
            path.rename(previous)
        try:
            venv.EnvBuilder(symlinks=True).create(path)
            if not usable_venv(path):
                raise ValueError(f"Unusable Python environment: {path}")
        except BaseException:
            if path.exists():
                path.rename(Path(temporary) / "failed")
            if os.path.lexists(previous):
                previous.rename(path)
            raise


def prepare_workspace(unixnu, out, work, python_dir, cache, indexes):
    build = python_dir.parent.parent
    build.mkdir(parents=True, exist_ok=True)
    ensure_directory(build, python_dir.parent.relative_to(build))
    with directory_lock(python_dir.parent):
        if out == unixnu / "out":
            # The base kernel lives next to the original feeds and IPSW.
            ensure_directory(unixnu, Path("out"))
        else:
            ensure_directory(build, out.relative_to(build))
            link_inputs(unixnu, out)
        tree = ensure_directory(out, work.relative_to(out) / "tree")
        stage_indexes(tree, cache, indexes)
        prepare_venv(python_dir.parent.resolve() / python_dir.name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--from-cache", type=Path, help="Import original UniXNU indexes and headers from tree/.cache offline")
    mode.add_argument("--workspace", nargs=4, type=Path, metavar=("UNIXNU", "OUT", "WORK", "VENV"),
                      help="Prepare the kernel workspace after validating downloads")
    args = parser.parse_args()
    downloads = Path(os.environ.get("QCOM_MACOS_DL_DIR") or TOP / "dl")
    cache, indexes = cache_headers(downloads, args.from_cache)
    if args.workspace:
        prepare_workspace(*args.workspace, cache, indexes)
    print(f"[QcomMacos] Verified {len(indexes)} XNU indexes and {len(HEADERS)} TrustCache headers in {cache}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        raise SystemExit(f"UniXNU preparation failed: {error}") from error
