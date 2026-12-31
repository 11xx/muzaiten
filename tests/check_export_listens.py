"""Export a private listening history as JSON lines with the player open, closed and never used."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus  # noqa: E402


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-listens-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        song = root / "Low Tide.wav"
        make_silent_wav(song, duration_sec=2)

        def ctl(*words, ok=True):
            done = subprocess.run([cli, "--state-root", state_root, *words], env=env, cwd=root,
                                  capture_output=True, text=True, timeout=30)
            assert (done.returncode == 0) == ok, (words, done)
            return done

        assert "no listening history" in ctl("export", "listens", "none.jsonl", ok=False).stderr
        assert not (root / "none.jsonl").exists()
        assert "Usage" in ctl("export", "listens", ok=False).stderr

        player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for_runtime_ready(sock, player)
            before = int(time.time())
            ctl("enqueue", "--play", song)
            deadline = time.monotonic() + 15
            while not (lines := ctl("export", "listens", "-").stdout.splitlines()):
                assert time.monotonic() < deadline, "the listen was not recorded"
                time.sleep(.1)
        finally:
            ctl("runtime", "stop")
            player.wait(10)

        assert len(lines) == 1, lines
        listen = json.loads(lines[0])
        assert before <= listen["listened_at"] <= time.time(), listen
        assert listen["track_metadata"]["track_name"] == "Low Tide", listen
        assert listen["track_metadata"]["additional_info"]["duration_ms"] == 2000, listen
        assert str(root) not in lines[0], "a file path leaves with the export"

        reply = json.loads(ctl("--json", "export", "listens", "listens.jsonl").stdout)
        assert reply == {"ok": True, "listens": 1, "undated": 0}, reply
        exported = root / "listens.jsonl"
        assert exported.read_text().splitlines() == lines
        assert exported.stat().st_mode & 0o777 == 0o600
        exported.write_text("kept")
        assert "File exists" in ctl("export", "listens", "listens.jsonl", ok=False).stderr
        assert exported.read_text() == "kept"
        print("exported one listen with the player open and closed")


if __name__ == "__main__":
    main()
