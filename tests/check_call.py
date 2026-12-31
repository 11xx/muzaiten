"""Send player commands with `muzaiten call`, and refuse words that a command would ignore."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus  # noqa: E402


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-call-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        songs = [str(root / f"song {number}.wav") for number in range(3)]
        for song in songs:
            make_silent_wav(Path(song), duration_sec=30)

        def ctl(*words, ok=True, text=None):
            done = subprocess.run([cli, "--state-root", state_root, *words], env=env, input=text,
                                  capture_output=True, text=True, timeout=40)
            assert (done.returncode == 0) == ok, (words, done)
            return done

        def call(*words, ok=True, text=None):
            reply = json.loads(ctl("call", *words, ok=ok, text=text).stdout)
            assert reply["ok"] is ok, reply
            return reply

        assert "is muzaiten running?" in call("status", ok=False)["error"]
        for words in ((), ("--loud", "status"), ("status", "[]"), ("status", "{"), ("--timeout", "0", "status")):
            assert call(*words, ok=False)["error"], words
        listed = dict(reversed(line.split("\t")) for line in ctl("call", "--list").stdout.splitlines())
        assert listed["history-list"] == "read" and listed["queue-clear"] == "change", listed

        player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for_runtime_ready(sock, player)
            assert call("enqueue", "-", text=json.dumps({"paths": songs}))["enqueued"] == 3
            playlist = call("playlist-create", json.dumps({"name": "Évening"}))
            assert "Évening" in [row["name"] for row in call("playlists-list")["playlists"]], playlist
            assert call("history-list", '{"limit": 7}')["limit"] == 7
            assert "requires" in call("playlist-tracks", ok=False)["error"]
            assert "unknown command" in call("no-such-command", ok=False)["error"]

            assert len(call("--read-only", "queue")["tracks"]) == 3
            assert "cannot" in call("--read-only", "queue-clear", ok=False)["error"]
            for words in (("queue-clear", "--help"), ("history-list", "--limit", "7"), ("pause", "now")):
                assert "muzaiten call" in ctl(*words, ok=False).stderr, words
            assert len(call("queue")["tracks"]) == 3, "a refused command changed the queue"
            ctl("queue-clear")
            assert call("queue")["tracks"] == []

            # Every listed command is one that the player knows.
            for name, kind in listed.items():
                if kind == "read":
                    done = subprocess.run([cli, "--state-root", state_root, "call", "--read-only", name], env=env,
                                          capture_output=True, text=True, timeout=40)
                    assert "unknown command" not in done.stdout, name
        finally:
            ctl("runtime", "stop")
            player.wait(10)
        print(f"{len(listed)} commands listed")


if __name__ == "__main__":
    main()
