"""Export private playlists as M3U8 files and move them together with their music."""

import json
from pathlib import Path
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import (  # noqa: E402
    UnixJsonClient, isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus)


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-playlists-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        real, music = root / "disk/all", root / "Music/all"
        songs = [real / name for name in ("Boats/Low Tide.wav", "#1 Harbour.wav", "é/Ferry.wav")]
        for song in songs:
            song.parent.mkdir(parents=True, exist_ok=True)
            make_silent_wav(song, duration_sec=2)
        music.parent.symlink_to(real.parent)
        paths = [str(music / song.relative_to(real)) for song in songs]

        def export(*words, ok=True):
            done = subprocess.run([cli, "--state-root", state_root, "--json", "export", "playlists", *words], env=env,
                                  capture_output=True, text=True, timeout=40)
            assert (done.returncode == 0) == ok, (words, done)
            return json.loads(done.stdout)

        def entries(file):
            lines = file.read_text().splitlines()
            assert lines[0] == "#EXTM3U" and lines[1].startswith("#PLAYLIST:"), lines
            return [line for line in lines if not line.startswith("#")]

        assert "Start muzaiten" in export(root / "none", ok=False)["error"] and not (root / "none").exists()
        player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for_runtime_ready(sock, player)
            with UnixJsonClient(str(sock)) as client:
                assert client.request({"command": "library-roots-add", "args": {"path": str(music)}})[0]["ok"]
                client.request({"command": "library-scan-start"})
                deadline = time.monotonic() + 20
                while client.request({"command": "library-tracks"})[0]["total_count"] < 3:
                    assert time.monotonic() < deadline, "the scan did not finish"
                    time.sleep(.1)
                for name, chosen in (("Évening/Late", paths), ("évening:late", paths[:1]), ("...", paths[1:2]), ("x" * 300, [])):
                    assert client.request({"command": "playlist-create", "args": {"name": name, "paths": chosen}})[0]["ok"]

            out = real / "Playlists"
            done = export(out)
            assert (done["playlists"], done["songs"], done["left_out"]) == (4, 5, 0), done
            files = sorted(out.iterdir())
            assert len(files) == 4 and len({file.name.lower() for file in files}) == 4, files
            whole = out / "Évening_Late.m3u8"
            listed = entries(whole)
            assert "#EXTINF:2,Low Tide" in whole.read_text().splitlines(), whole.read_text()
            assert len(listed) == 3 and not any(line.startswith("/") for line in listed), listed

            moved = root / "phone"
            real.rename(moved)
            for file in (moved / "Playlists").iterdir():
                for line in entries(file):
                    assert (file.parent / line).is_file(), (file, line)
            moved.rename(real)

            beside = export(real / "beside", "--absolute")
            assert beside["ok"] and entries(real / "beside/Évening_Late.m3u8") == paths, beside
            assert (real / "#1 Harbour.wav").is_file()
            export(real)
            assert "./#1 Harbour.wav" in entries(real / "Évening_Late.m3u8")

            (files[0]).write_text("my notes")
            again = export(out, ok=False)
            assert (again["playlists"], again["kept_files"]) == (0, 4), again
            again = export(out, "--replace", ok=False)
            assert (again["playlists"], again["kept_files"]) == (3, 1) and files[0].read_text() == "my notes", again
            assert export(songs[0], ok=False)["error"]
        finally:
            subprocess.run([cli, "--state-root", state_root, "runtime", "stop"], env=env, check=False)
            player.wait(10)
        print("exported playlists still find their songs after a move")


if __name__ == "__main__":
    main()
