"""Run with tools/test-session BUILD python3 -IB tests/check_runtime_timing.py ABSOLUTE_CLI."""
import json
import os
from contextlib import ExitStack
from pathlib import Path
import socket
import subprocess as sp
import sys
import tempfile
import time
import wave


if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run") or not os.getenv("DBUS_SESSION_BUS_ADDRESS"):
    sys.exit("Run inside tools/test-session with a private bus.")
cli = Path(sys.argv[1])
if not cli.is_absolute() or not cli.is_file() or not cli.with_name("muzaiten-runtime").is_file():
    sys.exit("Pass the absolute path to the built CLI beside muzaiten-runtime.")


def ctl(*args, ok=True):
    result = sp.run([cli, "--json", *args], env=env, capture_output=True, timeout=22)
    assert result.returncode == (0 if ok else 1), result
    value = json.loads(result.stdout)
    assert value["ok"] is ok, value
    return value


def exercise(runtime, track):
    assert runtime["headless"] and runtime["started"], runtime
    ctl("instance", ok=False)
    assert ctl("playback-timing", "--last")["plays"] == []
    ctl("playback-timing", "--correlation", "attempt-999", ok=False)
    ctl("playback-timing", "--correlation", "attempt-1", "--last", ok=False)
    ctl("playback-timing", "--timeout", "3600001", ok=False)
    ctl("--state-root", str(track.parent / "other"), "playback-timing", ok=False)

    with socket.socket(socket.AF_UNIX) as peer, peer.makefile("rb") as stream:
        peer.settimeout(6)
        peer.connect(runtime["runtime_socket"])

        def send(**request):
            peer.sendall(json.dumps({"command": "playback-timing"} | request).encode() + b"\n")

        def read():
            return json.loads(stream.readline())

        send(access_tier="semantic")
        assert read()["code"] == "unauthorized-tier"
        send(access_tier="diagnostic", store_generation="wrong")
        assert read()["code"] == "wrong-generation"
        send(args={"profile": "different"})
        assert read()["code"] == "wrong-profile"
        send(args={"timeout_ms": -1})
        assert not read()["ok"]
        # The second reply proves the timing wait is pending before the empty-queue skip.
        send(request_id=1, access_tier="diagnostic", args={"wait": "play-request", "timeout_ms": 5000})
        send(request_id=2, access_tier="diagnostic")
        assert read() == {"request_id": 2, "ok": True, "plays": []}
        ctl("next")
        failed = read()
        assert failed["request_id"] == 1 and not failed["ok"] and failed["error"] == "Timing stage failed", failed
        first, = failed["plays"]
        assert first["rows"][0]["ok"] is False
        ctl("playback-timing", "--last", "--wait", "play-request", ok=False)

        # A later attempt cannot satisfy a pending wait on the failed attempt.
        send(request_id=3, args={"last": True, "wait": "first-audio-rendered", "timeout_ms": 1200})
        send(request_id=4)
        assert read()["request_id"] == 4
        attempt = ctl("enqueue", "--play", str(track))["correlation"]
        assert attempt != first["correlation"]
        play, = ctl("playback-timing", "--correlation", attempt, "--wait", "first-audio-rendered",
                    "--timeout", "10000")["plays"]
        assert play["correlation"] == attempt and any(
            r["process"] == "host" and r["stage"] == "first-audio-rendered" and r["ok"] for r in play["rows"])
        expired = read()
        assert expired["request_id"] == 3 and not expired["ok"] and "Timed out" in expired["error"], expired

    assert ctl("playback-timing", "--correlation", first["correlation"])["plays"] == [first]
    assert ctl("playback-timing", "--last")["plays"][0]["correlation"] == attempt
    assert [p["correlation"] for p in ctl("playback-timing")["plays"]] == [first["correlation"], attempt]
    plain = sp.check_output([cli, "playback-timing", "--last"], env=env, text=True, timeout=5)
    assert f" host {attempt} first-audio-rendered 1" in plain, plain
    started = time.monotonic()
    expired = ctl("playback-timing", "--wait", "absent", "--timeout", "100", ok=False)
    assert "Timed out" in expired["error"] and 0.09 <= time.monotonic() - started < 3, expired


def check_peer(runtime):
    # Even an affirmative envelope needs evidence for the requested host stage.
    spoof = {"ok": True, "plays": [{"correlation": "attempt-1", "rows": [
        {"stage": "first-audio-rendered", "process": "ext:fixture", "ok": True}]}]}
    with ExitStack() as cleanup, socket.socket(socket.AF_UNIX) as server:
        server.bind(runtime["runtime_socket"])
        cleanup.callback(Path(runtime["runtime_socket"]).unlink, missing_ok=True)
        server.settimeout(4)
        server.listen()
        for response in (spoof, None):
            args = [cli, "--json", "playback-timing", "--wait", "first-audio-rendered", "--timeout", "500"]
            with sp.Popen(args, env=env, stdout=sp.PIPE) as client, server.accept()[0] as peer:
                peer.settimeout(3)
                with peer.makefile("rb") as stream:
                    request = json.loads(stream.readline())
                assert request["command"] == "playback-timing" and request["args"]["profile"] == runtime["profile"]
                if response:
                    peer.sendall(json.dumps(response).encode() + b"\n")
                result = json.loads(client.communicate(timeout=3)[0])
                assert client.returncode == 1 and not result["ok"], result
                assert ("Invalid" if response else "Timed out") in result["error"], result


with tempfile.TemporaryDirectory(prefix="runtime-timing-") as scratch:
    env = dict(os.environ, MUZAITEN_STATE_ROOT=str(Path(scratch) / "profile"),
               MUZAITEN_DEMO_SILENT_AUDIO="1", MUZAITEN_AUDIO_SINK="fakesink")
    track = Path(scratch) / "silent.wav"
    with wave.open(str(track), "wb") as audio:
        audio.setparams((1, 2, 44100, 0, "NONE", "not compressed"))
        audio.writeframes(bytes(44100 * 2 * 10))
    ctl("playback-timing", ok=False)
    runtime = ctl("runtime", "start", "--wait")
    try:
        exercise(runtime, track)
    finally:
        ctl("runtime", "stop", "--wait")
    ctl("playback-timing", ok=False)
    check_peer(runtime)
    print("PASS headless playback timing, deferred waits, attempt selection and IPC fences")
