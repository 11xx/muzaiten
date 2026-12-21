"""Exercise real Umber startup under tools/test-session with an absolute CLI path."""

from concurrent.futures import ThreadPoolExecutor
import json
import math
import os
from pathlib import Path
import socket
import statistics
import subprocess
import sys
import tempfile


assert os.environ.get("MUZAITEN_STATE_ROOT") == "/tmp/profile"
assert os.environ.get("XDG_RUNTIME_DIR") == "/tmp/run" and os.environ.get("DBUS_SESSION_BUS_ADDRESS")
assert os.environ.get("QT_QPA_PLATFORM") == "offscreen"
cli = Path(sys.argv[1])
assert cli.is_absolute()
desktop = cli.with_name("muzaiten-umber")
gui = ["gui", "--backend", "cpu"]
probe = [*gui, "--startup-probe", "--json"]


def run(*args, binary=cli, success=True, timeout=45):
    result = subprocess.run([binary, *args], capture_output=True, env=env, text=True, timeout=timeout)
    assert (result.returncode == 0 if success else result.returncode > 0), result
    return result


def report(*args, **kwargs):
    result = run(*args, **kwargs)
    body = json.loads(result.stdout)
    assert body["ok"] is kwargs.get("success", True), result
    return body


def phases(sample, *, remote, with_input):
    assert sample["ok"] is True and sample["remote_runtime"] is remote, sample
    times = {row["phase"]: row["ms"] for row in sample["phases"] if row["ok"] is True}
    assert len(times) == len(sample["phases"]), sample
    assert all(math.isfinite(ms) and ms >= 0 for ms in times.values()), times
    assert times["first_frame"] <= times["frame_event_loop_ready"], times
    assert 0 < times["runtime_ready"] <= times["first_meaningful_frame"], times
    assert times["first_frame"] <= times["first_meaningful_frame"], times
    assert ("first_input_handled" in times) == with_input, times
    if with_input:
        assert times["first_input_handled"] >= times["first_meaningful_frame"], times
    return times


def incomplete_peer(path, fault):
    """Answer enough real requests to distinguish a connected socket from readiness."""
    seen = set()
    with socket.socket(socket.AF_UNIX) as server:
        server.bind(str(path))
        server.listen()
        server.settimeout(8)

        def serve():
            conn, _ = server.accept()
            conn.settimeout(8)
            with conn, conn.makefile("rb") as stream:
                for line in stream:
                    request = json.loads(line)
                    command = request["command"]
                    seen.add(command)
                    if fault == "silent":
                        continue
                    reply = dict(ok=True, request_id=request["request_id"])
                    if command == "hello":
                        reply.update(protocol_version=2, incarnation=1, multiplexed_requests=True)
                    elif command == "subscribe":
                        reply.update(subscribed=True)
                    elif command == "status":
                        reply.update(playback={"state": "Stopped"})
                    elif command == "queue":
                        reply.update(tracks=[])
                    elif command == "runtime-info":
                        reply.update(protocol_version=2, headless=True, startup_complete=fault != "starting",
                                     pid=os.getpid(), incarnation=1)
                    elif command == "library-tracks":
                        reply.update(tracks=None if fault == "malformed" else [], total_count=0, offset=0)
                    conn.sendall((json.dumps(reply) + "\n").encode())

        with ThreadPoolExecutor(max_workers=1) as pool:
            worker = pool.submit(serve)
            report("--startup-probe", "--backend", "cpu", "--no-tray", "--runtime-socket", str(path),
                   binary=desktop, success=False, timeout=10)
            try:
                worker.result(timeout=2)
            except (BrokenPipeError, ConnectionResetError):
                pass
        assert {"silent": "hello", "starting": "runtime-info", "malformed": "library-tracks"}[fault] in seen, seen


with tempfile.TemporaryDirectory(prefix="umber-boot-") as directory:
    work = Path(directory)
    root = work / "profile"
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(root), MUZAITEN_DEMO_SILENT_AUDIO="1",
               MUZAITEN_AUDIO_SINK="fakesink", SDL_VIDEO_DRIVER="dummy",
               SDL_RENDER_DRIVER="software", SDL_AUDIO_DRIVER="dummy")
    lock = root / "state/desktop.lock"
    try:
        run(*gui, "--attach-runtime", success=False, timeout=8)
        report(*probe, "--attach-runtime", success=False)
        report(*probe, "--demo-fixture", success=False)
        report(*probe, "--no-start-runtime", success=False)
        run(*gui, "--start-runtime", success=False, timeout=8)
        report(*probe, "--attach-runtime", "--start-runtime", "--runtime-socket", str(work / "missing"),
               success=False)
        run("--json", "runtime", "status", success=False)

        for fault in ("silent", "starting", "malformed"):
            incomplete_peer(work / fault, fault)

        result = report(*probe, "--samples", "2", "--input", "--timing", timeout=95)
        assert len(result["samples"]) == 2
        rows = [phases(sample, remote=False, with_input=True) for sample in result["samples"]]
        for name in rows[0]:
            assert result["median_phases_ms"][name] == statistics.median(r[name] for r in rows), result
        assert result["median_ms"] == result["median_phases_ms"]["runtime_ready"]
        assert not lock.exists()
        run("--json", "runtime", "status", success=False)

        started = report(*probe, "--attach-runtime", "--start-runtime")
        phases(started["samples"][0], remote=True, with_input=False)
        owner = report("--json", "runtime", "status")
        assert owner["headless"] and owner["startup_complete"]
        attached = report("--startup-probe", "--attach-runtime", "--runtime-socket", owner["runtime_socket"],
                          "--backend", "cpu", "--tray", "--input", "--timing", binary=desktop)
        phases(attached, remote=True, with_input=True)
        assert not lock.exists()

        # A fresh, partially written desktop lease must be respected even on SDL dummy.
        lock.touch(exist_ok=False)
        report(*probe, success=False)
        report("--startup-probe", "--runtime-socket", owner["runtime_socket"], binary=desktop, success=False)
        lock.unlink()
        assert report("--json", "runtime", "status")["pid"] == owner["pid"]
        stopped = report("--json", "runtime", "stop", "--wait", "--timeout", "10000")
        assert stopped["clean"] and stopped["drained"] and stopped["pid"] == owner["pid"], stopped

        # Overlong explicit socket override must fail cleanly with an actionable error (no SIGABRT).
        overlong_sock = "/tmp/" + ("x" * 120) + ".sock"
        bad_sock = run("--startup-probe", "--runtime-socket", overlong_sock, "--backend", "cpu",
                       binary=desktop, success=False, timeout=10)
        assert bad_sock.returncode == 1 and "107" in bad_sock.stderr, bad_sock

        # Long XDG_RUNTIME_DIR (>= 115-byte natural socket path): C++ runtime/CLI and C Umber
        # compute the same private fallback socket and start, attach, and shut down cleanly.
        long_seg = "very-long-profile-runtime-segment-0123456789abcdef"
        long_run = work / long_seg / long_seg
        long_profile = work / long_seg / "deep-profile"
        long_run.mkdir(parents=True, exist_ok=True)
        long_run.chmod(0o700)
        long_env = dict(env, XDG_RUNTIME_DIR=str(long_run), MUZAITEN_STATE_ROOT=str(long_profile))
        try:
            long_probe = subprocess.run([cli, *probe, "--attach-runtime", "--start-runtime"],
                                        capture_output=True, env=long_env, text=True, timeout=45)
            assert long_probe.returncode == 0, long_probe
            long_body = json.loads(long_probe.stdout)
            phases(long_body["samples"][0], remote=True, with_input=False)
            long_status = subprocess.run([cli, "--json", "runtime", "status"],
                                         capture_output=True, env=long_env, text=True, timeout=15)
            assert long_status.returncode == 0, long_status
            long_owner = json.loads(long_status.stdout)
            assert len(long_owner["runtime_socket"].encode("utf-8")) <= 106, long_owner
            long_stop = subprocess.run([cli, "--json", "runtime", "stop", "--wait", "--timeout", "10000"],
                                       capture_output=True, env=long_env, text=True, timeout=15)
            assert long_stop.returncode == 0, long_stop
            long_stopped = json.loads(long_stop.stdout)
            assert long_stopped["clean"] and long_stopped["drained"], long_stopped
        except BaseException:
            subprocess.run([cli, "--json", "runtime", "stop", "--wait", "--timeout", "10000"],
                           env=long_env, capture_output=True, timeout=15)
            raise
    except BaseException:
        subprocess.run([cli, "--json", "runtime", "stop", "--wait", "--timeout", "10000"],
                       env=env, capture_output=True, timeout=15)
        raise
