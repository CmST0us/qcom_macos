"""Serialize one-shot publishing on the host, including Docker staging."""
from contextlib import contextmanager
import fcntl
from pathlib import Path
import subprocess
import sys
import tempfile


TOP = Path(__file__).resolve().parents[2]
TRIAL = TOP / "build/data-boot/trial"
BACKUPS = TOP / "backups/dualboot-trial"


@contextmanager
def trial_lock(out):
    # Keep the existing device lock across check, arm, recovery and repacking.
    directory = BACKUPS if out.resolve() == TRIAL.resolve() else out
    directory.mkdir(parents=True, exist_ok=True)
    with (directory / ".lock").open("a") as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except BlockingIOError:
            raise SystemExit("Another M3b pack or device operation is in progress") from None
        yield


@contextmanager
def pending_trial(out):
    with trial_lock(out), stage_trial(out) as work:
        yield work


@contextmanager
def stage_trial(out):
    """Atomically publish a pair while the caller holds the host device lock."""
    out.mkdir(parents=True, exist_ok=True)
    # Recovery reads armed.json and the capture directory independently.
    (out / "trial.json").unlink(missing_ok=True)
    (out / "BOOT_XNU.FLAG").unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=out) as temp:
        work = Path(temp)
        yield work
        # The manifest commits the pair. A failed stage has no public output.
        payload, manifest = work / "BOOT_XNU.FLAG", work / "trial.json"
        payload.chmod(0o600)
        manifest.chmod(0o600)
        payload.replace(out / payload.name)
        try:
            manifest.replace(out / manifest.name)
        except OSError:
            (out / payload.name).unlink(missing_ok=True)
            raise


if __name__ == "__main__":
    # A container can have a different lock namespace from the device host.
    # Only its private output directory crosses the boundary.
    with pending_trial(TRIAL) as work:
        result = subprocess.run([*sys.argv[1:], f"ONESHOT_TRIAL_DIR={work.relative_to(TOP)}"], cwd=TOP)
        if result.returncode:
            raise SystemExit(result.returncode)
