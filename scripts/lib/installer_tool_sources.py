"""Pinned release inputs for the host-side Installer. Only used on the build machine."""
from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import hashlib
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import zipfile

from artifact_publish import add_zip_file
from installer_tools import member


CACHE = Path("docker/vendor/installer-tools")
FASTBOOT_NOTICE = Path("scripts/30-storage/fastboot-NOTICE.txt")
IPSW = "3.1.739"
FASTBOOT = "36.0.1"
IPSW_RELEASE = f"https://github.com/blacktop/ipsw/releases/download/v{IPSW}"
FASTBOOT_RELEASE = f"https://github.com/meator/android-tools-static/releases/download/{FASTBOOT}"

# The upstream SHA-256 values cover full downloads, before selecting any files.
IPSW_ARCHIVES = {
    "macos-arm64": ("macOS_arm64.tar.gz", "c09e8eba02c332f5b50d15f94383e59dd35646d70f6ea9e78d185e9afda6abc2"),
    "linux-arm64": ("linux_arm64.tar.gz", "1df59830692c44d7fc956eeba7e94234791f663fd74c0b16780c82808e6b1c62"),
    "linux-x64": ("linux_x86_64.tar.gz", "8124bdba7902e7627bae1bb2e1117c9cfcdc31de0f65ec55e341565ac6029a01"),
    "windows-arm64": ("windows_arm64.zip", "258205f64e624d8031526645a274e59e79663d0f1cbc4512f519e57705a9ff21"),
    "windows-x64": ("windows_x86_64.zip", "43d311cf87ffab0617845b10fbf45d38518d63cb09484fd00d30da23b21d8a79"),
}
FASTBOOT_ARCHIVES = {
    "macos-universal2": ("macos-standardlayout-universal2", "e09c1a653d894b736a16a6ce19667a5c51b2f4c5ed184b518101f981afa1d56f"),
    "linux-arm64": ("linux-standardlayout-aarch64", "f9cebbcbc36c9ad8ab246dc7f0c67d537c571d6c55945a6bb193818e6ab068a2"),
    "linux-x64": ("linux-standardlayout-x86_64", "a49e62b843b4520ad0e10cff3ef0e211b23ecaa27fdcff56f2faafef1e04c317"),
}


@dataclass(frozen=True)
class Source:
    url: str
    sha256: str
    # Upstream archive member -> distribution member. Plain files use an empty key.
    files: dict[str, str]

    @property
    def path(self):
        return CACHE / (self.sha256[:12] + "-" + self.url.rsplit("/", 1)[1])


def sources(*, cable):
    # Every ipsw archive carries the same MIT text. Store it once.
    for index, (target, (suffix, digest)) in enumerate(IPSW_ARCHIVES.items()):
        name = member("ipsw", target)
        files = {Path(name).name: name}
        if index == 0:
            files["LICENSE"] = "licenses/ipsw/LICENSE"
        yield Source(f"{IPSW_RELEASE}/ipsw_{IPSW}_{suffix}", digest, files)
    if cable:
        for target, (suffix, digest) in FASTBOOT_ARCHIVES.items():
            yield Source(f"{FASTBOOT_RELEASE}/android-tools-static-{suffix}.tar.gz", digest,
                         {"android-tools-static/fastboot": member("fastboot", target)})
        yield Source("https://raw.githubusercontent.com/meator/android-tools-static/cdadf2ecf68bd3b8c8971b9214cd2bc4e2d77127/LICENSE",
                     "cfc7749b96f63bd31c3c42b5c471bf756814053e847c10f3eb003417bc523d30",
                     {"": "licenses/fastboot/LICENSE"})


def check(path, digest):
    if path.is_symlink() or not path.is_file() or hashlib.sha256(path.read_bytes()).hexdigest() != digest:
        raise ValueError(f"主机工具原件 SHA-256 不符，请核对 {path}")


def fetch(source):
    path = source.path
    if path.exists():
        check(path, source.sha256)
        return
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        staged = Path(directory) / path.name
        print(f"[installer-tools] {path.name}", flush=True)
        subprocess.run(["curl", "-q", "-fLsS", "--retry", "3", "--connect-timeout", "20",
                        "--max-time", "300", "-o", staged, source.url], check=True)
        check(staged, source.sha256)
        staged.replace(path)


def prepare(*, cable):
    CACHE.mkdir(parents=True, exist_ok=True)
    with ThreadPoolExecutor(max_workers=4) as pool:
        list(pool.map(fetch, sources(cable=cable)))


def bundle(archive, *, cable):
    """Read only the selected binaries and their licenses, never unpack a full SDK."""
    hashes = {}
    for source in sources(cable=cable):
        path = source.path
        check(path, source.sha256)
        if "" in source.files:
            name = source.files[""]
            hashes[name] = add_zip_file(archive, name, path)
        elif path.suffix == ".zip":
            with zipfile.ZipFile(path) as upstream:
                for original, name in source.files.items():
                    hashes[name] = add_zip_file(archive, name, upstream.read(original))
        else:
            with tarfile.open(path, "r:gz") as upstream:
                for original, name in source.files.items():
                    with upstream.extractfile(original) as stream:
                        hashes[name] = add_zip_file(archive, name, stream.read())
    if cable:
        name = "licenses/fastboot/NOTICE"
        hashes[name] = add_zip_file(archive, name, FASTBOOT_NOTICE)
    return hashes


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cable", action="store_true")
    try:
        prepare(**vars(parser.parse_args()))
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"[installer-tools] {error}")
