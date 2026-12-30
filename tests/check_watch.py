"""Follow a private player with `muzaiten watch` through changes, a long burst and its exit."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import (  # noqa: E402
    UnixJsonClient, isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus)


def wait_until(read, what, timeout=10.0):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if read():
            return
        time.sleep(.02)
    raise AssertionError(f"timed out waiting for {what}")


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-watch-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        songs = [root / f"song {number}.wav" for number in range(3)]
        for song in songs:
            make_silent_wav(song, duration_sec=30)

        def ctl(*words, ok=True):
            done = subprocess.run([cli, "--state-root", state_root, *words], env=env, capture_output=True,
                                  text=True, timeout=10)
            assert (done.returncode == 0) == ok, (words, done)
            return done

        def lines(path):
            return path.read_text().splitlines()

        def watch(name, *words):
            path = root / name
            with path.open("w") as out:
                return subprocess.Popen([cli, "--state-root", state_root, "watch", *words], env=env, stdout=out), path

        def start():
            process = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            wait_for_runtime_ready(sock, process)
            return process

        assert "is muzaiten running?" in ctl("watch", ok=False).stderr
        assert json.loads(ctl("--json", "watch", ok=False).stdout)["ok"] is False
        assert "--retry" in ctl("watch", "--bogus", ok=False).stderr

        waiting, waiting_out = watch("waiting", "--retry")
        wait_until(lambda: lines(waiting_out) == ["not running"], "the line for a closed player")
        player = start()
        text, text_out = watch("text")
        data, data_out = watch("data", "--json")
        try:
            wait_until(lambda: lines(text_out) == ["stopped"], "the first line")
            wait_until(lambda: lines(data_out), "the first object")
            ctl("enqueue", "--play", *songs)
            wait_until(lambda: "playing: ? - song 0" in lines(text_out), "the first song")
            ctl("next")
            wait_until(lambda: lines(text_out)[-1] == "playing: ? - song 1", "the next song")
            ctl("pause")
            wait_until(lambda: lines(text_out)[-1] == "paused: ? - song 1", "the pause")

            # The player cuts off a client that leaves 256 messages unacknowledged.
            with UnixJsonClient(str(sock)) as client:
                for step in range(300):
                    assert client.request({"command": "volume", "args": {"percent": step % 50 + 1}})[0]["ok"]
            wait_until(lambda: json.loads(lines(data_out)[-1])["playback"]["volume"] == 50, "the last volume")
            before = len(lines(data_out))
            assert before > 300, before
            ctl("seek", "12")
            wait_until(lambda: len(lines(data_out)) > before
                       and 12 <= json.loads(lines(data_out)[-1])["playback"]["elapsed"] < 13, "the seek")

            rows = [json.loads(line) for line in lines(data_out)]
            assert all(row["ok"] for row in rows)
            status = json.loads(ctl("--json", "status").stdout)
            assert rows[-1]["track"] == status["track"], (rows[-1]["track"], status["track"])
            assert set(rows[-1]) <= set(status) | {"ok"}, set(rows[-1]) - set(status)
            spoken = lines(text_out)
            assert all(a != b for a, b in zip(spoken, spoken[1:])), "a line repeats"
        finally:
            ctl("runtime", "stop")
            player.wait(10)

        assert text.wait(5) == 0 and data.wait(5) == 0
        assert lines(text_out)[-1] == "not running"
        assert json.loads(lines(data_out)[-1]) == {"ok": False, "running": False}
        assert waiting.poll() is None
        player = start()
        try:
            wait_until(lambda: lines(waiting_out)[-1] != "not running", "the player's return")
        finally:
            ctl("runtime", "stop")
            player.wait(10)
            waiting.terminate()
            waiting.wait(5)
        print(f"{len(rows)} objects and {len(spoken)} lines")


if __name__ == "__main__":
    main()
