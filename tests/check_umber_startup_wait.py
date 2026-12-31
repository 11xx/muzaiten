"""Check that a desktop waiting for its player to start can be asked to quit.

Run in tools/test-session BUILD xvfb-run -a python3 -IB tests/check_umber_startup_wait.py ABSOLUTE_UMBER.
"""
import os
from pathlib import Path
import shutil
import signal
import subprocess as sp
import sys
import tempfile
import time

with tempfile.TemporaryDirectory(prefix="umber-wait-") as home:
    # The desktop runs the command beside it. This one never finishes.
    root = Path(home)
    started = root / "started"
    desktop = root / "muzaiten-umber"
    shutil.copy(sys.argv[1], desktop)
    helper = root / "muzaiten"
    helper.write_text(f"#!/bin/sh\necho $$ > {started}\nexec sleep 60\n")
    helper.chmod(0o755)
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(root / "profile"), SDL_VIDEO_DRIVER="x11",
               SDL_AUDIO_DRIVER="dummy")
    window = sp.Popen([desktop, "--attach-runtime", "--start-runtime", "--no-tray"], env=env)
    try:
        for _ in range(100):
            if started.exists() and started.read_text().strip():
                break
            time.sleep(0.1)
        pid = int(started.read_text())
        time.sleep(1)
        assert window.poll() is None, "the desktop did not wait for its player"
        window.send_signal(signal.SIGTERM)
        try:
            window.wait(5)
        except sp.TimeoutExpired:
            raise AssertionError("the desktop ignores a request to quit while it waits") from None
        finally:
            os.kill(pid, signal.SIGTERM)
    finally:
        window.kill()
        window.wait()
print("quits while waiting")
