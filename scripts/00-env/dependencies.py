"""Check pinned sources offline and prepare missing checkouts under one writer lock."""
import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import fcntl
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


PROJECT_ROOT = Path(__file__).resolve().parents[2]


class DependencyError(RuntimeError):
    """The requested source cannot be used or populated safely."""


@dataclass(frozen=True)
class RepositoryPin:
    name: str
    path: Path
    url: str
    commit: str
    submodules: bool


def load_pins(root: Path = PROJECT_ROOT) -> list[RepositoryPin]:
    manifest = json.loads((root / "third_party/pins.json").read_text(encoding="utf-8"))
    if not isinstance(manifest, dict) or manifest.get("schema") != 1:
        raise DependencyError("pins.json 版本错误，要求 schema 1")
    repositories = manifest.get("repositories")
    if not isinstance(repositories, list) or not repositories:
        raise DependencyError("pins.json 缺少 repositories")
    pins = []
    paths = set()
    for index, entry in enumerate(repositories):
        fields = ("name", "path", "url", "commit")
        if not isinstance(entry, dict) or not all(
            isinstance(entry.get(key), str) and entry[key].strip() for key in fields
        ):
            raise DependencyError(f"pins.json repositories[{index}] 字段缺失或类型错误")
        path = Path(entry["path"])
        commit = entry["commit"]
        submodules = entry.get("submodules", False)
        if path.parent != Path("third_party") or path.name in ("..", "pins.json") or path in paths:
            raise DependencyError(f"pins.json 源码目录无效或重复 {path}")
        if not re.fullmatch(r"[0-9a-f]{40}", commit) or not isinstance(submodules, bool):
            raise DependencyError(f"pins.json {path} 要求完整 commit 和布尔值 submodules")
        paths.add(path)
        pins.append(RepositoryPin(entry["name"], path, entry["url"], commit, submodules))
    return pins


@contextmanager
def _source_lock(root, mode):
    # The containing directory survives publication and needs no writable lock file.
    directory_fd = os.open(root / "third_party", os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(directory_fd, mode)
        yield
    finally:
        os.close(directory_fd)


def _git_environment(**settings):
    # A caller such as a Git hook may otherwise redirect checkout to its own worktree.
    env = os.environ.copy()
    for key in ("GIT_DIR", "GIT_COMMON_DIR", "GIT_WORK_TREE", "GIT_INDEX_FILE", "GIT_OBJECT_DIRECTORY"):
        env.pop(key, None)
    env.update(settings)
    return env


def _read_git(directory, *args):
    result = subprocess.run(
        ["git", "--no-optional-locks", "-C", directory, *args],
        env=_git_environment(GIT_NO_LAZY_FETCH="1", GIT_ALLOW_PROTOCOL=""),
        capture_output=True,
    )
    if result.returncode:
        raise DependencyError(f"{directory.name} 检出不完整或无法读取，{os.fsdecode(result.stderr).strip()}")
    return os.fsdecode(result.stdout)


def _is_missing_or_empty(directory):
    if directory.is_symlink() or (directory.exists() and not directory.is_dir()):
        raise DependencyError(f"{directory.name} 路径已被占用，请人工检查")
    return not directory.exists() or not any(directory.iterdir())


def _verify_worktree(directory, commit):
    if not (directory / ".git").exists():
        raise DependencyError(f"{directory.name} 目录非空且缺少 .git，请检查中断的检出或本地文件")
    identity = _read_git(directory, "rev-parse", "--show-toplevel", "--verify", "HEAD^{commit}")
    toplevel, head = identity.rstrip("\n").rsplit("\n", 1)
    if not directory.samefile(toplevel):
        raise DependencyError(f"{directory.name} 指向其他工作树，请检查 .git")
    if head != commit:
        raise DependencyError(f"{directory.name} HEAD 为 {head}，要求 {commit}，请核对本地工作树")

    # Check staged gitlinks against the pinned tree, then inspect child worktrees
    # ourselves so that an uninitialized module can be distinguished from edits.
    staged = _read_git(directory, "diff", "--cached", "--ignore-submodules=none",
                       "--name-only", "-z", commit, "--")
    # status with optional locks disabled handles timestamp-only changes in memory.
    modified = _read_git(directory, "status", "--porcelain", "-z", "--untracked-files=no",
                         "--ignore-submodules=all")
    if staged or modified:
        first = (staged or modified[3:]).split("\0", 1)[0]
        raise DependencyError(f"{directory.name}/{first} 有本地改动或检出中断，请人工检查")


def _missing_submodules(directory, commit, *, require_gitlinks, selected=None):
    # The committed tree is authoritative even when local submodule.active,
    # ignore settings or a modified index would hide entries from submodule status.
    entries = _read_git(directory, "ls-tree", "-rz", commit)
    links = [entry for entry in entries.split("\0") if entry.startswith("160000 commit ")]
    if require_gitlinks and not links:
        raise DependencyError(f"{directory.name} 要求子模块，但固定提交中缺少 gitlink")
    if selected is not None:
        links = [link for link in links if link.split("\t", 1)[1] in selected]
        if len(links) != len(selected):
            raise DependencyError(f"{directory.name} 指定的子模块与固定提交不一致")
    for link in links:
        metadata, relative = link.split("\t", 1)
        expected = metadata.split()[2]
        child = directory / relative
        if child.resolve() != child:
            raise DependencyError(f"子模块路径含软链 {relative}")
        if _is_missing_or_empty(child):
            yield directory, relative
        else:
            _verify_worktree(child, expected)
            if selected is None:
                yield from _missing_submodules(child, expected, require_gitlinks=False)


def prepare_feed(directory, commit, submodules):
    """UniXNU feeds require only the submodule paths declared in feeds.toml."""
    _verify_worktree(directory, commit)
    if not submodules:
        return
    missing = list(_missing_submodules(directory, commit, require_gitlinks=True, selected=submodules))
    if missing:
        _initialize_submodules(missing, ["--depth", "1"])
        if any(_missing_submodules(directory, commit, require_gitlinks=True, selected=submodules)):
            raise DependencyError(f"{directory.name} 子模块检出不完整")


def _inspect_checkout(directory: Path, pin: RepositoryPin) -> list[tuple[Path, str]]:
    _verify_worktree(directory, pin.commit)
    if pin.submodules:
        return list(_missing_submodules(directory, pin.commit, require_gitlinks=True))
    return []


def _require_complete(directory, pin):
    missing = _inspect_checkout(directory, pin)
    if missing:
        paths = ", ".join(str((parent / name).relative_to(directory)) for parent, name in missing)
        raise DependencyError(f"缺少子模块 {paths}，请运行 make fetch")


def check_dependencies(root: Path = PROJECT_ROOT) -> bool:
    """Report all unavailable pins without modifying the source tree or contacting remotes."""
    root = root.resolve()
    valid = True
    with _source_lock(root, fcntl.LOCK_SH):
        for pin in load_pins(root):
            directory = root / pin.path
            try:
                if _is_missing_or_empty(directory):
                    raise DependencyError(f"缺少 {pin.path}，请运行 make fetch")
                _require_complete(directory, pin)
            except (DependencyError, OSError) as error:
                print(f"  [FAIL] pin {pin.name}  {error}", file=sys.stderr)
                valid = False
            else:
                print(f"  [OK]   pin {pin.name:<14} {pin.commit[:12]}")
    return valid


def _initialize_submodules(missing, options):
    for parent, name in missing:
        if not _is_missing_or_empty(parent / name):
            raise DependencyError(f"子模块 {name} 在准备期间发生变化，请重试")
        subprocess.run(
            ["git", "--literal-pathspecs", "-C", parent, "submodule", "update",
             "--init", "--checkout", *options, "--", name],
            env=_git_environment(), check=True,
        )


def _complete_checkout(directory, pin):
    # Inspect every populated child before writing to any vacant path.
    missing = _inspect_checkout(directory, pin)
    if missing:
        _initialize_submodules(missing, ["--recursive"])
        _require_complete(directory, pin)


def _prepare_repository(directory, pin):
    if not _is_missing_or_empty(directory):
        _complete_checkout(directory, pin)
        return

    print(f"[fetch] {pin.path} @ {pin.commit[:12]}", flush=True)
    with tempfile.TemporaryDirectory(prefix=f".{directory.name}.fetch-", dir=directory.parent) as work:
        staged = Path(work) / directory.name
        env = _git_environment()
        subprocess.run(["git", "clone", "--no-checkout", "--", pin.url, staged], env=env, check=True)
        subprocess.run(
            ["git", "-C", staged, "checkout", "--no-recurse-submodules", "--detach", pin.commit],
            env=env, check=True,
        )
        _complete_checkout(staged, pin)
        if not _is_missing_or_empty(directory):
            raise DependencyError(f"{pin.path} 在准备期间发生变化，请重试")
        staged.rename(directory)


def prepare_dependencies(root: Path = PROJECT_ROOT) -> None:
    """Serialize publication, missing submodule initialization and Iris source preparation."""
    root = root.resolve()
    with _source_lock(root, fcntl.LOCK_EX):
        pins = load_pins(root)
        for pin in pins:
            try:
                _prepare_repository(root / pin.path, pin)
            except DependencyError as error:
                raise DependencyError(f"{pin.path}  {error}") from error
            print(f"[fetch] OK {pin.name} @ {pin.commit[:12]}", flush=True)
        # Iris maintains its own digest list for the additional Linux sources.
        for pin in pins:
            if pin.name == "QcomIris":
                subprocess.run([sys.executable, "-B", root / pin.path / "tools/fetch-sources.py"], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("check", "fetch"))
    args = parser.parse_args()
    try:
        if args.action == "check":
            return 0 if check_dependencies() else 1
        prepare_dependencies()
    except (DependencyError, OSError, ValueError) as error:
        print(f"[{args.action}] {error}", file=sys.stderr)
        return 1
    except subprocess.CalledProcessError as error:
        print(f"[{args.action}] {error.cmd[0]} 退出码 {error.returncode}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
