"""Exercise navigation through the public command against a private desktop."""

import atexit
from contextlib import closing
import json
import shutil
import sqlite3
import tempfile
import time
import os
from pathlib import Path
import subprocess
import sys


assert os.environ.get("QT_QPA_PLATFORM") == "offscreen"
assert os.environ.get("MUZAITEN_STATE_ROOT") == "/tmp/profile"
build = Path(sys.argv[1]).resolve()
front = build / "muzaiten"
# Checks in one session run concurrently. A desktop on the session's shared
# profile would answer another check's commands.
work = Path(tempfile.mkdtemp(prefix="agent-drive-"))
atexit.register(shutil.rmtree, work, True)
profile = work / "profile"
action = work / "navigation-action"
env = dict(os.environ, MUZAITEN_STATE_ROOT=str(profile), MUZAITEN_REFUSE_SECOND_INSTANCE="1",
           MUZAITEN_TEST_ACTION_FILE=str(action), LD_LIBRARY_PATH=str(build / "tests/shutdown"))


def command(*args):
    return subprocess.run([front, "--json", *args], env=env, text=True,
                          capture_output=True, timeout=20)


with subprocess.Popen([build / "muzaiten-qt-fixture", "--tray", "-testability"], env=env, stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL) as desktop:
    try:
        owner = command("instance", "--wait", "--timeout", "15000")
        assert owner.returncode == 0 and json.loads(owner.stdout)["pid"] == desktop.pid, owner
        ready = command("startup", "--wait", "runtime_ready", "--timeout", "15000")
        assert ready.returncode == 0 and any(
            row["phase"] == "runtime_ready" and row["ok"]
            for row in json.loads(ready.stdout)["phases"]), ready
        action.write_text("window")
        deadline = time.monotonic() + 5
        while json.loads(command("ui", "state").stdout)["window_visible"]:
            assert time.monotonic() < deadline, "window did not close to tray"
            time.sleep(.02)
        opened = command("navigate", "queue", "--wait", "--timeout", "15000")
        assert opened.returncode == 0 and json.loads(opened.stdout)["ready"], opened
        state = command("ui", "state")
        assert state.returncode == 0 and json.loads(state.stdout)["section"] == "queue", state
        assert json.loads(state.stdout)["window_visible"]
        with closing(sqlite3.connect(profile / "data/playlists.sqlite")) as db:
            db.execute("ALTER TABLE playlist_items RENAME TO held_items")
            failed = command("navigate", "playlists", "--wait", "--timeout", "4000")
            assert failed.returncode and "failed to load" in json.loads(failed.stdout)["error"], failed
            view, = (v for v in json.loads(command("ui", "state").stdout)["views"] if v["target"] == "playlists")
            assert view["failed"] and not view["ready"], view
            db.execute("ALTER TABLE held_items RENAME TO playlist_items")
        stopped = command("quit", "--wait", "--timeout", "15000")
        assert stopped.returncode == 0 and json.loads(stopped.stdout)["exited"], stopped
        assert desktop.wait(5) == 0
    finally:
        if desktop.poll() is None:
            desktop.terminate()
            desktop.wait(5)
