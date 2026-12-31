"""Album ratings of a converted library show on the albums that a scan finds, and give way to later edits."""

import json
from pathlib import Path
import socket
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_cutover import LegacyCutover, prep

# Album artist, album, rating in the legacy library, songs.
ALBUMS = [
    ("Mira Vell", "Low Tides", 74, ("Glass Harbour", "Night Ferry")),
    ("The Quiet Ferns", "Moss", 30, ("Paper Moons",)),
    ("The Quiet Ferns", "Low Tides", 0, ("Corridor",)),
    ("Ola Brandt", "Odd Rooms", None, ("Untuned",)),
]


class Runtime:
    """The selected storage of a library, asked over its socket."""

    def __init__(self, case, env):
        self.case, self.env = case, env | {"MUZAITEN_DEMO_SILENT_AUDIO": "1", "MUZAITEN_AUDIO_SINK": "fakesink"}

    def __enter__(self):
        started = json.loads(self.case.run_cli(prep.CTL, "--json", "runtime", "start", "--wait", env=self.env).stdout)
        self.peer = socket.socket(socket.AF_UNIX)
        self.peer.settimeout(20)
        self.peer.connect(started["runtime_socket"])
        self.replies = self.peer.makefile("rb")
        self.sent = 0
        return self

    def __exit__(self, *_):
        self.replies.close()
        self.peer.close()
        self.case.run_cli(prep.CTL, "--json", "runtime", "stop", "--wait", env=self.env)

    def ask(self, command, **args):
        self.sent += 1
        self.peer.sendall(json.dumps({"request_id": self.sent, "command": command, "args": args}).encode() + b"\n")
        while (reply := json.loads(self.replies.readline())).get("request_id") != self.sent:
            pass
        assert reply["ok"], reply
        return reply

    def scan(self, folder):
        self.ask("library-roots-add", path=str(folder), scan_enabled=True, library_enabled=True)
        self.ask("library-scan-start", force=True)
        songs = sum(len(album[3]) for album in ALBUMS)
        deadline = time.monotonic() + 30
        while self.ask("library-tracks", limit=100)["total_count"] != songs \
                or (status := self.ask("library-scan-status"))["running"] or not status["idle"]:
            assert time.monotonic() < deadline, "The scan did not finish"
            time.sleep(0.1)

    def ratings(self, **args):
        return {(album["album_artist"], album["title"]): album["effective_rating"] if album["has_user_rating"] else None
                for album in self.ask("library-albums", limit=100, **args)["albums"]}


class LegacyAlbumRatings(LegacyCutover):
    def library_with_songs(self):
        music = self.root.parent / "music"
        with prep.connect(self.library) as db, db:
            db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(music),))
            for n, (artist, album, rating, songs) in enumerate(ALBUMS):
                folder = music / str(n)
                folder.mkdir(parents=True)
                for i, title in enumerate(songs, 1):
                    path = folder / f"{i}.flac"
                    tags = {"title": title, "artist": artist, "album": album, "track": i}
                    if album == "Moss":
                        tags["MUSICBRAINZ_ALBUMID"] = "00000000-0000-4000-8000-000000000021"
                    subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-f", "lavfi",
                                    "-i", f"sine=frequency={300 + 100 * n + 30 * i}:duration=2",
                                    *(part for tag in tags.items() for part in ("-metadata", "%s=%s" % tag)), path],
                                   check=True, timeout=30)
                    db.execute("INSERT INTO tracks(path,parent_dir,filename,title,artist_name,album_artist_name,album_title,"
                               "track_number,file_size,file_mtime,scanned_at,metadata_scanned,codec) "
                               "VALUES(?,?,?,?,?,?,?,?,?,?,datetime('now'),1,'flac')",
                               (str(path), str(folder), path.name, title, artist, artist, album, i,
                                path.stat().st_size, int(path.stat().st_mtime)))
                if rating is not None:
                    db.execute("INSERT INTO user_album_ratings VALUES(?,?,?,'2024-01-02 03:04:05')", (artist, album, rating))
        return music

    def test_ratings_of_a_converted_library(self):
        music = self.library_with_songs()
        self.prepare("album-ratings")
        self.cutover("confirm")
        expected = {(artist, album): rating for artist, album, rating, _ in ALBUMS}
        low, moss, unrated = (ALBUMS[i][:2] for i in (0, 1, 3))
        with Runtime(self, self.selected()) as runtime:
            runtime.scan(music)
            self.assertEqual(runtime.ratings(), expected)
            by_rating = [album for album in runtime.ratings(sort="rating", sort_desc=True) if expected[album] is not None]
            self.assertEqual([expected[album] for album in by_rating], [74, 30, 0])

        folder = self.root.parent / "checkpoint"
        folder.mkdir(mode=0o700)
        checkpoint = json.loads(self.run_cli(prep.CTL, "checkpoint", "advance", folder, env=self.selected()).stdout)
        tip = checkpoint["segments"][-1]
        recovered = self.root.parent / "recovered"
        self.run_cli(prep.CTL, "checkpoint", "restore", folder,
                     *(checkpoint[key] for key in ("installation", "core_origin", "history_origin")),
                     tip["generation"], tip["sha256"], recovered, "recovery", "--own-library", env=self.selected())
        with Runtime(self, self.selected() | {"MUZAITEN_STATE_ROOT": str(recovered)}) as runtime:
            runtime.scan(music)
            self.assertEqual(runtime.ratings(), expected)

        with Runtime(self, self.selected()) as runtime:
            for (artist, album), change in ((low, {"rating": 50}), (moss, {"clear": True}), (unrated, {"rating": 90})):
                runtime.ask("rate-album", album_artist=artist, album_title=album, **change)
            expected |= {low: 50, moss: None, unrated: 90}
            self.assertEqual(runtime.ratings(), expected)
        with Runtime(self, self.selected()) as runtime:
            self.assertEqual(runtime.ratings(), expected)


if __name__ == "__main__":
    LegacyAlbumRatings("test_ratings_of_a_converted_library").debug()
