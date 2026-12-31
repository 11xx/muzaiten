"""tools/test-session gives checks the same file permissions for every developer."""
import os
from pathlib import Path
import subprocess
import tempfile

SESSION = Path(__file__).resolve().parents[1] / "tools/test-session"

with tempfile.TemporaryDirectory(prefix="muzaiten-session-umask-") as scratch:
    # A stand-in reports what the session would start with, without nesting one.
    stand_in = Path(scratch, "bwrap")
    stand_in.write_text("#!/bin/sh\numask\n")
    stand_in.chmod(0o755)
    env = dict(os.environ, PATH=f"{scratch}:{os.environ['PATH']}")
    for mask in (0o002, 0o022, 0o077):
        inside = subprocess.check_output([SESSION, scratch, "true"], env=env, text=True, umask=mask).strip()
        assert int(inside, 8) == 0o022, f"umask {mask:03o} outside gives {inside} in the session"
