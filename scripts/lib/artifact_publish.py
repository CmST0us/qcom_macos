"""Stage a flat release on its destination filesystem before exposing any files."""
from contextlib import contextmanager
import ctypes
import errno
import hashlib
import os
from pathlib import Path
import re
import shutil
import stat
import sys
import tempfile
import zipfile


class RecoveryError(RuntimeError):
    """The previous files must be retained for manual recovery."""


def add_zip_file(archive, name, source):
    """Stream a regular file or bytes using a deterministic ZIP timestamp."""
    entry = zipfile.ZipInfo(name)
    entry.compress_type = zipfile.ZIP_DEFLATED
    if isinstance(source, bytes):
        archive.writestr(entry, source)
        return hashlib.sha256(source).hexdigest()
    if not stat.S_ISREG(source.lstat().st_mode):
        raise ValueError(f"Expected a regular installation file: {source}")
    digest = hashlib.sha256()
    with source.open("rb") as stream, archive.open(entry, "w") as target:
        while chunk := stream.read(1 << 20):
            digest.update(chunk)
            target.write(chunk)
    return digest.hexdigest()


def file_revision(path):
    """Detect replacement or modification while reading a large input."""
    info = path.stat()
    return info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns, info.st_ctime_ns


def write_receipt(path, text):
    """Check the serialized manifest or index that readers will actually open."""
    raw = text.encode("utf-8")
    path.write_bytes(raw)
    if path.read_bytes() != raw:
        raise OSError(f"Staged receipt failed readback: {path.name}")


def _exchange(staged, current):
    """Swap two populated directories in one syscall on Darwin and Linux."""
    if os.name == "nt":
        return False
    libc = ctypes.CDLL(None, use_errno=True)
    source, target = os.fsencode(staged), os.fsencode(current)
    if hasattr(libc, "renamex_np"):
        result = libc.renamex_np(source, target, 2)  # RENAME_SWAP
    elif hasattr(libc, "renameat2"):
        result = libc.renameat2(-100, source, -100, target, 2)  # AT_FDCWD, RENAME_EXCHANGE
    else:
        return False
    if result == 0:
        return True
    error = ctypes.get_errno()
    if error in (errno.ENOSYS, errno.ENOTSUP, errno.EOPNOTSUPP, errno.EINVAL,
                 errno.EXDEV, errno.EBUSY, errno.EPERM):
        return False
    raise OSError(error, os.strerror(error), current)


def _prepare_exchange(staged, output, names, keep_media):
    # A custom output may also contain user data. Only carry over immutable
    # media by hard link, and leave mixed directories in place.
    if Path.cwd().is_relative_to(output):
        return False
    retained = []
    for entry in output.iterdir():
        mode = entry.lstat().st_mode
        if entry.name in names:
            if not stat.S_ISREG(mode) and not stat.S_ISLNK(mode):
                return False
            continue
        if not keep_media or not stat.S_ISREG(mode):
            return False
        if not re.fullmatch(r"macos-system-[0-9a-f]{64}\.simg\.(xz|json)", entry.name):
            return False
        retained.append(entry)
    for entry in retained:
        try:
            os.link(entry, staged / entry.name, follow_symlinks=False)
        except OSError:
            return False
    staged.chmod(stat.S_IMODE(output.stat().st_mode))
    return True


def _backup_path(live, previous):
    try:
        mode = live.lstat().st_mode
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(mode) and not stat.S_ISLNK(mode):
        raise ValueError(f"Expected a regular output file: {live}")
    return previous / live.name


def _replace_files(staged, output, names, withdraw):
    """Fallback for shared directories, bind mounts and filesystems without swap."""
    previous = staged.parent / "previous"
    previous.mkdir()
    moves = []
    try:
        # Hide the old receipts before changing their payloads. On rollback
        # their backups are restored only after every payload is back in place.
        for name in withdraw:
            live = output / name
            backup = _backup_path(live, previous)
            if backup is not None:
                moves.append((None, live, backup))
                live.replace(backup)
        for name in names:
            candidate, live = staged / name, output / name
            backup = _backup_path(live, previous)
            # Register before either rename. SIGINT can arrive after the syscall
            # but before Python returns to the next statement.
            moves.append((candidate, live, backup))
            if backup is not None:
                try:
                    os.link(live, backup, follow_symlinks=False)
                except OSError:
                    live.rename(backup)
            candidate.replace(live)
    except BaseException as failure:
        errors = []
        for candidate, live, backup in reversed(moves):
            try:
                if backup is not None:
                    if os.path.lexists(backup):
                        backup.rename(live)
                elif not os.path.lexists(candidate):
                    live.unlink()
            except BaseException as error:
                errors.append(f"{live.name}: {error}")
        if errors:
            raise RecoveryError(f"Rollback failed, keep {previous}: {errors}") from failure
        raise


def _workspace(output):
    # An output directory can itself be a mounted volume with a read-only parent.
    if not output.is_mount():
        try:
            return Path(tempfile.mkdtemp(prefix=".publish-", dir=output.parent))
        except OSError as error:
            if error.errno not in (errno.EROFS, errno.EACCES) or not output.is_dir():
                raise
    return Path(tempfile.mkdtemp(prefix=".publish-", dir=output))


@contextmanager
def publication(output, *, commit_last, keep_media=False, optional=()):
    """Commit receipts last and retire omitted, explicitly owned sidecars."""
    optional = set(optional)
    commit_last = tuple(commit_last)
    if any(not name or name in (".", "..") or Path(name).name != name for name in optional):
        raise ValueError("Optional artifacts must be plain file names")
    output = output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    work = _workspace(output)
    staged = work / "new"
    try:
        staged.mkdir()
        yield staged
        names = {entry.name for entry in staged.iterdir()}
        if not names.issuperset(commit_last):
            raise ValueError(f"Missing staged artifacts: {set(commit_last) - names}")
        obsolete = optional - names
        if not output.exists():
            staged.replace(output)
        elif (work.parent != output and _prepare_exchange(staged, output, names | obsolete, keep_media)
              and _exchange(staged, output)):
            return
        else:
            payloads = sorted(names.difference(commit_last), key=lambda name: (name.endswith(".json"), name))
            withdraw = [*reversed(commit_last), *sorted(obsolete)]
            _replace_files(staged, output, [*payloads, *commit_last], withdraw)
    except RecoveryError:
        work = None
        raise
    finally:
        if work is not None:
            try:
                shutil.rmtree(work)
            except OSError as error:
                print(f"Could not remove publication workspace {work}: {error}", file=sys.stderr)


@contextmanager
def media_writer(output):
    # Keep the writer lock on a stable inode across directory swaps.
    parent = output.resolve().parent
    parent.mkdir(parents=True, exist_ok=True)
    if os.name == "nt":
        import msvcrt

        with (parent / ".QcomMacos-media.lock").open("a+b") as lock:
            msvcrt.locking(lock.fileno(), msvcrt.LK_NBLCK, 1)
            yield
        return
    import fcntl

    directory = os.open(parent, os.O_RDONLY | os.O_DIRECTORY)
    try:
        fcntl.flock(directory, fcntl.LOCK_EX)
        yield
    finally:
        os.close(directory)
