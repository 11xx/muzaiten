"""Bring ratings from files in the format of other players into a private library."""

import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import (  # noqa: E402
    UnixJsonClient, isolated_env, make_silent_wav, wait_for_runtime_ready, wrap_dbus)


def database(path, table, rows):
    with sqlite3.connect(path) as store:
        store.execute(table)
        store.executemany(f"INSERT INTO {table.split()[2]} VALUES ({','.join('?' * len(rows[0]))})", rows)
    store.close()
    return path


def main():
    runtime, cli = Path(sys.argv[1]).absolute(), Path(sys.argv[2]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="muzaiten-ratings-") as scratch:
        root = Path(scratch).resolve()
        env, state_root, sock = isolated_env(root)
        music = root / "music"
        songs = [music / name for name in ("a & b.wav", "ç #1 100%.wav", "c.wav", "d.wav")]
        music.mkdir()
        for number, song in enumerate(songs):
            make_silent_wav(song, duration_sec=2 + number)

        def bring(*words, ok=True):
            done = subprocess.run([cli, "--state-root", state_root, "--json", "import", "ratings", *words], env=env,
                                  capture_output=True, text=True, timeout=40)
            assert (done.returncode == 0) == ok, (words, done)
            return json.loads(done.stdout)

        player = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(state_root)]), env=env,
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        try:
            wait_for_runtime_ready(sock, player)
            with UnixJsonClient(str(sock)) as client:
                def ask(command, **args):
                    return client.request({"command": command, "args": args})[0]

                def stars(song):
                    return ask("library-track-details", path=str(song))["rating"]["effective_rating"]

                assert ask("library-roots-add", path=str(music))["ok"]
                ask("library-scan-start")
                deadline = time.monotonic() + 20
                while not all(ask("library-track-details", path=str(song)).get("origin") == "library" for song in songs):
                    assert time.monotonic() < deadline, "the scan did not finish"
                    time.sleep(.1)

                rhythmbox = root / "rhythmdb.xml"
                rhythmbox.write_text('<?xml version="1.0" standalone="yes"?>\n<rhythmdb version="2.0">\n' + "".join(
                    f'  <entry type="{kind}">\n    <title>x &lt;y&gt;</title>\n'
                    f'    <location>{location.replace("&", "&amp;")}</location>\n'
                    f'    <play-count>3</play-count>\n    <rating>{rating}</rating>\n  </entry>\n'
                    for kind, location, rating in (
                        ("song", "file://" + str(songs[0]).replace(" ", "%20"), 4),
                        ("song", songs[1].as_uri(), 3),
                        ("song", (root / "gone.wav").as_uri(), 5),
                        ("song", songs[2].as_uri(), 0),
                        ("iradio", songs[3].as_uri(), 5))) + "</rhythmdb>\n")
                plan = bring(rhythmbox)
                assert (plan["player"], plan["found"], plan["rated"], plan["missing"]) == ("Rhythmbox", 3, 2, 1), plan
                assert plan["first_missing"].endswith("gone.wav") and plan["play_counts_left_out"] == 4, plan
                assert [stars(song) for song in songs] == [-1] * 4, "a plan changed a rating"
                assert bring(rhythmbox, "--apply")["rated"] == 2
                assert [stars(song) for song in songs] == [80, 60, -1, -1]
                assert bring(rhythmbox, "--apply")["same"] == 2

                strawberry = database(root / "strawberry.db",
                                      "CREATE TABLE songs (url TEXT, rating INTEGER DEFAULT -1, playcount INTEGER)",
                                      [(songs[0].as_uri(), 0.5, 1), (songs[2].as_uri(), 0.9, 0), (songs[3].as_uri(), -1, 0)])
                before = strawberry.read_bytes()
                done = bring(strawberry, "--apply")
                assert (done["player"], done["rated"], done["kept"]) == ("Strawberry", 1, 1), done
                assert [stars(song) for song in songs] == [80, 60, 90, -1]
                assert bring(strawberry, "--apply", "--replace")["rated"] == 1 and stars(songs[0]) == 50
                assert strawberry.read_bytes() == before and not list(root.glob("strawberry.db-*"))

                clementine = database(root / "clementine.db",
                                      "CREATE TABLE songs (filename TEXT, rating INTEGER, playcount INTEGER)",
                                      [(songs[3].as_uri(), 0.2, 0)])
                assert bring(clementine)["player"] == "Clementine"
                stickers = database(root / "sticker.sql", "CREATE TABLE sticker (type, uri, name, value)",
                                    [("song", songs[3].name, "rating", "7"), ("song", songs[2].name, "rating", "loud"),
                                     ("song", songs[2].name, "playCount", "12")])
                assert "--music" in bring(stickers, ok=False)["error"]
                assert bring(stickers, "--music", music, "--apply")["rated"] == 1 and stars(songs[3]) == 70

                other = database(root / "other.db", "CREATE TABLE things (a)", [(1,)])
                for wrong in (other, songs[0], root / "gone", root):
                    assert bring(wrong, ok=False)["error"], wrong
        finally:
            subprocess.run([cli, "--state-root", state_root, "runtime", "stop"], env=env, check=False)
            player.wait(10)
        assert "Start muzaiten" in bring(rhythmbox, ok=False)["error"]
        print("ratings from four players match")


if __name__ == "__main__":
    main()
