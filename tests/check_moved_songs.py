#!/usr/bin/env python3
"""A renamed folder of rated songs is still the same songs to the listener."""

import argparse
import os
import sqlite3
import subprocess
import sys
import tempfile
import time
from contextlib import closing
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_headless_runtime import UnixJsonClient, isolated_env, wait_for_runtime_ready, wrap_dbus

SONGS = 3
# A scan stores no checksum of a file above 32 MiB.
LARGE = 33 * 1024 * 1024


def song(path: Path, number: int, large: bool) -> None:
    subprocess.run(["ffmpeg", "-v", "error", "-f", "lavfi", "-i", f"anoisesrc=d=2:seed={number}",
                    "-metadata", f"title=Song {number}", "-metadata", "artist=Band", "-metadata", "album_artist=Band",
                    "-metadata", "album=Album", "-metadata", "date=2024", "-metadata", "disc=1",
                    "-metadata", f"track={number}", str(path)], check=True)
    if large:
        os.truncate(path, LARGE)


class Player:
    def __init__(self, runtime: Path, root: Path) -> None:
        env, self.state, sock = isolated_env(root)
        env["MUZAITEN_STORE_GENERATION"] = "core"
        self.process = subprocess.Popen(wrap_dbus([str(runtime), "--state-root", str(self.state)]), env=env,
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wait_for_runtime_ready(sock, self.process)
        self.client = UnixJsonClient(str(sock))

    def ask(self, command: str, **args) -> dict:
        return self.client.request({"command": command, "args": args}, timeout=30)[0]

    def do(self, command: str, **args) -> dict:
        reply = self.ask(command, **args)
        assert reply.get("ok"), (command, reply)
        return reply

    def scan(self) -> None:
        self.do("library-scan-start")
        for _ in range(600):
            time.sleep(0.1)
            status = self.ask("library-scan-status")
            if status.get("idle") and status.get("last_outcome") and not status.get("scan_pending_fill_count"):
                return
        raise AssertionError(f"The scan did not finish: {status}")

    def retry(self, command: str, **args) -> dict:
        # A file is not current while a rating is being written into it.
        for _ in range(50):
            reply = self.ask(command, **args)
            if reply.get("ok"):
                return reply
            time.sleep(0.1)
        raise AssertionError((command, reply))

    def rate(self, path: Path, rating: int) -> None:
        self.retry("rate", path=str(path), rating=rating)

    def wait_for_written_ratings(self) -> None:
        # A rename during the write changes everything that a large file is known by.
        store = next(self.state.rglob("core.sqlite"))
        for _ in range(300):
            time.sleep(0.2)
            with closing(sqlite3.connect(f"file:{store}?mode=ro", uri=True)) as db:
                waiting, = db.execute("""SELECT (SELECT count(*) FROM ops_rating_publication WHERE settled=0)
                    + (SELECT count(*) FROM ops_rating_intent i JOIN ops_file_placement p USING(file_rid)
                        WHERE i.disposition=0 AND p.present=1)""").fetchone()
            if not waiting:
                return
        raise AssertionError("The ratings were not written into the files")

    def library(self) -> tuple[list, list]:
        tracks = self.do("library-tracks", limit=50, offset=0)["tracks"]
        albums = self.do("library-albums", limit=50, offset=0, artist="", sort="title", dir="asc")["albums"]
        return (sorted((track["path"], track["title"], track["album"], track.get("effective_rating", track.get("rating")),
                        bool(track.get("has_user_rating"))) for track in tracks),
                [(album["title"], album["track_count"]) for album in albums])


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("runtime", type=Path)
    parser.add_argument("--large", action="store_true")
    options = parser.parse_args()
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as temp:
        root = Path(temp)
        music = root / "Music"
        folder = music / "Before"
        folder.mkdir(parents=True)
        for number in range(1, SONGS + 1):
            song(folder / f"{number}.mp3", number, options.large)
        player = Player(options.runtime, root)
        try:
            player.do("library-roots-add", path=str(music), scan_enabled=True, library_enabled=True)
            player.scan()
            ratings = {number: 20 * number for number in range(1, SONGS + 1)}
            key = {"core_id": player.do("playlist-create", name="Kept")["core_id"]}
            for number, rating in ratings.items():
                player.rate(folder / f"{number}.mp3", rating)
            player.retry("playlist-add-items", paths=[str(folder / f"{number}.mp3") for number in ratings], **key)
            for name in ("Again", "Later"):
                player.wait_for_written_ratings()
                folder = folder.rename(music / name)
                player.scan()
                expected = [(str(folder / f"{number}.mp3"), f"Song {number}", "Album", rating, True)
                            for number, rating in ratings.items()]
                for _ in range(50):
                    tracks, albums = player.library()
                    if tracks == expected:
                        break
                    time.sleep(0.1)
                assert tracks == expected, (name, tracks)
                assert albums == [("Album", SONGS)], (name, albums)
                rows = player.do("playlist-tracks", **key)["items"]
                assert [row["track"]["path"] for row in rows] == [row[0] for row in expected], (name, rows)
                ratings = {number: rating + 5 for number, rating in ratings.items()}
                for number, rating in ratings.items():
                    player.rate(folder / f"{number}.mp3", rating)
        finally:
            player.ask("runtime-shutdown")
            player.process.wait(20)
    print("Renamed songs keep one row, their album, rating and playlist place")


if __name__ == "__main__":
    main()
