"""Recoverable installation of a verified model directory."""

from collections.abc import Iterator
import contextlib
import fcntl
import os
from pathlib import Path
import shutil
import tempfile


def _try_lock(path: Path, operation: int) -> int | None:
    """Lock an existing file or directory; None when it is held or not lockable."""
    try:
        descriptor = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    except OSError:
        return None
    try:
        fcntl.flock(descriptor, operation)
    except OSError:
        os.close(descriptor)
        return None
    return descriptor


@contextlib.contextmanager
def download_directory(target: Path) -> Iterator[Path]:
    """Yield a private directory beside target and remove it afterwards.

    A killed process cannot clean up. Its directory stays behind unlocked, and
    the next caller removes it.
    """
    parent = target.parent
    prefix = f".{target.name}-download-"
    parent.mkdir(parents=True, exist_ok=True)
    # Holding the parent while a directory is created and locked keeps another
    # caller from taking a new directory for an abandoned one.
    guard = _try_lock(parent, fcntl.LOCK_EX)
    try:
        if guard is not None:
            for leftover in parent.glob(f"{prefix}*"):
                abandoned = _try_lock(leftover, fcntl.LOCK_EX | fcntl.LOCK_NB)
                if abandoned is not None:
                    shutil.rmtree(leftover, ignore_errors=True)
                    os.close(abandoned)
        staging = Path(tempfile.mkdtemp(prefix=prefix, dir=parent))
        held = _try_lock(staging, fcntl.LOCK_EX)
    finally:
        if guard is not None:
            os.close(guard)
    try:
        yield staging
    finally:
        if staging.exists():
            shutil.rmtree(staging)
        if held is not None:
            os.close(held)


def install_directory(staging: Path, target: Path) -> None:
    if not target.exists():
        os.replace(staging, target)
        return
    backup_root = Path(tempfile.mkdtemp(prefix=f".{target.name}-backup-", dir=target.parent))
    backup = backup_root / "previous"
    try:
        os.replace(target, backup)
        try:
            os.replace(staging, target)
        except BaseException:
            os.replace(backup, target)
            raise
    finally:
        # If restoration itself fails, retain the backup for recovery.
        if not backup.exists():
            backup_root.rmdir()
    if backup.exists():
        shutil.rmtree(backup_root)
