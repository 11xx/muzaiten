"""Run in tools/test-session BUILD [xvfb-run -a] python3 -IB tests/check_umber_control.py ABSOLUTE_CLI."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess as sp
import sys
import tempfile


if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run") or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
    sys.exit("Run inside tools/test-session with a private bus.")
cli = Path(sys.argv[1])
if not cli.is_absolute() or not all(cli.with_name(name).is_file() for name in
                                    ("muzaiten", "muzaiten-umber", "muzaiten-runtime")):
    sys.exit("Pass the absolute path to the built muzaiten CLI and its sibling executables.")
if not os.getenv("DISPLAY"):
    os.execvp("xvfb-run", ["xvfb-run", "-a", "-s", "-screen 0 1600x1000x24 -nolisten tcp",
                           sys.executable, "-IB", str(Path(__file__).absolute()), str(cli)])


def ctl(*args, ok=True):
    result = sp.run([cli, "--json", *args], env=env, capture_output=True, timeout=22)
    assert result.returncode == (0 if ok else 1), result
    value = json.loads(result.stdout)
    assert value["ok"] is ok, value
    return value


@contextmanager
def desktop(*options):
    with sp.Popen([cli, "gui", "--backend", "cpu", "--no-tray", "--view", "queue", *options],
                  env=env) as host:
        try:
            yield host
        finally:
            if host.poll() is None:
                host.terminate()
                try:
                    host.wait(12)
                except sp.TimeoutExpired:
                    host.kill()


def quit_and_verify(host):
    receipt = ctl("quit", "--wait", "--timeout", "15000")
    assert receipt["pid"] == host.pid and receipt["exited"] and receipt["exit_code"] == 0, receipt
    assert host.wait(2) == 0 and not control.exists() and not (profile / "state/desktop.lock").exists()
    ctl("instance", ok=False)


def refused(request):
    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(4)
        peer.connect(str(control))
        peer.sendall(json.dumps(request).encode() + b"\n")
        result = json.loads(peer.makefile("rb").readline())
        assert result["ok"] is False, result
        return result


def exercise():
    ctl("instance", ok=False)
    with desktop() as host:
        timeline = ctl("startup", "--wait", "runtime_ready", "--timeout", "15000")
        assert any(p["phase"] == "runtime_ready" and p["ok"] for p in timeline["phases"]), timeline
        phases = ctl("startup", "--wait", "first_meaningful_frame")["phases"]
        names = [p["phase"] for p in phases]
        assert {"main", "first_frame", "runtime_ready", "first_meaningful_frame"} <= set(names), phases
        assert len(names) == len(set(names)) and all(p["ok"] and p["ms"] >= 0 for p in phases)
        times = [p["ms"] for p in phases]
        assert times == sorted(times) and times[-1] > 0, phases
        assert ctl("startup")["phases"] == phases
        ctl("startup", "--wait", "storage_ready", ok=False)
        assert ctl("raise")["ok"]
        owner = ctl("instance", "--wait")
        assert owner["pid"] == host.pid and owner["profile"] == identity and owner["version"], owner
        assert owner["startup_complete"] and owner["null_sink"] and not owner["tray_icon"], owner
        assert owner["owns_runtime"] and not owner["remote_runtime"], owner
        child = ctl("runtime", "status")
        assert child["runtime_socket"] == owner["runtime_socket"] and child["pid"] != host.pid, child

        args = {"timeout_ms": 3000}
        refused({"command": "quit"})
        refused({"command": "quit", "args": {}})
        refused({"command": "quit", "args": {"timeout_ms": 0}})
        refused({"command": "quit", "args": args | {"wait": "true"}})
        refused({"command": "quit", "args": args | {"tier": "admin"}})
        refused({"command": "quit", "args": args, "id": 1})
        refused({"op": "action.activate", "id": 1, "args": args})
        refused({"command": "navigate", "args": args | {"target": "search", "action": "activate"}})
        for command in ("quit", "instance", "startup", "ui-state", "navigate"):
            data = args | {"store_generation": "wrong"}
            if command == "navigate":
                data["target"] = "search"
            assert refused({"command": command, "args": data})["code"] == "wrong-generation"
        with socket.socket(socket.AF_UNIX) as partial:
            partial.connect(str(control))
            partial.sendall(b'{"command":')
            assert ctl("instance")["pid"] == host.pid
        ctl("navigate", "extension:unavailable", "--wait", ok=False)
        assert ctl("ui", "state")["section"] == "queue"
        for target in ("search", "library", "library", "playlists", "files", "files", "history", "extensions", "queue"):
            result = ctl("navigate", target, "--wait", "--timeout", "10000")
            assert result["ready"] and result["target"] == target, result
            ui = ctl("ui", "state")
            assert ui["section"] == target and ui["window_visible"] and not ui["overlay_active"], ui
            assert any(v["target"] == target and v["ready"] for v in ui["views"]), ui
        quit_and_verify(host)
        assert not Path(owner["runtime_socket"]).exists() and not Path(f"/proc/{child['pid']}").exists()

    daemon = ctl("runtime", "start", "--wait")
    try:
        with desktop("--no-start-runtime") as host:
            attached = ctl("instance", "--wait", "--timeout", "15000")
            assert attached["pid"] == host.pid and attached["remote_runtime"] and not attached["owns_runtime"]
            assert attached["runtime_socket"] == daemon["runtime_socket"] and attached["null_sink"] is None
            quit_and_verify(host)
        assert ctl("runtime", "status")["pid"] == daemon["pid"]
        with desktop("--no-start-runtime", "--sheet", "settings") as host:
            assert ctl("instance", "--wait", "--timeout", "15000")["pid"] == host.pid
            assert ctl("ui", "state")["overlay_active"]
            ctl("navigate", "search", "--wait", ok=False)
            assert ctl("ui", "state")["section"] == "queue"
            receipt = ctl("quit")
            assert receipt["requested"] and receipt["pid"] == host.pid and host.wait(10) == 0
        assert ctl("runtime", "status")["pid"] == daemon["pid"]
    finally:
        ctl("runtime", "stop", "--wait")


with tempfile.TemporaryDirectory(prefix="umber-control-") as scratch:
    profile = Path(scratch) / "profile"
    identity = hashlib.sha256(os.fsencode(profile / "state")).hexdigest()
    control = Path(os.environ["XDG_RUNTIME_DIR"]) / ("mzt-ctl-" + identity[:24])
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(profile), MUZAITEN_AUDIO_SINK="fakesink",
               MUZAITEN_DEMO_SILENT_AUDIO="1", SDL_VIDEO_DRIVER="x11", SDL_RENDER_DRIVER="software",
               SDL_AUDIO_DRIVER="dummy", LIBGL_ALWAYS_SOFTWARE="1")
    exercise()
    print("PASS Umber desktop receipts, generation fences, navigation, owned shutdown and attachment")
