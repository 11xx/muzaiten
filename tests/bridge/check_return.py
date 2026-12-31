"""Go back from an adopted library and compare what a listener finds on both sides."""

from contextlib import closing, contextmanager
import json
import os
from pathlib import Path
import random
import re
import shutil
import signal
import sqlite3
import subprocess
import sys
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
CALLER = Path(sys.argv.pop(5)).resolve()
import check_delivery as delivery

cutover, prep = delivery.cutover, delivery.prep
track, uri = prep.legacy_fixture.track, prep.legacy_fixture.uri
STAMP, OLD = delivery.STAMP, "2020-02-03 04:05:06"
STORES = ("library", "playlists", "history", "state")
SERVICE = "muzaiten-ext:org.example.service/18446744073709551615"


def rows(path, sql, *values):
    with closing(sqlite3.connect(path.as_uri() + "?mode=ro", uri=True)) as db:
        return db.execute(sql, values).fetchall()


def tree(root):
    """Every file with its bytes, so a refusal can be shown to change nothing."""
    return {str(path.relative_to(root)): path.read_bytes() if path.is_file() else None
            for path in sorted(root.rglob("*")) if not {"cache", ".cache"} & set(path.relative_to(root).parts)}


class Case:
    """One synthetic installation: an older library, its upgrade, and the way back."""

    def __init__(self, fixture, ordinary):
        self.fixture, self.root = fixture, fixture.root
        if ordinary:
            self.use_desktop_directories()
        self.data, self.state = fixture.data, fixture.state
        self.music = self.root.parent / "Música ☂"
        self.older = dict(fixture.env, MUZAITEN_DEMO_SILENT_AUDIO="1", MUZAITEN_AUDIO_SINK="fakesink")
        self.unset = {key: value for key, value in self.older.items() if key != "MUZAITEN_STORE_GENERATION"}
        self.newer = dict(self.older, MUZAITEN_STORE_GENERATION="selected")
        if ordinary:
            self.older = self.unset

    def use_desktop_directories(self):
        """The layout of an ordinary installation, whose start follows the selected library."""
        fixture = self.fixture
        env = {key: value for key, value in fixture.env.items() if not key.startswith("MUZAITEN_")}
        # Only the usual folders of an account are certain to serve one library.
        env["HOME"] = str(self.root)
        usual = {"data": self.root / ".local/share", "state": self.root / ".local/state",
                 "config": self.root / ".config", "cache": self.root / ".cache"}
        for category, parent in usual.items():
            parent.mkdir(mode=0o700, parents=True)
            env[f"XDG_{category.upper()}_HOME"] = str(parent)
            if (self.root / category).exists():
                (self.root / category).rename(parent / "muzaiten")
            else:
                (parent / "muzaiten").mkdir(mode=0o700)
        fixture.env = env
        fixture.data, fixture.state = (usual[category] / "muzaiten" for category in ("data", "state"))
        fixture.library, fixture.history = (fixture.data / f"{store}.sqlite" for store in ("library", "history"))

    def live(self, store):
        return (self.state if store == "state" else self.data) / f"{store}.sqlite"

    def add_songs(self, count):
        self.music.mkdir()
        self.songs = []
        with prep.connect(self.live("library")) as db, db:
            db.execute("INSERT INTO scan_roots(path,name,scan_enabled,library_enabled,created_at) VALUES(?,'Music',1,1,?)",
                       (str(self.music), OLD))
            for n in range(count):
                self.songs.append(self.song(n))
                path = Path(self.songs[-1])
                info = path.stat()
                db.execute("""INSERT INTO tracks(id,path,parent_dir,filename,title,artist_name,album_artist_name,album_title,
                    duration_ms,file_size,file_mtime,scanned_at,codec,metadata_scanned,musicbrainz_recording_id)
                    VALUES(?,?,?,?,?,'Fixture Artist','Fixture Artist','Fixture Album',2000,?,?,?,'wav',1,?)""",
                    (100 + n, str(path), str(self.music), path.name, f"Título {n}", info.st_size, int(info.st_mtime), OLD,
                     self.recording(n) if n % 2 == 0 else None))
        return self.songs

    @staticmethod
    def recording(n):
        return f"{n:08d}-0000-4000-8000-000000000077"

    def song(self, n):
        """A file whose audio differs from every other one."""
        path = self.music / f"{n:03d} Canção.wav"
        path.write_bytes(prep.legacy_fixture.wav(f"Título {n}".encode("latin-1"), self.recording(n).encode(),
                                                 (0, 40 + n, 0, -40 - n)))
        os.utime(path, (1600000000, 1600000000))
        return str(path)

    def upgrade(self, name="return"):
        self.before = {store: self.live(store).read_bytes() for store in STORES}
        self.generation = self.fixture.prepare(name)["generation"]
        self.fixture.cutover("confirm")
        self.folder = self.data / "generations" / self.generation

    def client(self, env=None):
        return delivery.history_client(self.fixture, env or self.newer)

    def caller(self, verb, env=None, expected=0, **extra):
        env = dict(env or self.unset, **{f"MUZAITEN_RETURN_{key.upper()}": value for key, value in extra.items()})
        return self.fixture.run_cli(CALLER, verb, env=env, expected=expected)

    def record(self, env=None, **plan):
        self.caller("record", env=env or self.newer, plan=json.dumps(plan))

    def restore(self):
        """Opens a new generation from a recovery point of the present one."""
        folder = self.root.parent / "recovery"
        folder.mkdir(mode=0o700)

        def run(*command):
            return json.loads(self.fixture.run_cli(prep.CTL, "checkpoint", *command, env=self.newer).stdout)
        made = run("advance", folder)
        tip = made["segments"][-1]
        run("activate", folder, *(made[key] for key in ("installation", "core_origin", "history_origin")), tip["generation"],
            tip["sha256"], self.root, self.generation, "restored", "--own-library", "--bridge-successor", self.generation)

    def go_back(self, *options, expected=0):
        reply = self.fixture.run_cli(prep.CTL, "--json", "legacy-bridge", "go-back", *options, env=self.unset,
                                     expected=expected)
        return json.loads(reply.stdout)

    def refusal(self, *options):
        return self.go_back(*options, expected=2)["issues"][0]["error"]

    def archive(self):
        note = json.loads((self.data / "legacy-return.json").read_text())
        assert note["complete"], note
        return Path(note["generations"]).parent, Path(note["state_archive"])

    def check_originals(self, test):
        data, state = self.archive()
        for store in STORES:
            kept = (state if store == "state" else data) / "originals" / f"{store}.sqlite"
            test.assertEqual(kept.read_bytes(), self.before[store], store)

    def original(self, store):
        data, state = self.archive()
        return (state if store == "state" else data) / "originals" / f"{store}.sqlite"


def ok(reply):
    assert reply["ok"], reply
    return reply


def steady(request):
    """Repeats a command that lost the race with the player's own background writes, as a client does."""
    def ask(command, **arguments):
        for _ in range(100):
            reply = request(command, **arguments)
            if "frontier does not match" not in reply.get("error", ""):
                break
            time.sleep(0.05)
        return reply
    return ask


def scan(request, folder):
    ok(request("library-roots-add", path=str(folder), scan_enabled=True))
    ok(request("library-scan-start"))
    delivery.wait_for(lambda: request("library-scan-status")["idle"])


def stars(value):
    """The older player shows and stores tenths of the scale."""
    return None if value is None or value < 0 else (value + 5) // 10 * 10


def playlists(request):
    return {row["name"]: row for row in ok(request("playlists-list"))["playlists"]}


def places(request, playlist):
    return ok(request("playlist-tracks", core_id=playlist["core_id"], limit=5000))["items"]


def edit(request, command, playlist, **arguments):
    return ok(request(command, core_id=playlist["core_id"], **arguments))


def newer_view(request):
    """Playlists, queues and listens as the adopted library shows them."""
    queue = ok(request("queue"))
    saved = ok(request("queue-snapshots-list"))
    return {
        "playlists": sorted((name, row["comment"], [(place["track"]["title"], place["comment"])
                                                    for place in places(request, row)])
                            for name, row in playlists(request).items()),
        "queue": ([row["title"] for row in queue["tracks"]], queue["index"],
                  queue["play_next_insert_index"] if queue["index"] >= 0 else -1),
        "saved": {group: [(entry["name"], [row["title"] for row in
                                          ok(request("queue-snapshot-tracks", key=entry["key"]))["tracks"]])
                          for entry in saved[group]] for group in ("saved", "backlog", "radio_backlog")},
        "history": sorted((row["listened_at_secs"], row["track"]["title"])
                          for row in ok(request("history-list", limit=5000))["rows"]),
    }


def older_view(case):
    """The same from the older databases."""
    settings = {key: json.loads(value) for key, value in rows(case.live("state"),
                "SELECT key,value FROM settings WHERE key LIKE 'queue.%'")}
    cursor, saved = settings["queue.cursor"], settings.get("queue.snapshots", {})
    lists = case.live("playlists")
    return {
        "playlists": sorted((name, comment or "", [(title, note or "") for title, note in rows(lists,
                             "SELECT title_snapshot,comment FROM playlist_items WHERE playlist_id=? ORDER BY ordinal", key)])
                            for key, name, comment in rows(lists, "SELECT id,name,comment FROM playlists")),
        "queue": ([row["title"] for row in settings["queue.state"]["tracks"]], cursor["index"],
                  cursor["playNextInsertIndex"]),
        "saved": {group: [(entry["name"], [row["title"] for row in entry["tracks"]]) for entry in saved.get(key, [])]
                  for group, key in (("saved", "saved"), ("backlog", "backlog"), ("radio_backlog", "radioBacklog"))},
        "history": sorted(rows(case.live("history"), "SELECT listened_at,title FROM listens UNION ALL "
                                                     "SELECT listened_at,title FROM imported_listens")),
    }


def older_ratings(case, store=None):
    """What the older player shows for each path, by its own rule."""
    found = {}
    for path, scanned, user, pending in rows(store or case.live("library"), """SELECT k.path,t.rating_0_100,u.rating_0_100,p.status
            FROM (SELECT path FROM tracks UNION SELECT track_path FROM user_track_ratings) k
            LEFT JOIN tracks t ON t.path=k.path LEFT JOIN user_track_ratings u ON u.track_path=k.path
            LEFT JOIN pending_track_rating_writes p ON p.track_path=k.path"""):
        overlay = pending is not None and user is not None
        found[path] = stars(user if overlay or scanned is None or scanned < 0 else scanned)
    return found


def differing(case, store, table, key):
    """The keys whose row is not, cell for cell, what the older library held before the upgrade."""
    original, live = case.original(store), case.live(store)
    columns = [row[1] for row in rows(original, f"PRAGMA table_info({table})")]
    place = columns.index(key)
    was, now = ({row[place]: row for row in
                rows(path, f"SELECT {','.join(columns)} FROM {table}")} for path in (original, live))
    return {item for item in was.keys() | now.keys() if was.get(item) != now.get(item)}


@contextmanager
def installation(songs=8, ordinary=True):
    with cutover.LegacyCutover().fixture() as fixture:
        case = Case(fixture, ordinary)
        case.add_songs(songs)
        yield case


class LegacyReturnEdits(unittest.TestCase):
    maxDiff = None

    def test_untouched_library_keeps_every_cell(self):
        with installation() as case:
            case.upgrade()
            before = tree(case.root)
            report = case.go_back("--preview")
            self.assertEqual((report["carried"], report["stays"], report["preview"]), ({}, {}, True))
            self.assertEqual(tree(case.root), before)
            with case.client() as request:
                scan(request, case.music)
            before = tree(case.root)
            self.assertLessEqual(set(case.go_back("--preview")["carried"]), {"settings", "music_folders"})
            self.assertEqual(tree(case.root), before)
            self.assertEqual(case.go_back()["stays"], {})
            case.check_originals(self)
            for store, table, key in (("library", "tracks", "id"), ("library", "user_track_ratings", "track_path"),
                                      ("library", "pending_track_rating_writes", "track_path"),
                                      ("library", "user_track_flags", "track_path"), ("playlists", "playlists", "id"),
                                      ("playlists", "playlist_items", "id"), ("history", "listens", "id"),
                                      ("history", "listen_deliveries", "listen_id"), ("history", "play_events", "id"),
                                      ("history", "rating_events", "id")):
                self.assertEqual(differing(case, store, table, key), set(), table)
            changed = differing(case, "state", "settings", "key")
            self.assertFalse({key for key in changed if key.startswith("queue.")}, changed)

    def test_ratings(self):
        with installation() as case:
            a, b, c, d, e, f, *_ = case.songs
            with prep.connect(case.live("library")) as db, db:
                db.executemany("INSERT INTO user_track_ratings VALUES(?,?,?)",
                               [(a, 70, OLD), (b, 45, OLD), (c, 90, OLD), (d, 30, OLD)])
                db.execute("UPDATE tracks SET rating_0_100=90,rating_source='musicbee-compatible' WHERE path=?", (c,))
            before = older_ratings(case)
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=a, rating=55))
                ok(request("rate", path=c, clear=True))
                ok(request("rate", path=e, rating=100))
                ok(request("rate", path=f, rating=0))
                ok(request("rate", path=f, clear=True))
                ok(request("prefer", path=a, preference="like"))
                ok(request("prefer", path=e, preference="dislike"))
            report = case.go_back("--preview")
            self.assertEqual(report["stays"], {"loves": {"count": 1, "names": ["Fixture Artist - Título 0"]},
                                               "dislikes": {"count": 1, "names": ["Fixture Artist - Título 4"]}})
            self.assertEqual(report["carried"]["ratings"], 3)
            case.go_back()
            self.assertEqual(older_ratings(case), {**before, a: 60, c: None, e: 100})
            self.assertEqual(rows(case.live("library"), "SELECT rating_0_100 FROM user_track_ratings WHERE track_path=?", a),
                             [(55,)])
            self.assertEqual(differing(case, "library", "user_track_ratings", "track_path"), {a, c, e})
            recorded = rows(case.live("history"), "SELECT track_path,old_user_rating,new_rating FROM rating_events"
                                                  " WHERE source_surface='go-back' ORDER BY track_path")
            self.assertEqual(recorded, [(a, 70, 55), (c, 90, None), (e, None, 100)])
            with case.client(case.older) as request:
                shown = {row["path"]: stars(row.get("effective_rating")) for row in ok(request("library-tracks"))["tracks"]}
                self.assertEqual([shown[path] for path in (a, b, c, d, e)], [60, 50, None, 30, 100])

    def test_playlists(self):
        with installation() as case:
            songs = case.songs
            with prep.connect(case.live("playlists")) as db, db:
                for key, title in ((20, "Kept"), (21, "Renamed"), (22, "Deleted"), (23, "Edited ☂")):
                    db.execute("INSERT INTO playlists VALUES(?,?,NULL,1500000000,1500000001)", (key, title))
                    db.executemany("""INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,added_at,
                        modified_at,status) VALUES(?,?,?,?,1500000002,1500000003,'matched')""",
                        [(key, place, songs[n], f"Título {n}") for place, n in enumerate((0, 1, 0, 2, 0))])
                db.execute("""INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,duration_ms,added_at,
                    modified_at,status,external_id) VALUES(23,5,?,'Web',-1,1,2,'matched','18446744073709551615')""", (SERVICE,))
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                held = playlists(request)
                edit(request, "playlist-rename", held["Renamed"], name="Renomeada", comment="Nota")
                edit(request, "playlist-delete", held["Deleted"])
                items = [row["occurrence_id"] for row in places(request, held["Edited ☂"])]
                edit(request, "playlist-remove-items", held["Edited ☂"], occurrence_ids=items[2:3])
                order = [items[4], items[0], items[5], items[3], items[1]]
                edit(request, "playlist-reorder-items", held["Edited ☂"], occurrence_ids=order)
                edit(request, "playlist-add-items", held["Edited ☂"], paths=[songs[3], songs[0], songs[3]])
                edit(request, "playlist-edit-comment", held["Edited ☂"], occurrence_id=items[0], comment="Nota ☂")
                ok(request("playlist-create", name="Nova", comment="Outra", items=[{"path": songs[4]},
                    {"path": SERVICE, "title": "Web", "artist": "Å"}, {"path": songs[4]}]))
                expected = newer_view(request)
            self.assertEqual(case.go_back()["carried"]["playlists"], 4)
            found = older_view(case)
            self.assertEqual(found["playlists"], expected["playlists"])
            self.assertEqual(differing(case, "playlists", "playlists", "id") & {5, 20}, set())
            lists = case.live("playlists")
            self.assertEqual(rows(lists, "SELECT track_path FROM playlist_items WHERE playlist_id=23 ORDER BY ordinal"),
                             [(path,) for path in (songs[0], songs[0], SERVICE, songs[2], songs[1], songs[3], songs[0], songs[3])])
            self.assertEqual(rows(lists, "SELECT external_id,duration_ms,added_at,modified_at FROM playlist_items"
                                         " WHERE playlist_id=23 AND track_path=?", SERVICE), [("18446744073709551615", -1, 1, 2)])
            (nova,), = rows(lists, "SELECT id FROM playlists WHERE name='Nova'")
            self.assertEqual(rows(lists, "SELECT track_path,status FROM playlist_items WHERE playlist_id=? ORDER BY ordinal", nova),
                             [(songs[4], "matched"), (SERVICE, "matched"), (songs[4], "matched")])
            with case.client(case.older) as request:
                self.assertEqual({name: row["track_count"] for name, row in playlists(request).items()},
                                 {"Synthetic repeats": 4, "Kept": 5, "Renomeada": 5, "Edited ☂": 8, "Nova": 3})

    def test_queues(self):
        with installation() as case:
            songs = case.songs
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                kept = ok(request("queue-snapshots-list"))["saved"][0]
                ok(request("queue-clear"))
                ok(request("enqueue", paths=[songs[n] for n in (3, 1, 3)]))
                ok(request("queue-snapshot-save-as", name="Fila ☂"))
                ok(request("enqueue", paths=[songs[5]]))
                ok(request("queue-remove", rows=[1]))
                expected = newer_view(request)
            report = case.go_back()
            self.assertEqual((report["carried"]["current_queue"], report["stays"]), (1, {}))
            found = older_view(case)
            self.assertEqual(found["queue"], expected["queue"])
            self.assertCountEqual(found["saved"]["saved"], expected["saved"]["saved"])
            original = json.loads(rows(case.original("state"), "SELECT value FROM settings WHERE key='queue.snapshots'")[0][0])
            live = json.loads(rows(case.live("state"), "SELECT value FROM settings WHERE key='queue.snapshots'")[0][0])
            self.assertIn(original["saved"][0], live["saved"])
            with case.client(case.older) as request:
                queue = ok(request("queue"))
                self.assertEqual([row["path"] for row in queue["tracks"]], [songs[3], songs[3], songs[5]])
                self.assertEqual({row["name"] for row in ok(request("queue-snapshots-list"))["saved"]}, {kept["name"], "Fila ☂"})

    def test_what_only_the_newer_library_holds(self):
        # An ordinary installation shares its service sign-ins between both sides, an isolated one does not.
        with installation(ordinary=False) as case:
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                a, b = (row["recording_id"] for row in ok(request("library-tracks"))["tracks"][:2])
            case.fixture.run_cli(prep.CTL, "--json", "identity", "accept", a, b, env=case.newer)
            with prep.connect(case.folder / "bridge-runtime/state/extensions.sqlite") as db, db:
                db.execute("INSERT INTO connections(id,extension_id,fingerprint,account_hash,generation) VALUES('c','org.example',x'',x'',1)")
            stays = case.go_back()["stays"]
            self.assertEqual(stays["service_connections"], {"count": 1, "names": ["org.example"]})
            self.assertEqual(stays["song_matches"]["count"], 1)
            self.assertTrue(stays["song_matches"]["names"][0].startswith("Fixture Artist - "))

    def test_replaced_file(self):
        with installation() as case:
            a, b, c, *_ = case.songs
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                for path in (a, b, c):
                    ok(request("rate", path=path, rating=80))
                ok(request("track-flags-set", flag="never_radio", on=True, paths=[a, b]))
            Path(a).write_bytes(Path(case.songs[5]).read_bytes() + b"\0\0")
            Path(c).unlink()
            report = case.go_back()
            self.assertEqual(report["stays"], {"replaced_files": {"count": 1, "names": ["Fixture Artist - Título 0"]}})
            library = case.live("library")
            self.assertEqual(rows(library, "SELECT track_path FROM user_track_ratings WHERE rating_0_100=80 ORDER BY 1"), [(b,), (c,)])
            self.assertEqual(rows(library, "SELECT count(*) FROM pending_track_rating_writes WHERE track_path=?", a), [(0,)])
            self.assertEqual(rows(library, "SELECT track_path FROM user_track_flags WHERE never_radio=1 AND track_path IN (?,?)", a, b),
                             [(b,)])

    def test_replaced_file_of_the_same_size_and_second(self):
        with installation() as case:
            a, other = case.songs[0], case.songs[4]
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=a, rating=80))
                ok(request("track-flags-set", flag="never_radio", on=True, paths=[a]))
            self.assertEqual(Path(a).stat().st_size, Path(other).stat().st_size)
            Path(a).write_bytes(Path(other).read_bytes())
            os.utime(a, ns=(1600000000500000000, 1600000000500000000))
            report = case.go_back()
            self.assertEqual(report["stays"], {"replaced_files": {"count": 1, "names": ["Fixture Artist - Título 0"]}})
            self.assertEqual(differing(case, "library", "user_track_ratings", "track_path"), set())
            self.assertEqual(differing(case, "library", "user_track_flags", "track_path"), set())

    def test_another_file_after_a_scan_missed_the_song(self):
        with installation() as case:
            case.upgrade()
            path = Path(case.song(30))
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=str(path), rating=80))
                ok(request("track-flags-set", flag="never_radio", on=True, paths=[str(path)]))
                path.unlink()
                ok(request("library-scan-start"))
                delivery.wait_for(lambda: request("library-scan-status")["idle"])
            # An absent file takes its edits along.
            self.assertNotIn("replaced_files", case.go_back("--preview")["stays"])
            path.write_bytes(Path(case.songs[4]).read_bytes() + b"\0\0\0\0")
            report = case.go_back()
            self.assertEqual(report["stays"], {"replaced_files": {"count": 1, "names": ["Fixture Artist - Título 30"]}})
            for table in ("user_track_ratings", "user_track_flags", "pending_track_rating_writes"):
                self.assertEqual(rows(case.live("library"), f"SELECT count(*) FROM {table} WHERE track_path=?", str(path)), [(0,)])

    def test_replaced_file_after_a_scan(self):
        with installation() as case:
            other, same, *_ = (case.songs[n] for n in (0, 2))
            case.upgrade()
            fresh = case.song(30)
            with case.client() as request:
                scan(request, case.music)
                for path in (other, same, fresh):
                    ok(request("rate", path=path, rating=80))
            Path(other).write_bytes(Path(case.songs[4]).read_bytes() + b"\0\0")
            Path(same).write_bytes(Path(same).read_bytes() + b"\0\0")
            Path(fresh).write_bytes(Path(case.songs[6]).read_bytes() + b"\0\0\0\0")
            reply = case.fixture.run_cli(prep.CTL, "legacy-bridge", "go-back", "--preview", env=case.unset)
            self.assertIn("replaced files: 3\n    Another file is in the place", reply.stdout)
            with case.client() as request:
                ok(request("library-scan-start"))
                delivery.wait_for(lambda: request("library-scan-status")["idle"])
                shown = {row["path"]: row.get("effective_rating") for row in ok(request("library-tracks"))["tracks"]}
            # The scan tells another song from new contents of the same one. An edit
            # whose song is gone stays in the archive and is listed.
            self.assertEqual([shown[path] for path in (other, same, fresh)], [None, 80, None])
            stays = case.go_back()["stays"]
            self.assertEqual(stays["replaced_files"], {"count": 1, "names": ["Fixture Artist - Título 0"]})
            self.assertEqual(stays["ratings_without_a_file"]["count"], 1)
            found = older_ratings(case)
            self.assertEqual([found.get(path) for path in (other, same, fresh)],
                             [stars(shown[path]) for path in (other, same, fresh)])

    def test_rating_tag_written_by_the_newer_library(self):
        with installation() as case:
            path = str(case.music / "tagged.flac")
            subprocess.run(["ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "sine=duration=1", "-metadata", "TITLE=Tagged",
                            "-metadata", "ARTIST=Fixture Artist", "-metadata", "RATING=20", path], check=True)
            os.utime(path, (1600000000, 1600000000))
            case.upgrade()
            before = Path(path).stat()
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=path, rating=80))
                delivery.wait_for(lambda: Path(path).stat().st_mtime_ns != before.st_mtime_ns)
                time.sleep(0.5)
            report = case.go_back()
            self.assertEqual((report["stays"], older_ratings(case)[path]), ({}, 80))

    def test_cleared_match(self):
        with installation() as case:
            with prep.connect(case.live("playlists")) as db, db:
                db.execute("INSERT INTO playlists VALUES(20,'Matches',NULL,1500000000,1500000001)")
                db.executemany("""INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,added_at,
                    modified_at,status) VALUES(20,?,?,?,1500000002,1500000003,'matched')""",
                    [(n, case.songs[n], f"Título {n}") for n in range(3)])
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                held = playlists(request)["Matches"]
                edit(request, "playlist-edit-match", held, occurrence_id=places(request, held)[1]["occurrence_id"], clear=True)
            case.go_back()
            self.assertEqual(rows(case.live("playlists"), "SELECT track_path,status FROM playlist_items WHERE playlist_id=20"
                                                          " ORDER BY ordinal"),
                             [(case.songs[0], "matched"), (None, "pending"), (case.songs[2], "matched")])

    def test_temporary_queue_entries(self):
        with installation() as case:
            songs = case.songs
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                ok(request("queue-clear"))
                ok(request("enqueue", paths=songs[:2]))
                ok(request("queue-append", paths=[songs[2], songs[3]], ephemeral=True))
                ok(request("queue-remove", rows=[2]))
                ok(request("enqueue", paths=[songs[4]]))
            runtime = case.folder / "bridge-runtime/state/state.sqlite"
            marks = json.loads(rows(runtime, "SELECT value FROM settings WHERE key='queue.ephemeral'")[0][0])
            run = "0c0f7d0a-33cd-4f1f-8f14-5e1a3c3c9a01"
            marks.update(generated=marks["ids"], generated_provenance={marks["ids"][0]: {"via": "autoplay", "run": run}},
                         autoplay_run=run, autoplay_via="autoplay")
            with prep.connect(runtime) as db, db:
                db.execute("UPDATE settings SET value=? WHERE key='queue.ephemeral'", (json.dumps(marks),))
            case.go_back()
            queue = json.loads(rows(case.live("state"), "SELECT value FROM settings WHERE key='queue.state'")[0][0])
            place = {row["occurrenceId"]: row["path"] for row in queue["tracks"]}
            self.assertEqual(list(place.values()), [songs[0], songs[1], songs[3], songs[4]])
            for marked in (queue["ephemeral"], queue["generated"], queue["generated_provenance"]):
                self.assertEqual([place[key] for key in marked], [songs[3]])
            self.assertEqual(queue["autoplay_run"], run)

    def test_temporary_entries_of_the_older_queue(self):
        with installation() as case:
            songs = case.songs
            older = {"queueId": "mine", "queueSourceKind": "queue", "ephemeral": ["old-1", "old-2"], "generated": ["old-2"],
                     "generated_provenance": {"old-2": {"via": "autoplay"}},
                     "tracks": [{"path": path, "title": f"Título {n}", "occurrenceId": f"old-{n}"} for n, path in enumerate(songs[:3])]}
            queue = "SELECT value FROM settings WHERE key='queue.state'"
            with prep.connect(case.live("state")) as db, db:
                db.execute("UPDATE settings SET value=? WHERE key='queue.state'", (json.dumps(older),))
                db.execute("UPDATE settings SET value=? WHERE key='queue.cursor'",
                           (json.dumps({"queueId": "mine", "index": 0, "playNextInsertIndex": 1}),))
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            self.assertNotIn("current_queue", case.go_back("--preview")["carried"])
            with case.client() as request:
                ok(request("queue-remove", rows=[1]))
                ok(request("enqueue", paths=[songs[4]]))
            case.go_back()
            found = json.loads(rows(case.live("state"), queue)[0][0])
            marked = {row["occurrenceId"]: row["path"] for row in found["tracks"]}
            self.assertEqual(list(marked.values()), [songs[0], songs[2], songs[4]])
            self.assertEqual([[marked[key] for key in found[kind]] for kind in ("ephemeral", "generated", "generated_provenance")],
                             [[songs[2]]] * 3)

    def test_combined_settings(self):
        with installation() as case:
            held = {"id": "mine", "name": "Mine", "backend": "gstreamer", "mode": "bit-perfect", "sink": "alsa",
                    "device": "hw:7", "softwareVolume": False, "readAheadMb": 64, "openingCacheMb": 9}
            ranking = {"rules": [], "excludes": [{"glob": "*/Old/*", "scope": "path"}]}
            exclusions = [{"kind": "artist", "value": "Older"}]
            older = {"playback.profile": held, "search.ranking": ranking, "taste.exclusions": exclusions}
            with prep.connect(case.live("library")) as db, db:
                db.executemany("INSERT INTO app_settings VALUES(?,?,?)", [(key, json.dumps(value), OLD) for key, value in older.items()])
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                ok(request("audio-profile-set", read_ahead_mb=128))
                ok(request("taste-profile-exclude", kind="artist", value="Newer"))
            # Back to a default, and without what the older library excludes.
            with prep.connect(case.folder / "bridge-runtime/data/library.sqlite") as db, db:
                db.execute("UPDATE app_settings SET value=json_set(value,'$.openingCacheMb',32) WHERE key='playback.profile'")
                db.execute("""UPDATE app_settings SET value='[{"kind":"artist","value":"Newer"}]' WHERE key='taste.exclusions'""")
            report = case.go_back()
            found = {key: json.loads(value) for key, value in rows(case.live("library"), "SELECT key,value FROM app_settings"
                     " WHERE key IN ('playback.profile','search.ranking','taste.exclusions')")}
            self.assertEqual(found["playback.profile"], {**found["playback.profile"], **held, "readAheadMb": 128})
            self.assertEqual(found["search.ranking"], ranking)
            self.assertCountEqual(found["taste.exclusions"], [*exclusions, {"kind": "artist", "value": "Newer"}])
            self.assertEqual(report["stays"]["settings_at_their_default"]["names"].count("taste.exclusions"), 1)
            self.assertIn("playback.profile openingCacheMb", report["stays"]["settings_at_their_default"]["names"])

    def test_forgotten_imports(self):
        with installation() as case:
            a, b, c, *_ = case.songs
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            row = dict(artist="Fixture Artist", duration_ms=120000)
            later = int(time.time()) + 86400
            case.record(imported=[dict(row, path=a, title="Título 0", at=1400000000, row="1"),
                                  dict(row, path=b, title="Título 1", at=1400000100, row="2"),
                                  dict(row, path=a, title="Título 0", at=later, row="3")])
            with case.client() as request:
                ok(request("history-forget-behavior", path=a, include_imported=True))
                ok(request("history-forget-behavior", path=c, include_imported=True))
            case.record(plays=[dict(row, path=a, title="Título 0", at=later + 10)])
            self.assertEqual(case.go_back()["carried"]["imported_listens"], 2)
            self.assertEqual(rows(case.live("history"), "SELECT listened_at,matched_track_path FROM imported_listens ORDER BY 1"),
                             [(1400000100, b), (later, a)])

    def test_two_listens_in_one_second(self):
        first, second = delivery.IDS[:2]
        with installation() as case, delivery.loopback() as (port, _):
            delivery.source_routes(case.fixture, port)
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            row = dict(title="Same", artist="Fixture", duration_ms=120000, at=STAMP + 100)
            case.record(listens=[dict(row, path=case.songs[0]), dict(row, path=case.songs[1])])
            ledger = case.folder / "bridge-runtime/state/scrobble-delivery.sqlite"
            held = {json.loads(body)["path"]: listen for listen, body in rows(case.folder / "history.sqlite",
                    "SELECT event_id,body FROM history_runtime WHERE kind='native-snapshot'") if b"Same" in body}
            self.assertEqual(set(held), set(case.songs[:2]))
            with prep.connect(ledger) as db, db:
                db.execute("UPDATE scrobble_delivery SET sent=1 WHERE listen_id=? AND destination_id=?", (held[case.songs[0]], first))
                db.execute("UPDATE scrobble_delivery SET sent=1 WHERE listen_id=? AND destination_id=?", (held[case.songs[1]], second))
            report = case.go_back()
            kept, = rows(case.live("history"), "SELECT id,path FROM listens WHERE listened_at=?", STAMP + 100)
            sent = {target for (target,) in rows(case.live("history"), "SELECT destination_id FROM listen_deliveries"
                    " WHERE listen_id=? AND sent=1", kept[0])}
            self.assertEqual(sent & {first, second}, {first} if kept[1] == case.songs[0] else {second})
            self.assertEqual(report["stays"]["listens"], {"count": 1, "names": ["Fixture - Same"]})
            left, = {*held.values()} - {held[kept[1]]}
            (owed,), = rows(case.archive()[0] / "generations" / case.generation / "bridge-runtime/state/scrobble-delivery.sqlite",
                            "SELECT count(*) FROM scrobble_delivery WHERE sent=0 AND listen_id=?", left)
            self.assertGreater(owed, 0)
            self.assertEqual(report["stays"]["waiting_scrobbles"]["count"], owed)

    def test_scrobbles_from_before_a_restore(self):
        with installation(ordinary=False) as case, delivery.loopback() as (port, events):
            delivery.source_routes(case.fixture, port)
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            case.record(listens=[dict(path=case.songs[0], title="Before", artist="Fixture", duration_ms=120000, at=STAMP + 100)])
            ledger = case.folder / "bridge-runtime/state/scrobble-delivery.sqlite"
            (waiting,), = rows(ledger, "SELECT count(*) FROM scrobble_delivery WHERE ready=1 AND sent=0 AND listened_at=?", STAMP + 100)
            self.assertGreater(waiting, 0)
            case.restore()
            report = case.go_back()
            self.assertEqual(report["stays"]["waiting_scrobbles"]["count"], waiting)
            self.assertEqual(rows(case.live("history"), "SELECT count(*) FROM listen_deliveries d JOIN listens l ON l.id=d.listen_id"
                                                        " WHERE l.listened_at=?", STAMP + 100), [(0,)])
            self.assertEqual(events, [])

    @staticmethod
    def numbered_song(case, n):
        """A song of another album, with a disc and a track number."""
        path = Path(case.song(n))
        body = path.read_bytes()
        tag = body.index(b"ID3 ")
        numbers = b"".join(key + len(value).to_bytes(4, "big") + b"\0\0\0" + value[1:]
                           for key, value in ((b"TRCK", b"\x001/1"), (b"TPOS", b"\x001/1")))
        frames = body[tag + 18:].rstrip(b"\0").replace(b"Fixture Album", b"Another Album") + numbers
        held = b"ID3\x03\0\0" + bytes(len(frames) >> shift & 0x7f for shift in (21, 14, 7, 0)) + frames
        body = body[8:tag] + b"ID3 " + len(held).to_bytes(4, "little") + held + b"\0" * (len(held) % 2)
        path.write_bytes(b"RIFF" + len(body).to_bytes(4, "little") + body)

    @staticmethod
    def numbered_releases(case):
        return [name for (name,) in rows(case.folder / "core.sqlite", """SELECT DISTINCT r.public_id FROM ops_file_capture c
            JOIN identity t ON t.public_id=c.track JOIN track k ON k.track_rid=t.rid JOIN identity r ON r.rid=k.release_rid""")]

    def test_releases_that_share_an_older_album(self):
        album = "SELECT album_title,rating_0_100 FROM user_album_ratings"
        with installation() as case:
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO user_album_ratings VALUES('Fixture Artist','Another Album',20,?)", (OLD,))
            case.upgrade()
            self.numbered_song(case, 60)
            self.numbered_song(case, 61)
            with case.client() as request:
                scan(request, case.music)
                first, second = self.numbered_releases(case)
                ok(request("rate-album", release=first, rating=40))
                ok(request("rate-album", release=second, rating=60))
                ok(request("rate", path=case.songs[0], rating=80))
            report = case.go_back("--preview")
            self.assertEqual((report["carried"].get("album_ratings"), report["stays"]["album_ratings"]["count"]), (None, 2))
            self.assertEqual(report["carried"]["ratings"], 1)
            case.go_back()
            self.assertEqual(rows(case.live("library"), album), [("Another Album", 20)])
            shutil.rmtree(case.fixture.workspace)
            case.fixture.workspace.mkdir(mode=0o700)
            case.upgrade("again")
            with case.client() as request:
                scan(request, case.music)
                for release in self.numbered_releases(case):
                    ok(request("rate-album", release=release, rating=60))
            report = case.go_back()
            self.assertEqual((report["carried"]["album_ratings"], report["stays"].get("album_ratings")), (1, None))
            self.assertEqual(rows(case.live("library"), album), [("Another Album", 60)])

    def test_album_ratings(self):
        with installation() as case:
            case.upgrade()
            self.numbered_song(case, 60)
            with case.client() as request:
                scan(request, case.music)
                core = case.folder / "core.sqlite"
                numbered, = self.numbered_releases(case)
                loose = [name for (name,) in rows(core, "SELECT public_id FROM identity WHERE public_id LIKE 'release!_0%' ESCAPE '!'")
                         if name != numbered]
                for release in (numbered, *loose[:2]):
                    ok(request("rate-album", release=release, rating=40))
                ok(request("rate-album", release=loose[0], clear=True))
            report = case.go_back()
            self.assertEqual((report["carried"]["album_ratings"], report["stays"]["album_ratings"]["count"]), (1, 2))
            self.assertEqual(rows(case.live("library"), "SELECT album_artist_name,album_title,rating_0_100 FROM user_album_ratings"),
                             [("Fixture Artist", "Another Album", 40)])

    def test_radio_profiles_of_an_isolated_library(self):
        with installation(ordinary=False) as case:
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
                ok(request("radio-profile-edit", action="create", name="Noite ☂"))
            self.assertEqual(case.go_back()["stays"]["radio_profiles"], {"count": 1, "names": ["Noite ☂"]})

    def test_exclusion_in_another_spelling(self):
        with installation() as case:
            older = [{"kind": "artist", "value": "Björk"}]
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO app_settings VALUES('taste.exclusions',?,?)", (json.dumps(older), OLD))
            case.upgrade()
            with case.client() as request:
                ok(request("taste-profile-exclude", kind="artist", value="BJÖRK"))
                ok(request("taste-profile-exclude", kind="album", value="Björk"))
            self.assertNotIn("settings_at_their_default", case.go_back()["stays"])
            found = json.loads(rows(case.live("library"), "SELECT value FROM app_settings WHERE key='taste.exclusions'")[0][0])
            self.assertEqual(found, [*older, {"kind": "album", "value": "Björk"}])

    def test_the_older_player_shows_what_went_back(self):
        with installation() as case:
            songs = case.songs
            with prep.connect(case.live("playlists")) as db, db:
                db.execute("INSERT INTO playlists VALUES(20,'Matches',NULL,1500000000,1500000001)")
                db.executemany("""INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,added_at,
                    modified_at,status) VALUES(20,?,?,?,1500000002,1500000003,'matched')""",
                    [(n, songs[n], f"Título {n}") for n in range(3)])
            case.upgrade()
            with case.client() as request:
                request = steady(request)
                scan(request, case.music)
                held = playlists(request)["Matches"]
                edit(request, "playlist-edit-match", held, occurrence_id=places(request, held)[1]["occurrence_id"], clear=True)
                ok(request("rate", path=songs[0], rating=80))
                ok(request("taste-profile-exclude", kind="artist", value="Björk"))
                ok(request("playlist-create", name="Nova", paths=songs[:2]))
                edit(request, "playlist-play", playlists(request)["Nova"])
                ok(request("queue-append", paths=[songs[3]], ephemeral=True))
            case.go_back()
            with case.client(case.older) as request:
                listed = {row["name"]: row["id"] for row in ok(request("playlists-list"))["playlists"]}
                places_shown = ok(request("playlist-tracks", id=listed["Matches"]))["items"]
                self.assertEqual([(row["status"], row["track"]["path"]) for row in places_shown],
                                 [("matched", songs[0]), ("pending", ""), ("matched", songs[2])])
                self.assertEqual(places_shown[0]["track"]["effective_rating"], 80)
                self.assertIn(songs[3], [row["path"] for row in ok(request("queue"))["tracks"]])
                difference = ok(request("queue-playlist-diff"))
                self.assertEqual(difference["ephemeral_count"], 1, difference)
                excluded = ok(request("taste-profile-status"))["exclusions"]
                self.assertEqual([row["value"] for row in excluded if row["kind"] == "artist"], ["Björk"])

    @staticmethod
    def prefer_copies(case, groups, pins):
        """Copies the audio index knows as one song, and the listener's choice among them."""
        with closing(sqlite3.connect(case.data / "features.sqlite")) as db, db:
            db.execute("CREATE TABLE meta(key TEXT PRIMARY KEY,value TEXT)")
            db.execute("INSERT INTO meta VALUES('schema_version','4')")
            db.execute("""CREATE TABLE files(path TEXT PRIMARY KEY,mtime INTEGER NOT NULL,size INTEGER NOT NULL,
                duration_ms INTEGER,decode_hash TEXT,chromaprint_fp BLOB,content_group_id INTEGER,
                analyzed_at INTEGER NOT NULL,status TEXT NOT NULL DEFAULT 'ok')""")
            for path, group in groups:
                info = Path(path).stat()
                db.execute("INSERT INTO files VALUES(?,?,?,2000,?,NULL,?,1,'ok')",
                           (path, int(info.st_mtime), info.st_size, f"{group:064x}", group))
        (case.data / "features.sqlite").chmod(0o600)
        files = {f"{root}/{name}": file for root, name, file in rows(case.folder / "core.sqlite", """SELECT r.absolute_path,
            p.relative_path,i.public_id FROM ops_file_placement p JOIN ops_file_root r USING(root)
            JOIN identity i ON i.rid=p.file_rid WHERE p.present=1""")}
        case.record(pins=[dict(file=files[path], on=on) for path, on in pins])

    def test_edits_before_a_scan(self):
        self.edits_of_unread_files(scanned=False)

    def test_edits_after_a_scan_of_one_folder(self):
        self.edits_of_unread_files(scanned=True)

    def test_file_that_the_first_scan_missed(self):
        with installation() as case:
            song, away = Path(case.songs[0]), case.root.parent / "away"
            os.utime(song, ns=(1600000000123456789,) * 2)
            case.upgrade()
            with case.client() as request:
                ok(request("rate", path=str(song), rating=80))
                song.rename(away)
                scan(request, case.music)
            away.rename(song)
            report = case.go_back("--preview")
            self.assertEqual((report["carried"]["ratings"], report["stays"]), (1, {}))
            song.write_bytes(Path(case.songs[4]).read_bytes() + b"\0\0")
            report = case.go_back()
            self.assertEqual(report["stays"], {"replaced_files": {"count": 1, "names": ["Fixture Artist - Título 0"]}})
            self.assertEqual(differing(case, "library", "user_track_ratings", "track_path"), set())

    def edits_of_unread_files(self, scanned):
        """An upgraded library is used before a scan has read all of its files."""
        with installation(songs=10) as case:
            part = case.music / "Parte"
            part.mkdir()
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO scan_roots(path,name,scan_enabled,library_enabled,created_at) VALUES(?,'Parte',1,1,?)",
                           (str(part), OLD))
                for n in range(5, 10):
                    held, case.songs[n] = case.songs[n], str(part / Path(case.songs[n]).name)
                    Path(held).rename(case.songs[n])
                    db.execute("UPDATE tracks SET path=?,parent_dir=? WHERE path=?", (case.songs[n], str(part), held))
                for path in case.songs:
                    os.utime(path, ns=(1600000000123456789,) * 2)
                db.execute("INSERT INTO content_group_pins VALUES(3,?,?)", (case.songs[3], OLD))
                db.execute("INSERT INTO content_group_pins VALUES(4,?,?)", (case.songs[7], OLD))
                db.execute("INSERT INTO user_album_ratings VALUES('Fixture Artist','Elsewhere',20,?)", (OLD,))
            songs = case.songs
            case.upgrade()
            edited = [songs[0], songs[5]]
            with case.client() as request:
                request = steady(request)
                if scanned:
                    # The scan decides whether the edit of a changed file stands.
                    ok(request("rate", path=songs[6], rating=60))
                    Path(songs[6]).write_bytes(Path(songs[2]).read_bytes() + b"\0\0")
                    ok(request("library-scan-start", root=str(part)))
                    delivery.wait_for(lambda: request("library-scan-status")["idle"])
                for path in edited:
                    ok(request("rate", path=path, rating=80))
                ok(request("track-flags-set", flag="never_radio", on=True, paths=edited))
                ok(request("playlist-create", name="Nova", paths=edited))
                ok(request("queue-clear"))
                ok(request("enqueue", paths=edited))
                releases = [name for (name,) in rows(case.folder / "core.sqlite",
                            "SELECT public_id FROM identity WHERE public_id LIKE 'release!_%' ESCAPE '!'")]
                # Only a scan tells releases apart, so before it there is no album to rate.
                self.assertEqual(bool(releases), scanned)
                for release in releases[:1]:
                    ok(request("rate-album", release=release, rating=60))
                albums = {"album_ratings": 1} if scanned else {}
                shown = {row["path"]: stars(row.get("effective_rating")) for row in ok(request("library-tracks"))["tracks"]}
            read = {Path(name).name for name, in rows(case.folder / "core.sqlite", """SELECT p.relative_path FROM ops_file_placement p
                JOIN ops_file_capture c USING(file_rid) WHERE p.present=1 AND c.observed_at<>0""")}
            self.assertEqual(read, {Path(path).name for path in songs[5:]} if scanned else set())
            case.record(listens=[dict(path=songs[n], title=f"Título {n}", artist="Fixture Artist", duration_ms=120000,
                                      at=STAMP + 100 + n) for n in (0, 5)])
            self.prefer_copies(case, ((songs[3], 3), (songs[4], 3), (songs[7], 4), (songs[8], 4)),
                               ((songs[3], False), (songs[4], True), (songs[7], False), (songs[8], True)))
            report = case.go_back("--preview")
            self.assertEqual({key: count for key, count in report["carried"].items() if key != "settings"},
                             {"current_queue": 1, "listens": 2, "playlists": 1, "preferred_copies": 2, "radio_choices": 2,
                              "ratings": 3 if scanned else 2})
            self.assertEqual({kind: row["count"] for kind, row in report["stays"].items()}, albums)

            for n in (1, 5, 8): # Nobody edited the first one.
                Path(songs[n]).write_bytes(Path(songs[2]).read_bytes() + b"\0\0" * (n + 1))
            report = case.go_back()
            self.assertCountEqual(report["stays"].pop("replaced_files")["names"], [f"Fixture Artist - Título {n}" for n in (5, 8)])
            self.assertEqual({kind: row["count"] for kind, row in report["stays"].items()},
                             {**albums, "preferred_copies": 1})
            library, found = case.live("library"), older_ratings(case)
            self.assertEqual([found[path] for path in (songs[0], songs[5])], [80, None])
            if scanned:
                self.assertEqual(found[songs[6]], shown[songs[6]])
            self.assertEqual(rows(library, "SELECT track_path FROM user_track_flags WHERE never_radio=1 AND track_path IN (?,?)", *edited),
                             [(songs[0],)])
            self.assertEqual(rows(library, "SELECT content_group_id,pinned_path FROM content_group_pins ORDER BY 1"),
                             [(3, songs[4]), (4, songs[7])])
            self.assertEqual(rows(library, "SELECT album_title,rating_0_100 FROM user_album_ratings"), [("Elsewhere", 20)])
            view = older_view(case)
            self.assertEqual([[title for title, _ in items] for name, _, items in view["playlists"] if name == "Nova"],
                             [["Título 0", "Título 5"]])
            self.assertEqual(rows(case.live("playlists"), """SELECT track_path FROM playlist_items i JOIN playlists p ON p.id=i.playlist_id
                WHERE p.name='Nova' ORDER BY ordinal"""), [(path,) for path in edited])
            self.assertEqual(view["queue"][0], ["Título 0", "Título 5"])
            self.assertEqual(rows(case.live("history"), "SELECT path FROM listens WHERE listened_at>=? ORDER BY listened_at", STAMP + 100),
                             [(path,) for path in edited])

    def test_preferred_copies(self):
        self.preferred_copies(replace=False)

    def test_preferred_copy_that_was_replaced(self):
        self.preferred_copies(replace=True)

    def preferred_copies(self, replace):
        with installation() as case:
            a, b, c, d, e, *_ = case.songs
            with prep.connect(case.live("library")) as db, db:
                db.executemany("INSERT INTO content_group_pins VALUES(?,?,?)", [(3, a, OLD), (4, c, OLD)])
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            self.prefer_copies(case, ((a, 3), (b, 3), (c, 4), (d, 9), (e, 5), (case.songs[5], 5)),
                               ((a, False), (b, True), (c, False), (d, True), (e, True)))
            if replace:
                Path(b).write_bytes(Path(d).read_bytes() + b"\0\0")
            report = case.go_back()
            self.assertEqual(rows(case.live("library"), "SELECT content_group_id,pinned_path FROM content_group_pins ORDER BY 1"),
                             [(3, a if replace else b), (4, c)])
            if replace:
                self.assertEqual(report["stays"]["replaced_files"], {"count": 1, "names": ["Fixture Artist - Título 1"]})
                self.assertCountEqual(report["stays"]["preferred_copies"]["names"], [a, c, d, e])
                return
            self.assertEqual(report["carried"]["preferred_copies"], 1)
            self.assertCountEqual(report["stays"]["preferred_copies"]["names"], [c, d, e])

    def test_removed_saved_queue(self):
        with installation() as case:
            case.upgrade()
            with case.client() as request:
                saved = ok(request("queue-snapshots-list"))["saved"]
                self.assertEqual(ok(request("queue-snapshots-remove", keys=[saved[0]["key"]]))["removed"], 1)
            case.go_back()
            self.assertEqual(older_view(case)["saved"]["saved"], [])

    def test_history(self):
        with installation() as case:
            a, b, *_ = case.songs
            with prep.connect(case.live("history")) as db, db:
                db.execute("INSERT INTO imported_listens(source,listened_at,title,artist) VALUES('lastfm',1500000000,'Older','X')")
            case.upgrade()
            with case.client() as request:
                scan(request, case.music)
            row = dict(path=a, title="Título 0", artist="Fixture Artist", album="Fixture Album", duration_ms=120000)
            case.record(listens=[dict(row, at=STAMP + 100), dict(row, path=SERVICE, title="Web ☂", at=STAMP + 200),
                                 dict(row, path=a, at=STAMP + 300)],
                        plays=[dict(row, at=STAMP + 100, completion=1.0), dict(row, at=STAMP + 101)],
                        removals=[dict(row, at=STAMP + 102)], picks=[dict(row, at=STAMP + 103)],
                        imported=[dict(row, path=b, title="Imported", at=1400000000, row="9007199254740993")],
                        counts=[dict(artist="X", title="Y", path=a, count=17, at=STAMP)])
            with case.client() as request:
                expected = newer_view(request)
            carried = case.go_back()["carried"]
            self.assertEqual({key: carried.get(key) for key in ("listens", "imported_listens", "play_records", "play_counts")},
                             {"listens": 3, "imported_listens": 1, "play_records": 4, "play_counts": 1})
            # The history page of the adopted library leaves fresh service imports out.
            self.assertEqual(older_view(case)["history"], sorted([(1400000000, "Imported"), *expected["history"]]))
            live = case.live("history")
            self.assertEqual(rows(live, "SELECT path FROM listens WHERE listened_at>? ORDER BY listened_at", STAMP + 60),
                             [(a,), (SERVICE,), (a,)])
            self.assertEqual(rows(live, "SELECT completion,outcome,session_id FROM play_events WHERE id>5"),
                             [(1.0, "finished", "return-session"), (None, "finished", "return-session")])
            self.assertEqual(rows(live, "SELECT count(*) FROM radio_picks") + rows(live, "SELECT count(*) FROM queue_removals"),
                             [(1,), (1,)])
            self.assertEqual(rows(live, "SELECT source,count FROM playcount_baselines"), [("lastfm", 17)])
            for table in ("listens", "play_events", "rating_events", "imported_listens"):
                keys = {key for (key,) in rows(case.original("history"), f"SELECT id FROM {table}")}
                self.assertEqual(differing(case, "history", table, "id") & keys, set(), table)

    def test_new_songs_settings_and_genres(self):
        with installation() as case:
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO genre_aliases VALUES('old','kept',?),('gone','kept',?)", (OLD, OLD))
                db.execute("INSERT INTO radio_ignored_genres VALUES('skit',?)", (OLD,))
            case.upgrade()
            referred, quiet = case.song(50), case.song(51)
            elsewhere = case.root.parent / "Outra"
            elsewhere.mkdir()
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=referred, rating=80))
                ok(request("track-flags-set", flag="never_radio", on=True, paths=[case.songs[1]]))
                ok(request("track-flags-set", flag="no_learn", on=True, paths=[case.songs[1], case.songs[2]]))
                ok(request("genre-curation-set", action="alias", genre="novo", target="kept"))
                ok(request("genre-curation-set", action="unalias", genre="gone"))
                ok(request("genre-curation-set", action="hide", genre="talk"))
                ok(request("genre-curation-set", action="unhide", genre="skit"))
                ok(request("library-roots-add", path=str(elsewhere), scan_enabled=False))
                ok(request("volume", percent=37))
            carried = case.go_back()["carried"]
            self.assertEqual({key: carried.get(key) for key in ("songs", "ratings", "radio_choices", "genre_rules", "music_folders")},
                             {"songs": 1, "ratings": 1, "radio_choices": 3, "genre_rules": 4, "music_folders": 1})
            library = case.live("library")
            self.assertEqual(rows(library, "SELECT path,metadata_scanned FROM tracks WHERE path IN (?,?)", referred, quiet),
                             [(referred, 0)])
            self.assertEqual(rows(library, "SELECT track_path,never_radio,no_learn FROM user_track_flags WHERE track_path IN (?,?)"
                                           " ORDER BY 1", *case.songs[1:3]), [(case.songs[1], 1, 1), (case.songs[2], 0, 1)])
            self.assertEqual(rows(library, "SELECT * FROM genre_aliases WHERE alias_folded='old'"), [("old", "kept", OLD)])
            self.assertEqual(rows(library, "SELECT alias_folded FROM genre_aliases WHERE canonical_folded='kept' ORDER BY 1"),
                             [("novo",), ("old",)])
            self.assertEqual(rows(library, "SELECT genre_folded FROM radio_ignored_genres"), [("talk",)])
            self.assertEqual(rows(library, "SELECT path,scan_enabled FROM scan_roots ORDER BY id"),
                             [(str(case.music), 1), (str(elsewhere), 0)])
            self.assertEqual(rows(case.live("state"), "SELECT value FROM settings WHERE key='volume'"), [("37",)])
            # The next older scan completes the row of the new song and finds the other one.
            with case.client(case.older) as request:
                ok(request("library-scan-start"))
                delivery.wait_for(lambda: request("library-scan-status")["idle"])
                found = {row["path"]: (row["title"], row.get("effective_rating"))
                         for row in ok(request("library-tracks", limit=500))["tracks"]}
                self.assertEqual((found[referred], found[quiet]), (("Título 50", 80), ("Título 51", None)))


class LegacyReturnExchange(unittest.TestCase):
    STEPS = ("staged", "recorded", "library-set-aside", "library-replaced", "playlists-set-aside", "playlists-replaced",
             "history-set-aside", "history-replaced", "state-set-aside", "state-replaced", "switched", "finished")

    def edited(self, case):
        case.upgrade()
        with case.client() as request:
            request = steady(request)
            scan(request, case.music)
            ok(request("rate", path=case.songs[0], rating=80))
            ok(request("playlist-create", name="Nova", paths=[case.songs[0]]))

    def opens(self, case):
        """An ordinary start and which side it opened."""
        with case.client(case.unset) as request:
            generation = ok(request("queue")).get("generation")
            self.assertIn("Nova", playlists(request))
        return "newer" if generation else "older"

    def choice(self, case):
        return re.search(r"keeps=(\d) interrupted=(\d)", case.caller("reportChoice").stdout).groups()

    def finished(self, case):
        self.assertEqual(self.choice(case), ("1", "0"))
        case.check_originals(self)
        data, state = case.archive()
        self.assertEqual(older_ratings(case)[case.songs[0]], 80)
        self.assertEqual({path.name for path in data.iterdir()},
                         {"originals", "generations", "legacy-return.json", "report.json"})
        self.assertEqual({path.name for path in state.iterdir()}, {"originals"})
        self.assertFalse((case.data / "generations").exists())
        for store in STORES:
            self.assertEqual(case.live(store).stat().st_mode & 0o777, case.original(store).stat().st_mode & 0o777)
            self.assertEqual(rows(case.live(store), "PRAGMA integrity_check"), [("ok",)])

    def test_archive_and_choice(self):
        with installation() as case:
            self.edited(case)
            pair = tree(case.data / "generations")
            self.assertEqual(self.choice(case), ("0", "0"))
            report = case.go_back()
            self.finished(case)
            data, _ = case.archive()
            self.assertEqual(Path(report["archive"]), data)
            kept = tree(data / "generations")
            self.assertEqual({name: kept.get(name) for name in pair if not name.endswith("-shm")},
                             {name: body for name, body in pair.items() if not name.endswith("-shm")})
            self.assertEqual(self.opens(case), "older")
            self.assertIn("already in use", case.refusal())
            self.assertIn(str(data), case.refusal("--preview"))
            # The archived pair is whole: put back in place of nothing, it still opens.
            self.assertEqual(self.choice(case), ("1", "0"))

    def test_upgrade_again_on_request(self):
        with installation() as case:
            self.edited(case)
            first = case.generation
            case.go_back()
            shutil.rmtree(case.fixture.workspace)
            case.fixture.workspace.mkdir(mode=0o700)
            case.upgrade("again")
            self.assertNotEqual(case.generation, first)
            self.assertEqual(self.choice(case), ("0", "0"))
            self.assertEqual(self.opens(case), "newer")
            with case.client() as request:
                ok(request("playlist-create", name="Second"))
            case.go_back()
            case.check_originals(self)
            self.assertEqual({name for (name,) in rows(case.live("playlists"), "SELECT name FROM playlists")},
                             {"Synthetic repeats", "Nova", "Second"})
            self.assertEqual(len(list(case.data.glob("go-back-*"))), 2)

    def test_library_restored_from_a_checkpoint(self):
        with installation(ordinary=False) as case:
            self.edited(case)
            case.restore()
            with case.client() as request:
                self.assertNotEqual(ok(request("queue"))["generation"], case.generation)
                edit(request, "playlist-rename", playlists(request)["Synthetic repeats"], name="Restored")
                expected = newer_view(request)
            case.go_back()
            self.finished(case)
            self.assertEqual({part: older_view(case)[part] for part in ("playlists", "history")},
                             {part: expected[part] for part in ("playlists", "history")})

    def test_failure_after_each_step(self):
        with installation() as case:
            self.edited(case)
            before = tree(case.root)
            for step in self.STEPS[:-2]:
                with self.subTest(failed=step):
                    case.caller("stopAt", step=step, action="fail")
                    after = tree(case.root)
                    self.assertEqual({name for name in before.keys() | after.keys() if before.get(name) != after.get(name)}, set())
            self.assertEqual(self.opens(case), "newer")

    def test_kill_after_each_step(self):
        with installation() as case:
            self.edited(case)
            # Every run starts from what the killed one before it left.
            for step in self.STEPS[:-2]:
                with self.subTest(killed=step):
                    case.caller("stopAt", expected=-signal.SIGKILL, step=step, action="kill")
                    self.assertEqual(self.choice(case), ("0", str(int(step != "staged"))))
                    self.assertEqual(self.opens(case), "newer")
            self.assertIn("without --preview", case.refusal("--preview"))
            case.go_back()
            self.finished(case)
            self.assertEqual(self.opens(case), "older")

    def test_kill_after_the_switch(self):
        for step in self.STEPS[-2:]:
            with self.subTest(killed=step), installation() as case:
                self.edited(case)
                case.caller("stopAt", expected=-signal.SIGKILL, step=step, action="kill")
                self.assertEqual(self.choice(case), ("1", "0"))
                self.assertEqual(self.opens(case), "older")
                if step == "switched":
                    self.assertEqual(case.go_back()["carried"]["playlists"], 1)
                self.finished(case)
                self.assertEqual(self.opens(case), "older")

    def test_upgrade_after_an_unfinished_switch(self):
        with installation() as case:
            self.edited(case)
            case.caller("stopAt", expected=-signal.SIGKILL, step="switched", action="kill")
            first, = case.data.glob("go-back-*")
            with case.client(case.older) as request:
                ok(request("rate", path=case.songs[1], rating=60))
            shutil.rmtree(case.fixture.workspace)
            case.fixture.workspace.mkdir(mode=0o700)
            case.upgrade("again")
            self.assertEqual(self.choice(case), ("0", "0"))
            note = json.loads((case.data / "legacy-return.json").read_text())
            self.assertTrue(note["complete"])
            # An upgrade that knew nothing of the record leaves it as it was.
            (case.data / "legacy-return.json").write_text(json.dumps({**note, "complete": False}))
            with case.client() as request:
                scan(request, case.music)
                ok(request("rate", path=case.songs[2], rating=40))
            away = case.root.parent / "away"
            first.rename(away)
            before = tree(case.root)
            for options in ((), ("--preview",)):
                self.assertIn(str(first), case.refusal(*options))
            self.assertEqual(self.choice(case), ("0", "0"))
            self.assertEqual(tree(case.root), before)
            away.rename(first)
            before = tree(case.root)
            self.assertEqual(case.go_back("--preview")["carried"]["ratings"], 1)
            self.assertEqual(tree(case.root), before)
            case.go_back()
            self.finished(case)
            found = older_ratings(case)
            self.assertEqual([found[path] for path in case.songs[:3]], [80, 60, 40])
            self.assertTrue((first / "generations").is_dir())
            self.assertFalse((first / "updated").exists())
            self.assertEqual(self.opens(case), "older")

    def older_edits(self, case):
        """What a listener does on the older side before the record is complete."""
        with case.client(case.unset) as request:
            ok(request("rate", path=case.songs[1], rating=60))
            ok(request("playlist-create", name="After the return"))
            ok(request("volume", percent=64))

    def refuses_everything(self, case, *names, choice=("1", "0")):
        """Neither side of a doubtful exchange is touched, and the answer names what is missing."""
        before = tree(case.root)
        prepare = case.fixture.run_cli(prep.CTL, "--json", "legacy-bridge", "prepare", case.fixture.workspace, "doubt",
                                       "0" * 64, env=case.unset, expected=2)
        for problem in (case.refusal(), case.refusal("--preview"), json.loads(prepare.stdout)["issues"][0]["error"]):
            for name in names:
                self.assertIn(str(name), problem)
        self.assertEqual(self.choice(case), choice)
        self.assertEqual(tree(case.root), before)

    def test_archive_out_of_reach(self):
        with installation() as case:
            self.edited(case)
            case.caller("stopAt", expected=-signal.SIGKILL, step="switched", action="kill")
            self.older_edits(case)
            data, = case.data.glob("go-back-*")
            state, = case.state.glob("go-back-*")
            away = case.root.parent / "away"
            for folder in (data, data / "generations", state):
                with self.subTest(moved=folder.name):
                    folder.rename(away)
                    self.refuses_everything(case, data / "generations", state)
                    self.assertEqual(self.opens(case), "older")
                    away.rename(folder)
            # The newer library put back by hand looks like an exchange that never switched.
            (data / "generations").rename(case.data / "generations")
            before = tree(case.root)
            self.assertIn("changed after", case.refusal())
            self.assertEqual(tree(case.root), before)
            (case.data / "generations").rename(data / "generations")
            case.go_back()
            self.finished(case)
            self.assertEqual(older_ratings(case)[case.songs[1]], 60)
            with case.client(case.unset) as request:
                self.assertLessEqual({"Nova", "After the return"}, playlists(request).keys())
            self.assertEqual(rows(case.live("state"), "SELECT value FROM settings WHERE key='volume'"), [("64",)])

    def test_archive_out_of_reach_before_the_switch(self):
        with installation() as case:
            self.edited(case)
            case.caller("stopAt", expected=-signal.SIGKILL, step="playlists-replaced", action="kill")
            data, = case.data.glob("go-back-*")
            away = case.root.parent / "away"
            data.rename(away)
            before = tree(case.root)
            self.assertIn(str(data), case.refusal())
            self.assertEqual(tree(case.root), before)
            self.assertEqual(self.opens(case), "newer")
            away.rename(data)
            case.go_back()
            self.finished(case)

    def test_adoption_that_never_settled(self):
        with installation() as case:
            self.edited(case)
            (case.data / "generations/.legacy-settled.json").unlink()
            (case.folder / "bridge-runtime/state/.legacy-scrobble-settings.cache").unlink()
            before = tree(case.root)
            for options in ((), ("--preview",)):
                self.assertIn("Start Muzaiten once", case.refusal(*options))
            self.assertEqual(tree(case.root), before)
            self.assertEqual(self.opens(case), "newer")
            case.go_back()
            self.finished(case)

    def test_record_that_cannot_be_completed(self):
        with installation() as case:
            self.edited(case)
            gate = case.root / "gate"
            env = dict(case.unset, MUZAITEN_RETURN_STEP="switched", MUZAITEN_RETURN_ACTION="wait", MUZAITEN_RETURN_GATE=str(gate))
            run = subprocess.Popen([str(CALLER), "stopAt"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
            try:
                delivery.wait_for(lambda: gate.with_suffix(".reached").exists())
                data, = case.data.glob("go-back-*")
                state, = case.state.glob("go-back-*")
                (data / "legacy-return.json").mkdir()
                gate.touch()
                output, _ = run.communicate(timeout=60)
            finally:
                if run.poll() is None:
                    run.kill()
                    run.wait()
            self.assertEqual(run.returncode, 0, output)
            for part in ("The older library is in use", str(data / "originals"), str(state / "originals"), "go-back again"):
                self.assertIn(part, output)
            (data / "legacy-return.json").rmdir()
            self.assertEqual(self.opens(case), "older")
            shown = case.fixture.run_cli(prep.CTL, "legacy-bridge", "go-back", env=case.unset).stdout
            for folder in (data, state):
                self.assertIn(str(folder / "originals"), shown)
            self.finished(case)

    def test_second_run_waits_for_the_first(self):
        with installation() as case:
            self.edited(case)
            case.caller("stopAt", expected=-signal.SIGKILL, step="recorded", action="kill")
            gate = case.root / "gate"
            env = dict(case.unset, MUZAITEN_RETURN_STEP="resuming", MUZAITEN_RETURN_ACTION="wait", MUZAITEN_RETURN_GATE=str(gate))
            second = subprocess.Popen([str(CALLER), "stopAt"], env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
            try:
                delivery.wait_for(lambda: gate.with_suffix(".reached").exists())
                case.go_back()
                self.finished(case)
                before = tree(case.root)
                gate.touch()
                output, _ = second.communicate(timeout=60)
                self.assertEqual(second.returncode, 0, output)
            finally:
                if second.poll() is None:
                    second.kill()
                    second.wait()
            gate.unlink()
            after = tree(case.root)
            self.assertEqual({name for name in before.keys() | after.keys() if before.get(name) != after.get(name)
                              and not name.startswith("gate")}, set())
            self.finished(case)

    def test_another_state_directory(self):
        with installation() as case:
            self.edited(case)
            case.caller("stopAt", expected=-signal.SIGKILL, step="state-set-aside", action="kill")
            before = tree(case.root)
            other = case.root.parent / "other-state"
            (other / "muzaiten").mkdir(parents=True, mode=0o700)
            (other / "muzaiten/state.sqlite").write_bytes(case.before["state"])
            (other / "muzaiten/state.sqlite").chmod(0o600)
            reply = case.fixture.run_cli(prep.CTL, "--json", "legacy-bridge", "go-back",
                                         env=dict(case.unset, XDG_STATE_HOME=str(other)), expected=2)
            self.assertIn(str(case.state), json.loads(reply.stdout)["issues"][0]["error"])
            self.assertEqual(tree(case.root), before)
            # A main file that is nowhere to be found keeps the record too.
            original, = case.state.glob("go-back-*/originals/state.sqlite")
            original.rename(case.root.parent / "kept.sqlite")
            before = tree(case.root)
            self.assertIn("state.sqlite", case.refusal())
            self.assertEqual(tree(case.root), before)
            (case.root.parent / "kept.sqlite").rename(original)
            case.caller("stopAt", expected=-signal.SIGKILL, step="switched", action="kill")
            name, = (path.name for path in case.state.glob("go-back-*"))
            foreign = other / "muzaiten" / name / "updated/marker"
            foreign.parent.mkdir(parents=True, mode=0o700)
            foreign.write_text("kept")
            before = tree(case.root)
            for command in (("go-back",), ("prepare", case.fixture.workspace, "elsewhere", "0" * 64)):
                reply = case.fixture.run_cli(prep.CTL, "--json", "legacy-bridge", *command,
                                             env=dict(case.unset, XDG_STATE_HOME=str(other)), expected=2)
                self.assertIn(str(case.state), json.loads(reply.stdout)["issues"][0]["error"])
                self.assertEqual(foreign.read_text(), "kept")
                self.assertEqual(tree(case.root), before)
            case.go_back()
            self.finished(case)

    def test_long_titles(self):
        with installation(songs=50) as case:
            with prep.connect(case.live("library")) as db, db:
                db.execute("UPDATE tracks SET title=title||?", ("ç☂" * 22500,))
            self.edited(case)
            with case.client() as request:
                for path in case.songs:
                    ok(request("prefer", path=path, preference="like"))
            case.caller("stopAt", expected=-signal.SIGKILL, step="library-set-aside", action="kill")
            self.assertLess((case.data / "legacy-return.json").stat().st_size, 2000)
            self.assertNotIn("Título", (case.data / "legacy-return.json").read_text())
            stays = case.go_back()["stays"]
            self.assertEqual(stays["loves"]["count"], 50)
            for name in stays["loves"]["names"]:
                self.assertTrue(name.startswith("Fixture Artist - Título"), name[:80])
                self.assertLess(len(name.encode()), 300)
            self.finished(case)

    def test_full_disk_changes_nothing(self):
        with installation() as case:
            self.edited(case)
            before = tree(case.root)
            case.caller("stopAt", step="prepared", action="full")
            self.assertEqual(tree(case.root), before)

    def test_refusals(self):
        with installation() as case:
            self.assertIn("already in use", case.refusal())
            self.edited(case)
            before = tree(case.root)
            library = case.live("library")
            body = library.read_bytes()
            library.rename(library.with_suffix(".moved"))
            self.assertIn("The older library is gone", case.refusal())
            library.with_suffix(".moved").rename(library)
            with case.client():
                self.assertEqual(case.go_back(expected=2)["ok"], False)
            with prep.connect(library) as db, db:
                db.execute("UPDATE tracks SET title='Edited since' WHERE id=1")
            for options in ((), ("--preview",)):
                refused = case.refusal(*options)
                self.assertIn("changed after the upgrade", refused)
                self.assertIn("The current library keeps working", refused)
            library.write_bytes(body)
            shown = {name for name in before if not name.endswith(("-wal", "-shm")) and "bridge-runtime" not in name}
            after = tree(case.root)
            self.assertEqual({name for name in shown if before[name] != after.get(name)}, set())


class LegacyReturnDelivery(unittest.TestCase):
    def test_each_listen_is_sent_once(self):
        first, second = delivery.IDS[:2]
        with installation() as case, delivery.loopback() as (port, events):
            delivery.source_routes(case.fixture, port)
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            delivery.add_listen(case.fixture, 31, [first, second])
            delivery.add_listen(case.fixture, 32, [first, second])
            with prep.connect(case.live("history")) as db, db:
                db.execute("UPDATE listen_deliveries SET sent=1 WHERE listen_id=31 AND destination_id=?", (first,))
            row = dict(path=case.songs[0], artist="Fixture", duration_ms=120000)
            sent = lambda: sorted((account, at - STAMP) for _, account, at in events)

            case.upgrade()
            case.record(listens=[dict(row, title="On the newer side", at=STAMP + 100)])
            with case.client() as request:
                ok(request("scrobbler-set-enabled", id=second, enabled=False))
                ok(request("scrobblers-set-offline", offline=False))
                delivery.wait_for(lambda: len(events) >= 2)
                self.assertEqual(sent(), [("0", 32), ("0", 100)])
                ok(request("scrobblers-set-offline", offline=True))
            case.go_back()
            owed = "SELECT l.listened_at-?,d.destination_id,d.sent FROM listen_deliveries d JOIN listens l ON l.id=d.listen_id" \
                   " WHERE d.destination_id IN (?,?) ORDER BY 1,2"
            self.assertEqual(rows(case.live("history"), owed, STAMP, first, second),
                             [(31, first, 1), (31, second, 0), (32, first, 1), (32, second, 0),
                              (100, first, 1), (100, second, 0)])

            case.record(case.older, listens=[dict(row, title="On the older side", at=STAMP + 200)])
            with case.client(case.older) as request:
                ok(request("scrobbler-set-enabled", id=second, enabled=True))
                ok(request("scrobblers-set-offline", offline=False))
                delivery.wait_for(lambda: len(events) >= 6)
                ok(request("scrobblers-set-offline", offline=True))
            once = [("0", 32), ("0", 100), ("0", 200), ("1", 31), ("1", 32), ("1", 100)]
            self.assertEqual(sent(), once)
            case.record(case.older, listens=[dict(row, title="Before the next upgrade", at=STAMP + 300)])

            shutil.rmtree(case.fixture.workspace)
            case.fixture.workspace.mkdir(mode=0o700)
            case.upgrade("again")
            with case.client() as request:
                ok(request("scrobblers-set-offline", offline=False))
                delivery.wait_for(lambda: len(events) >= 8)
                time.sleep(0.5)
            self.assertEqual(sent(), sorted([*once, ("0", 300), ("1", 300)]))

    def test_ledger_decides(self):
        first, second = delivery.IDS[:2]
        with installation() as case, delivery.loopback() as (port, events):
            delivery.source_routes(case.fixture, port)
            with prep.connect(case.live("library")) as db, db:
                db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            for listen in (31, 32, 33):
                delivery.add_listen(case.fixture, listen, [first, second])
            case.upgrade()
            with prep.connect(case.folder / "bridge-runtime/state/scrobble-delivery.sqlite") as db, db:
                # The service took this one and the player closed before it settled the row.
                acknowledged = json.dumps({"v": 2, "route": "fixture", "deliveryEpoch": 0, "legacyEpoch": 0,
                                           "accepted": ["legacy:31"], "skipped": [], "settledAccepted": 0, "settledSkipped": 0})
                db.execute("INSERT INTO scrobble_meta VALUES(?,?,?)", (case.generation, f"pending-ack/{first}", acknowledged))
            with case.client() as request:
                self.assertEqual(ok(request("scrobbler-clear-backlog", id=second))["cleared"], 3)
            report = case.go_back()
            self.assertEqual(report["carried"]["deliveries"], 4)
            with case.client(case.older) as request:
                ok(request("scrobblers-set-offline", offline=False))
                delivery.wait_for(lambda: len(events) >= 2)
                time.sleep(0.5)
            self.assertEqual(sorted((account, at - STAMP) for _, account, at in events), [("0", 32), ("0", 33)])


class Round:
    """Random edits through the public commands, with what each one should leave behind."""

    def __init__(self, case, rng):
        self.case, self.rng = case, rng
        self.ratings, self.flags, self.lists, self.serial = {}, {}, set(), 0
        self.collisions, self.imports, self.forgotten, self.read_ahead, self.replaced = 0, set(), {}, None, None

    PROFILE = {"name": "Mine", "sink": "alsasink", "device": "hw:7", "readAheadMb": 64, "openingCacheMb": 9}

    def title(self):
        self.serial += 1
        return f"{self.rng.choice(('Fila', 'Ночь', '夜', 'Ê ☂', 'a/b %'))} {self.serial}"

    def seed(self):
        case, rng = self.case, self.rng
        with prep.connect(case.live("state")) as db, db:
            # Both sides show the title of a song they know, so the fixture's rows carry it too.
            for row, title in enumerate(("Track 2", "Track 1", "Track 2")):
                db.execute("UPDATE settings SET value=replace(value,?,?) WHERE key LIKE 'queue.%'", (f"Queue item {row}", title))
        with prep.connect(case.live("library")) as db, db:
            db.execute("INSERT INTO app_settings VALUES('playback.profile',?,?)", (json.dumps(self.PROFILE), OLD))
            for path in case.songs:
                if rng.random() < .5:
                    db.execute("INSERT INTO user_track_ratings VALUES(?,?,?)", (path, rng.choice((0, 10, 33, 45, 50, 75, 100)), OLD))
                if rng.random() < .4:
                    db.execute("UPDATE tracks SET rating_0_100=?,rating_source=? WHERE path=?",
                               (rng.choice((20, 70, 90)), rng.choice(("unknown", "musicbee-compatible", "none")), path))
                if rng.random() < .2:
                    db.execute("INSERT OR REPLACE INTO user_track_flags VALUES(?,?,?,?)", (path, rng.randint(0, 1), 1, OLD))
                if rng.random() < .2:
                    db.execute("INSERT INTO pending_track_rating_writes VALUES(?,50,'pending','busy',?)", (path, OLD))
        with prep.connect(case.live("playlists")) as db, db:
            for key in range(20, 26):
                db.execute("INSERT INTO playlists VALUES(?,?,?,?,?)", (key, self.title(), rng.choice((None, "Nota")), key, key + 1))
                for place in range(rng.randint(0, 9)):
                    n = rng.randrange(len(case.songs))
                    path, title = rng.choice(((case.songs[n], f"Título {n}"),) * 6 + ((SERVICE, "Web"),
                                             ("/synthetic-media/gone ☂.flac", "Gone"), (track(4), "Track 4")))
                    db.execute("""INSERT INTO playlist_items(playlist_id,ordinal,track_path,title_snapshot,duration_ms,added_at,
                        modified_at,status,comment,external_id) VALUES(?,?,?,?,?,?,?,'matched',?,?)""",
                        (key, place, path, title, rng.choice((0, 2000, -1)), place, place, rng.choice((None, "Obs.")),
                         rng.choice((None, "18446744073709551615"))))
        with prep.connect(case.live("history")) as db, db:
            for n in range(12):
                db.execute("INSERT INTO listens(listened_at,title,artist,path,duration_ms,track_json) VALUES(?,?,'Å',?,1000,'{}')",
                           (STAMP + 1000 + n, f"Ouvida {n}", rng.choice(case.songs)))
                if rng.random() < .5:
                    db.execute("INSERT INTO listen_deliveries VALUES(last_insert_rowid(),?,?)",
                               (prep.legacy_fixture.CUSTOM_DESTINATION, rng.randint(0, 1)))

    def rate(self, request):
        path, value = self.rng.choice(self.case.songs), self.rng.choice((None, 0, 5, 10, 35, 50, 64, 85, 100))
        ok(request("rate", path=path, **({"clear": True} if value is None else {"rating": value})))
        self.ratings[path] = stars(value)

    def flag(self, request):
        path, flag, on = self.rng.choice(self.case.songs), self.rng.choice(("never_radio", "no_learn")), self.rng.random() < .6
        ok(request("track-flags-set", flag=flag, on=on, paths=[path]))
        self.flags[path, flag] = int(on)

    def playlist(self, request):
        rng, songs = self.rng, self.case.songs
        held = playlists(request)
        verb = rng.choice(("create", "rename", "delete", "add", "add", "remove", "remove", "reorder", "reorder", "comment", "unmatch"))
        if verb == "create" or not held:
            ok(request("playlist-create", name=self.title(), comment=rng.choice(("", "Nota")),
                       items=[{"path": path} for path in rng.choices(songs, k=rng.randint(1, 5))]))
            return
        row = held[rng.choice(sorted(held))]
        self.lists.add(row["name"])
        items = [place["occurrence_id"] for place in places(request, row)]
        if verb == "rename":
            edit(request, "playlist-rename", row, name=self.title())
        elif verb == "delete":
            edit(request, "playlist-delete", row)
        elif verb == "add":
            edit(request, "playlist-add-items", row, paths=rng.choices(songs, k=rng.randint(1, 3)))
        elif items and verb == "remove":
            edit(request, "playlist-remove-items", row, occurrence_ids=rng.sample(items, rng.randint(1, len(items))))
        elif items and verb == "reorder":
            edit(request, "playlist-reorder-items", row, occurrence_ids=rng.sample(items, len(items)))
        elif items and verb == "unmatch":
            edit(request, "playlist-edit-match", row, occurrence_id=rng.choice(items), clear=True)
        elif items:
            edit(request, "playlist-edit-comment", row, occurrence_id=rng.choice(items), comment=rng.choice(("", "Outra")))

    def queue(self, request):
        rng = self.rng
        count = len(ok(request("queue"))["tracks"])
        verb = rng.choice(("clear", "enqueue", "enqueue", "temporary", "temporary", "remove", "save", "drop"))
        if verb == "clear":
            ok(request("queue-clear"))
        elif verb == "remove" and count:
            ok(request("queue-remove", rows=rng.sample(range(count), rng.randint(1, min(count, 3)))))
        elif verb == "save" and count:
            ok(request("queue-snapshot-save-as", name=self.title()))
        elif verb == "temporary":
            ok(request("queue-append", paths=rng.choices(self.case.songs, k=rng.randint(1, 3)), ephemeral=True))
        elif verb == "drop":
            saved = ok(request("queue-snapshots-list"))["snapshots"]
            if saved:
                ok(request("queue-snapshots-remove", keys=[rng.choice(saved)["key"]]))
        else:
            ok(request("enqueue", paths=rng.choices(self.case.songs, k=rng.randint(1, 4))))

    def listens(self):
        self.serial += 10
        plan = [dict(path=self.case.songs[n % 12], title=f"Título {n % 12}", artist="Fixture Artist", duration_ms=120000,
                     at=STAMP + 5000 + self.serial + n) for n in range(self.rng.randint(0, 6))]
        if plan and self.rng.random() < .6:
            # Another recording of the same name, in the same second.
            twin = dict(plan[-1], path=self.case.songs[(self.serial + 7) % 12])
            if twin["path"] != plan[-1]["path"]:
                plan.append(twin)
                self.collisions += 1
        imported = []
        for n in self.rng.sample(range(12), 4):
            self.serial += 1
            at = self.rng.choice((1400000000, int(time.time()) + 86400)) + self.serial
            imported.append(dict(path=self.case.songs[n], title=f"Título {n}", artist="Fixture Artist", at=at, row=str(self.serial)))
            self.imports.add((at, self.case.songs[n]))
        self.case.record(listens=plan, plays=plan[:2], removals=plan[2:4], imported=imported)

    def forget(self, request):
        path, with_imports = self.rng.choice(self.case.songs), self.rng.random() < .7
        ok(request("history-forget-behavior", path=path, include_imported=with_imports))
        if with_imports:
            self.forgotten[path] = int(time.time())

    def setting(self, request):
        self.read_ahead = self.rng.choice((8, 16, 128))
        ok(request("audio-profile-set", read_ahead_mb=self.read_ahead))

    def replace(self):
        """Puts another file in the place of an edited song."""
        edited = sorted({*self.ratings, *(path for path, _ in self.flags)})
        if edited and self.rng.random() < .7:
            self.replaced = self.rng.choice(edited)
            Path(self.replaced).write_bytes(prep.legacy_fixture.wav(b"Another file", b"", (0, 9, 0, -9)))
            self.ratings.pop(self.replaced, None)
            for key in [key for key in self.flags if key[0] == self.replaced]:
                del self.flags[key]


class LegacyReturnRoundTrip(unittest.TestCase):
    maxDiff = None

    def round(self, seed):
        rng = random.Random(seed)
        with installation(songs=12, ordinary=rng.random() < .7) as case:
            work = Round(case, rng)
            work.seed()
            if rng.random() < .5:
                with case.client(case.older):
                    pass
            ratings = older_ratings(case)
            flags = {(path, flag): value for path, *values in
                     rows(case.live("library"), "SELECT track_path,never_radio,no_learn FROM user_track_flags")
                     for flag, value in zip(("never_radio", "no_learn"), values)}
            case.upgrade(f"round-{seed}")
            for session in range(2):
                with case.client() as request:
                    if session == 0:
                        scan(request, case.music)
                    for _ in range(25):
                        rng.choice((work.rate, work.rate, work.flag, work.playlist, work.playlist, work.queue, work.queue, work.forget,
                                    work.setting))(steady(request))
                work.listens()
            with case.client() as request:
                expected = newer_view(request)
                # A link or a missing file from the older library is pending without anyone's doing.
                pending = {(name, n) for name, row in playlists(request).items() for n, place in enumerate(places(request, row))
                           if place["status"] == "pending" and place["track"]["title"].startswith("Título ")}
                queued = [row["occurrence_id"] for row in ok(request("queue"))["tracks"]]
            marks = rows(case.folder / "bridge-runtime/state/state.sqlite", "SELECT value FROM settings WHERE key='queue.ephemeral'")
            marks = json.loads(marks[0][0])["ids"] if marks else []
            work.replace()
            preview = case.go_back("--preview")
            report = case.go_back()
            self.assertEqual((preview["carried"], preview["stays"]), (report["carried"], report["stays"]))
            case.check_originals(self)

            found = older_view(case)
            fresh = set(rows(case.live("history"), "SELECT listened_at,matched_track_path FROM imported_listens WHERE provider_row IS NOT NULL"))
            self.assertEqual(fresh, {(at, path) for at, path in work.imports if at > work.forgotten.get(path, 0)})
            times = {at for at, _ in work.imports}
            for view in (found, expected):
                view["history"] = [row for row in view["history"] if row[0] not in times]
            self.assertEqual(report["stays"].get("listens", {}).get("count", 0), work.collisions)
            expected["history"] = sorted(set(expected["history"]))
            for part in ("playlists", "queue", "history"):
                self.assertEqual(found[part], expected[part], part)
            self.assertEqual({(name, place) for name, place, path in rows(case.live("playlists"), """SELECT p.name,i.ordinal,
                i.track_path FROM playlist_items i JOIN playlists p ON p.id=i.playlist_id WHERE i.title_snapshot LIKE 'Título %'""")
                if path is None}, pending)
            document = json.loads(rows(case.live("state"), "SELECT value FROM settings WHERE key='queue.state'")[0][0])
            self.assertEqual([n for n, row in enumerate(document["tracks"]) if row.get("occurrenceId") in document.get("ephemeral", [])],
                             [n for n, occurrence in enumerate(queued) if occurrence in marks])
            profile = json.loads(rows(case.live("library"), "SELECT value FROM app_settings WHERE key='playback.profile'")[0][0])
            self.assertEqual({key: profile[key] for key in work.PROFILE}, {**work.PROFILE, "readAheadMb": work.read_ahead or 64})
            self.assertEqual("replaced_files" in report["stays"], work.replaced is not None)
            for group, entries in expected["saved"].items():
                self.assertCountEqual(found["saved"][group], entries, group)
            self.assertEqual(older_ratings(case), {**ratings, **work.ratings})
            held = {(path, flag): value for path, *values in
                    rows(case.live("library"), "SELECT track_path,never_radio,no_learn FROM user_track_flags")
                    for flag, value in zip(("never_radio", "no_learn"), values)}
            self.assertEqual({key for key, value in held.items() if value},
                             {key for key, value in {**flags, **work.flags}.items() if value})

            # Every place still names its own file.
            state = {key: json.loads(value) for key, value in rows(case.live("state"), "SELECT key,value FROM settings"
                     " WHERE key IN ('queue.state','queue.snapshots')")}
            queued = [state["queue.state"], *(entry for group in state["queue.snapshots"].values() if isinstance(group, list)
                                              for entry in group)]
            placed = rows(case.live("playlists"), "SELECT title_snapshot,track_path FROM playlist_items WHERE track_path IS NOT NULL")
            placed += [(row["title"], row["path"]) for entry in queued for row in entry["tracks"]]
            self.assertEqual([(title, path) for title, path in placed if title.startswith("Título ")
                              and path != case.songs[int(title.split()[1])]], [])

            # What nobody touched keeps every cell.
            for table in ("user_track_ratings", "pending_track_rating_writes"):
                self.assertLessEqual(differing(case, "library", table, "track_path"), set(work.ratings), table)
            self.assertLessEqual(differing(case, "library", "tracks", "path"), set(work.ratings))
            names = dict(rows(case.original("playlists"), "SELECT id,name FROM playlists"))
            touched = {key for key, name in names.items() if name in work.lists}
            self.assertLessEqual(differing(case, "playlists", "playlists", "id") & names.keys(), touched)
            owners = dict(rows(case.original("playlists"), "SELECT id,playlist_id FROM playlist_items"))
            changed = differing(case, "playlists", "playlist_items", "id")
            self.assertLessEqual({owners[key] for key in changed & owners.keys()}, touched)
            for table in ("listens", "play_events", "rating_events"):
                keys = {key for (key,) in rows(case.original("history"), f"SELECT id FROM {table}")}
                self.assertEqual(differing(case, "history", table, "id") & keys, set(), table)
            deliveries = "SELECT * FROM listen_deliveries WHERE listen_id IN (SELECT id FROM listens WHERE listened_at<?) ORDER BY 1,2"
            self.assertEqual(*(rows(path, deliveries, STAMP + 5000) for path in (case.original("history"), case.live("history"))))

            with case.client(case.older) as request:
                shown = {row["path"]: stars(row.get("effective_rating")) for row in ok(request("library-tracks", limit=500))["tracks"]}
                self.assertEqual({path: shown[path] for path in case.songs},
                                 {path: {**ratings, **work.ratings}.get(path) for path in case.songs})
                self.assertEqual(sorted((name, row["track_count"]) for name, row in playlists(request).items()),
                                 sorted((name, len(items)) for name, _, items in expected["playlists"]))

    def test_random_edits(self):
        given = os.environ.get("MUZAITEN_RETURN_SEED")
        seed, rounds = (int(given), 1) if given else (random.SystemRandom().randrange(1 << 32), 100)
        until = time.monotonic() + 45
        for number in range(rounds):
            if number >= 2 and time.monotonic() > until:
                break
            print(f"MUZAITEN_RETURN_SEED={seed + number}", file=sys.stderr, flush=True)
            with self.subTest(seed=seed + number):
                self.round(seed + number)


if __name__ == "__main__":
    unittest.main()
