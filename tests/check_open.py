"""Open songs, folders and playlists in a private player, from the CLI and over MPRIS."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import isolated_env, make_silent_wav  # noqa: E402

DESKTOP_ENTRY = Path(__file__).resolve().parents[1] / "packaging/org.11xx.muzaiten.desktop"


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-open-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        for name in ("DISPLAY", "WAYLAND_DISPLAY"):
            env.pop(name, None)
        env["MUZAITEN_RUNTIME_BINARY"] = str(runtime)
        album = root / "The Paper Boats"
        songs = [album / name for name in ("disc 1/01 Low Tide.wav", "disc 1/02 Harbour.wav", "disc 2/01 Ferry.wav")]
        for song in songs:
            song.parent.mkdir(parents=True, exist_ok=True)
            make_silent_wav(song, duration_sec=30)
        (album / "cover.jpg").write_bytes(b"x")
        playlist = album / "evening.m3u8"
        playlist.write_text("#EXTM3U\n#EXTINF:30,The Paper Boats - Ferry\ndisc 2/01 Ferry.wav\n"
                            f"{songs[0].as_uri()}\ngone.wav\nhttps://example.invalid/stream.mp3\n")

        def ctl(*words, ok=True):
            done = subprocess.run([cli, "--state-root", state_root, *words], env=env, cwd=root,
                                  capture_output=True, text=True, timeout=30)
            assert (done.returncode == 0) == ok, (words, done)
            return done

        def opened(*words):
            return json.loads(ctl("--json", "open", *words).stdout)

        def queue():
            reply = json.loads(ctl("--json", "queue").stdout)
            return [row["path"] for row in reply["tracks"]], reply["index"]

        for words, expected in ((("gone.wav",), "no such file"), ((album / "cover.jpg",), "not a supported"),
                                (("https://example.invalid/a.mp3",), "not a local file"),
                                ((root / "home",), "no supported audio files"), ((), "needs a song"),
                                (("--loud", songs[0]), "unknown open option")):
            assert expected in ctl("open", *words, ok=False).stderr, words
        library = root / "songs.mzt"
        library.write_bytes(b"x")
        assert "muzaiten import" in ctl("open", library, ok=False).stderr
        assert not sock.exists(), "a refusal started the player"

        first = opened(songs[1].relative_to(root))
        try:
            assert first == {"ok": True, "opened": 1, "skipped": 0, "limited": False, "started": True}, first
            assert queue() == ([str(songs[1])], 0)
            assert opened(album)["started"] is False
            assert queue() == ([str(songs[1]), *map(str, songs)], 1), queue()
            listed = opened(playlist)
            assert (listed["opened"], listed["skipped"]) == (2, 2), listed
            assert queue()[0][4:] == [str(songs[2]), str(songs[0])] and queue()[1] == 4, queue()
            # One song that is already in the queue plays where it stands.
            ctl("open", songs[2].as_uri())
            assert len(queue()[0]) == 6 and queue()[1] == 3, queue()
            deadline = time.monotonic() + 10
            while json.loads(ctl("--json", "status").stdout)["playback"]["state"] != "playing":
                assert time.monotonic() < deadline, "the opened song does not play"
                time.sleep(.05)

            if shutil.which("gdbus") and os.environ.get("DBUS_SESSION_BUS_ADDRESS"):
                bus = ["gdbus", "call", "--session", "--dest", "org.mpris.MediaPlayer2.muzaiten",
                       "--object-path", "/org/mpris/MediaPlayer2", "--method"]
                extra = root / "10% Rain.wav"
                make_silent_wav(extra, duration_sec=30)
                subprocess.run([*bus, "org.mpris.MediaPlayer2.Player.OpenUri", extra.as_uri()],
                               env=env, check=True, capture_output=True, timeout=10)
                assert queue()[0][6:] == [str(extra)] and queue()[1] == 6, queue()
                refused = subprocess.run([*bus, "org.mpris.MediaPlayer2.Player.OpenUri", "file:///gone.wav"],
                                         env=env, capture_output=True, text=True, timeout=10)
                assert refused.returncode and "InvalidArgs" in refused.stderr, refused
                types = subprocess.run([*bus, "org.freedesktop.DBus.Properties.Get", "org.mpris.MediaPlayer2",
                                        "SupportedMimeTypes"], env=env, check=True, capture_output=True,
                                       text=True, timeout=10).stdout.split("'")[1::2]
                entry = dict(line.split("=", 1) for line in DESKTOP_ENTRY.read_text().splitlines() if "=" in line)
                assert types and set(types) <= set(entry["MimeType"].split(";")), types
                print("opened over MPRIS")
        finally:
            ctl("runtime", "stop", "--wait")
        print("opened songs, a folder and a playlist")


if __name__ == "__main__":
    # A started player outlives the command that opened it, so the bus wraps the whole check.
    if os.environ.get("MUZAITEN_OPEN_CHECK") != "1" and shutil.which("dbus-run-session"):
        os.environ["MUZAITEN_OPEN_CHECK"] = "1"
        os.execvp("dbus-run-session", ["dbus-run-session", "--", sys.executable, "-IB", *sys.argv])
    main()
