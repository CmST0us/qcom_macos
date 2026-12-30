"""Content-checked component graph. All paths are relative to the project root."""
from contextlib import contextmanager
from dataclasses import dataclass, field
import fcntl
import hashlib
import json
import os
from pathlib import Path
import stat
import subprocess
import tempfile


@dataclass(frozen=True)
class Task:
    name: str
    command: tuple
    dependencies: tuple = ()
    inputs: tuple = ()
    outputs: tuple = ()
    backend: str = "host"
    environment: dict = field(default_factory=dict)
    tools: tuple = ()
    # Only flat, deliverable directories are published by the engine.
    publish: tuple = ()


def ordered_tasks(tasks, roots):
    """Validate the selected closure once, including diamond dependencies."""
    ordered = {}
    visiting = []

    def visit(name):
        if name in ordered:
            return
        if name not in tasks:
            raise ValueError(f"Unknown component: {name}")
        if name in visiting:
            raise ValueError("Dependency cycle: " + " -> ".join([*visiting, name]))
        task = tasks[name]
        if len(set(task.dependencies)) != len(task.dependencies):
            raise ValueError(f"Duplicate dependency of {name}")
        visiting.append(name)
        for dep in task.dependencies:
            visit(dep)
        visiting.pop()
        ordered[name] = task

    for root in roots:
        visit(root)
    return list(ordered.values())


def identity(value):
    data = json.dumps(value, sort_keys=True, separators=(",", ":")).encode()
    return hashlib.sha256(data).hexdigest()


class Digests:
    """Share file reads only within this invocation, never trust persisted stat data."""

    def __init__(self):
        self.files = {}

    def file(self, path, current):
        key = (current.st_dev, current.st_ino, current.st_size, current.st_mtime_ns, current.st_ctime_ns)
        if key not in self.files:
            digest = hashlib.sha256()
            with path.open("rb") as stream:
                for block in iter(lambda: stream.read(4 << 20), b""):
                    digest.update(block)
            after = path.stat()
            if key != (after.st_dev, after.st_ino, after.st_size, after.st_mtime_ns, after.st_ctime_ns):
                raise ValueError(f"File changed while hashing: {path}")
            self.files[key] = digest.hexdigest()
        return self.files[key]

    def tree(self, path, ancestors=frozenset()):
        try:
            current = path.lstat()
        except FileNotFoundError:
            return None
        mode = current.st_mode
        if stat.S_ISREG(mode):
            return identity([mode, self.file(path, current)])
        inode = current.st_dev, current.st_ino
        if inode in ancestors:
            raise ValueError(f"Symlink loop in input tree: {path}")
        ancestors = ancestors | {inode}
        if stat.S_ISLNK(mode):
            target = os.readlink(path)
            return identity([mode, target, self.tree(path.parent / target, ancestors)])
        if stat.S_ISDIR(mode):
            children = []
            for name in sorted(os.listdir(path)):
                if name in (".git", "__pycache__", ".DS_Store") or name.endswith(".pyc"):
                    continue
                children.append((name, self.tree(path / name, ancestors)))
            return identity([mode, children])
        raise ValueError(f"Expected a regular file, directory or symlink: {path}")

    def snapshot(self, paths):
        return {str(path): self.tree(path) for path in paths}


@contextmanager
def workspace_lock(root):
    # Lock outside build/ and outside publication directories, even when an
    # installer is published to a direct child of the project root.
    fd = os.open(root / ".q8b-build.lock", os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600)
    try:
        try:
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            print("[build] Waiting for the current workspace writer", flush=True)
            fcntl.flock(fd, fcntl.LOCK_EX)
        yield
    finally:
        os.close(fd)


def replace_text(path, value):
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", encoding="utf-8", dir=path.parent, delete=False) as stream:
        scratch = Path(stream.name)
        try:
            stream.write(value)
            stream.flush()
            os.fsync(stream.fileno())
            stream.close()
            scratch.replace(path)
        finally:
            scratch.unlink(missing_ok=True)


def read_receipt(path):
    try:
        obj = json.loads(path.read_bytes())
        if (obj.get("schema") == 1 and isinstance(obj["inputs"], dict) and isinstance(obj["outputs"], dict)
                and obj.get("digest") == identity([obj["inputs"], obj["outputs"]])):
            return obj
    except (OSError, ValueError, KeyError, AttributeError):
        pass
    return None


def differences(previous, inputs, outputs):
    if previous is None:
        return ["missing or invalid receipt"]
    changes = []
    for kind, current in (("inputs", inputs), ("outputs", outputs)):
        old = previous[kind]
        for name in sorted(set(current) | set(old)):
            if current.get(name) != old.get(name) or name not in old or name not in current:
                changes.append(f"{kind}: {name}")
    return changes


class Engine:
    def __init__(self, cache, runner):
        self.cache = cache
        self.runner = runner
        self.digests = Digests()
        self.completed = {}
        self.pending = set()

    def inputs(self, task, *, explain=False):
        values = self.digests.snapshot(task.inputs)
        values["recipe"] = [list(task.command), task.environment]
        try:
            values["toolchain"] = self.runner.toolchain(task, self.digests)
        except (OSError, subprocess.CalledProcessError):
            if not explain:
                raise
            values["toolchain"] = None
        for dep in task.dependencies:
            producer, artifacts = self.completed[dep]
            current = self.digests.snapshot(producer.outputs)
            if current != artifacts:
                raise ValueError(f"Dependency {dep} changed during {task.name}")
            # An existing release and that same release produced in this run
            # must feed identical inputs to the installer.
            values.update(artifacts)
        return values

    def execute(self, task, *, explain=False):
        if not task.outputs:
            if not explain:
                self.runner.run(task)
            self.completed[task.name] = (task, {})
            return ["explicit action"]
        # Outputs in different release directories keep independent receipts.
        key = identity([str(p) for p in task.outputs])[:16]
        path = self.cache / f"{task.name}-{key}.json"
        inputs = self.inputs(task, explain=explain)
        outputs = self.digests.snapshot(task.outputs)
        reasons = differences(read_receipt(path), inputs, outputs)
        reasons.extend(f"missing output: {name}" for name, digest in outputs.items() if digest is None)
        if explain:
            reasons.extend(f"missing input: {name}" for name, digest in inputs.items() if digest is None)
            for dep in task.dependencies:
                if dep in self.pending:
                    reasons.append(f"recheck after {dep}")
            if reasons:
                self.pending.add(task.name)
        elif reasons:
            print(f"[build] {task.name} ({task.backend})  {reasons[0]}", flush=True)
            with self.runner.destination(task) as staging:
                self.runner.run(task, staging)
                if self.inputs(task) != inputs:
                    raise ValueError(f"Inputs changed during {task.name}, retry the build")
                outputs = {}
                for final in task.outputs:
                    candidate = staging / final.name if staging else final
                    if staging and candidate.is_symlink():
                        link = os.readlink(candidate)
                        # The final directory need not exist on first publish.
                        # Resolve ".." against its intended location, not staging.
                        source = Path(os.path.normpath(final.parent / link))
                        if not source.is_file():
                            raise ValueError(f"Invalid artifact link: {final}")
                        outputs[str(final)] = identity([candidate.lstat().st_mode, link, self.digests.tree(source)])
                        continue
                    if not candidate.exists():
                        raise ValueError(f"{task.name} did not produce {final}")
                    outputs[str(final)] = self.digests.tree(candidate)
            receipt = dict(schema=1, inputs=inputs, outputs=outputs, digest=identity([inputs, outputs]))
            replace_text(path, json.dumps(receipt, indent=2, sort_keys=True) + "\n")
        else:
            print(f"[reuse] {task.name}", flush=True)
        self.completed[task.name] = (task, outputs)
        return reasons

    def process(self, tasks, *, explain=False):
        self.pending.clear()
        self.completed.clear()
        self.digests = Digests()
        if not explain:
            if self.cache.is_symlink():
                raise ValueError(f"Expected a local receipt directory: {self.cache}")
            missing = {f"{t.name}: {path}" for t in tasks for path in t.inputs if not path.exists()}
            if missing:
                message = "Missing build inputs:\n  " + "\n  ".join(sorted(missing))
                if any(task.name == "install-seed" for task in tasks):
                    message += "\n准备正式版输入请运行 ./unixnu prepare --firmware-dir DIR --system-dir DIR"
                raise ValueError(message)
        results = {}
        for task in tasks:
            results[task.name] = self.execute(task, explain=explain)
        return results
