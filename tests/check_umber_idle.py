"""Check that an idle window sleeps when Vulkan is missing.

Run in tools/test-session BUILD xvfb-run -a python3 -IB tests/check_umber_idle.py ABSOLUTE_UMBER.
"""
import os
from pathlib import Path
import subprocess as sp
import sys
import tempfile
import time


def wakeups(pid):
    """Times the main thread has gone to sleep."""
    status = Path(f"/proc/{pid}/task/{pid}/status").read_text()
    return int(next(line for line in status.splitlines() if line.startswith("voluntary_ctxt_switches")).split()[1])


def rate(binary, backend):
    with tempfile.TemporaryDirectory(prefix="umber-idle-") as profile:
        env = dict(os.environ, MUZAITEN_STATE_ROOT=profile, SDL_VIDEO_DRIVER="x11", SDL_AUDIO_DRIVER="dummy",
                   VK_DRIVER_FILES="/nonexistent", VK_ICD_FILENAMES="/nonexistent")
        with sp.Popen([binary, "--demo-fixture", "--no-start-runtime", "--no-tray", "--view", "files",
                       "--backend", backend], env=env) as window:
            try:
                time.sleep(2)
                before = wakeups(window.pid)
                time.sleep(3)
                assert window.poll() is None, "the window closed"
                return (wakeups(window.pid) - before) / 3
            finally:
                window.terminate()
                window.wait(10)


cpu, auto = (rate(sys.argv[1], backend) for backend in ("cpu", "auto"))
print(f"wakeups a second: cpu {cpu:.0f}, auto {auto:.0f}")
# Both windows are drawn by the CPU and have nothing to do.
assert auto < cpu + 20, "an idle window keeps waiting for Vulkan"
