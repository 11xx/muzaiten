"""Measure private sequential desktop launches and profile-owner refusal."""

import atexit
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile


assert os.environ.get("QT_QPA_PLATFORM") == "offscreen"
assert os.environ.get("MUZAITEN_STATE_ROOT") == "/tmp/profile"
front = Path(sys.argv[1]).resolve() / "muzaiten"
# Checks in one session run concurrently. A desktop on the session's shared
# profile would refuse, or answer, another check's launches.
work = Path(tempfile.mkdtemp(prefix="startup-probe-"))
atexit.register(shutil.rmtree, work, True)
env = dict(os.environ, SDL_VIDEO_DRIVER="x11", SDL_RENDER_DRIVER="software", SDL_AUDIO_DRIVER="dummy",
           MUZAITEN_DEMO_SILENT_AUDIO="1", MUZAITEN_AUDIO_SINK="fakesink", MUZAITEN_STATE_ROOT=str(work / "profile"), MUZAITEN_REFUSE_SECOND_INSTANCE="1")


def command(*args, timeout=90):
    return subprocess.run([front, *args], env=env, text=True,
                          capture_output=True, timeout=timeout)


for extra in ((), ("--input",)):
    result = command("gui", "--ui", "umber", "--startup-probe", "--samples", "3", "--json", *extra)
    assert result.returncode == 0, result
    report = json.loads(result.stdout)
    assert report["ok"] and len(report["samples"]) == 3 and report["median_ms"] >= 0, report
    for sample in report["samples"]:
        phases = {row["phase"] for row in sample["phases"] if row["ok"]}
        assert {"runtime_ready", "first_frame", "frame_event_loop_ready"} <= phases, sample
        if extra:
            assert "first_input_handled" in phases, sample

with subprocess.Popen([front.with_name("muzaiten-qt-fixture")], env=env, stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL) as desktop:
    try:
        owner = command("--json", "instance", "--wait", "--timeout", "15000")
        assert owner.returncode == 0 and json.loads(owner.stdout)["pid"] == desktop.pid, owner
        refused = command("gui", "--ui", "umber", "--startup-probe", "--json")
        assert refused.returncode != 0, refused
        again = command("--json", "instance")
        assert json.loads(again.stdout)["pid"] == desktop.pid, again
        stopped = command("--json", "quit", "--wait", "--timeout", "15000")
        assert stopped.returncode == 0 and desktop.wait(5) == 0, stopped
    finally:
        if desktop.poll() is None:
            desktop.terminate()
            desktop.wait(5)

with subprocess.Popen([front.with_name("muzaiten-qt-fixture"), "--tray"], env=env, stdout=subprocess.DEVNULL,
                      stderr=subprocess.DEVNULL) as desktop:
    try:
        owner = command("--json", "instance", "--wait", "--timeout", "15000")
        assert owner.returncode == 0 and json.loads(owner.stdout)["tray_icon"] is True, owner
        stopped = command("--json", "quit", "--wait", "--timeout", "15000")
        assert stopped.returncode == 0 and desktop.wait(5) == 0, stopped
    finally:
        if desktop.poll() is None:
            desktop.terminate()
            desktop.wait(5)
