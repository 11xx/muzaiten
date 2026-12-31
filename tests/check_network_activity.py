"""Run with tools/test-session BUILD python3 -IB tests/check_network_activity.py ABSOLUTE_CLI."""
import json
import os
from pathlib import Path
import socket
import struct
import subprocess as sp
import sys
import time

if (os.getenv("HOME"), os.getenv("MUZAITEN_STATE_ROOT"), os.getenv("XDG_RUNTIME_DIR")) != (
        "/tmp/home", "/tmp/profile", "/tmp/run"):
    sys.exit("Run inside tools/test-session.")
CLI = Path(sys.argv[1]).resolve()


def cli(*args):
    return sp.run([CLI, *args], capture_output=True, text=True, timeout=30, check=True).stdout


def contacts():
    uses = json.loads(cli("--json", "network"))["uses"]
    return {use["id"]: use["contacts"] for use in uses if use["contacts"]}


def song(path):
    def chunk(name, data):
        return name + struct.pack("<I", len(data)) + data + b"\0" * (len(data) % 2)
    frames = b"".join(name + struct.pack(">IH", len(text) + 1, 0) + b"\0" + text
                      for name, text in ((b"TPE1", b"Example Artist"), (b"TIT2", b"Example Song")))
    tags = b"ID3\3\0\0\0\0" + bytes([len(frames) >> 7, len(frames) & 127]) + frames
    body = (b"WAVE" + chunk(b"fmt ", struct.pack("<HHIIHH", 1, 1, 8000, 16000, 2, 16))
            + chunk(b"data", bytes(16000 * 60)) + chunk(b"id3 ", tags))
    path.write_bytes(b"RIFF" + struct.pack("<I", len(body)) + body)


info = json.loads(cli("--json", "runtime", "start"))
try:
    # A new profile contacts nobody.
    time.sleep(2)
    assert contacts() == {}, contacts()
    assert "contacted no other computer" in cli("network")

    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(20)
        peer.connect(info["runtime_socket"])
        stream = peer.makefile("rb")

        def send(command, **args):
            peer.sendall(json.dumps({"command": command, "request_id": command, "args": args}).encode() + b"\n")
            while (reply := json.loads(stream.readline())).get("request_id") != command:
                pass
            assert reply["ok"], reply

        # The name never resolves. What counts is that the attempt is listed.
        send("scrobbler-add", kind="custom", endpoint="https://listens.invalid/apis/1", token="private-token",
             backend="memory", enabled=True)
        assert contacts() == {}, contacts()
        music = Path("/tmp/home/music")
        music.mkdir()
        song(music / "song.wav")
        send("library-scan-start", root=str(music))
        deadline = time.monotonic() + 20
        while "Example Song" not in cli("--json", "library-tracks"):
            assert time.monotonic() < deadline, "the song was not found"
            time.sleep(.1)
        send("play-file", path=str(music / "song.wav"))

    deadline = time.monotonic() + 20
    while not contacts():
        assert time.monotonic() < deadline, "the request was not listed"
        time.sleep(.1)
    found = contacts()
    assert set(found) == {"scrobble"} and [row["to"] for row in found["scrobble"]] == ["listens.invalid"], found
    text = cli("network")
    assert "Sending listens\n  Sends: The song you play" in text and "  listens.invalid: " in text, text
    assert "private-token" not in text + json.dumps(found)
finally:
    cli("runtime", "stop")
