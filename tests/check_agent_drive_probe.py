"""Exercise navigation through the public command against a private desktop."""

import json
import os
from pathlib import Path
import subprocess
import sys


assert os.environ.get("QT_QPA_PLATFORM") == "offscreen"
assert os.environ.get("MUZAITEN_STATE_ROOT") == "/tmp/profile"
build = Path(sys.argv[1]).resolve()
front = build / "muzaiten"
env = dict(os.environ, MUZAITEN_REFUSE_SECOND_INSTANCE="1")


def command(*args):
    return subprocess.run([front, "--json", *args], env=env, text=True,
                          capture_output=True, timeout=20)


with subprocess.Popen([front, "gui"], env=env, stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL) as desktop:
    try:
        owner = command("instance", "--wait", "--timeout", "15000")
        assert owner.returncode == 0 and json.loads(owner.stdout)["pid"] == desktop.pid, owner
        ready = command("startup", "--wait", "runtime_ready", "--timeout", "15000")
        assert ready.returncode == 0 and any(
            row["phase"] == "runtime_ready" and row["ok"]
            for row in json.loads(ready.stdout)["phases"]), ready
        opened = command("navigate", "queue", "--wait", "--timeout", "15000")
        assert opened.returncode == 0 and json.loads(opened.stdout)["ready"], opened
        state = command("ui", "state")
        assert state.returncode == 0 and json.loads(state.stdout)["section"] == "queue", state
        stopped = command("quit", "--wait", "--timeout", "15000")
        assert stopped.returncode == 0 and json.loads(stopped.stdout)["exited"], stopped
        assert desktop.wait(5) == 0
    finally:
        if desktop.poll() is None:
            desktop.terminate()
            desktop.wait(5)
