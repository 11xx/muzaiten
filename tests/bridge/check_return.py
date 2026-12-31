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
            for path in sorted(root.rglob("*")) if not {"cache", "xdg-cache"} & set(path.relative_to(root).parts)}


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
        for category in ("data", "state", "config", "cache"):
            parent = self.root / f"xdg-{category}"
            parent.mkdir(mode=0o700)
            env[f"XDG_{category.upper()}_HOME"] = str(parent)
            if (self.root / category).exists():
                (self.root / category).rename(parent / "muzaiten")
            else:
                (parent / "muzaiten").mkdir(mode=0o700)
        fixture.env = env
        fixture.data, fixture.state = (self.root / f"xdg-{category}/muzaiten" for category in ("data", "state"))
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
        self.assertEqual({path.name for path in data.iterdir()}, {"originals", "generations", "legacy-return.json"})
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
            folder = case.root.parent / "recovery"
            folder.mkdir(mode=0o700)
            run = lambda *command: json.loads(case.fixture.run_cli(prep.CTL, "checkpoint", *command, env=case.newer).stdout)
            made = run("advance", folder)
            tip = made["segments"][-1]
            point = [folder, *(made[key] for key in ("installation", "core_origin", "history_origin")),
                     tip["generation"], tip["sha256"], case.root]
            run("activate", *point, case.generation, "restored", "--own-library", "--bridge-successor", case.generation)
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
                    self.assertEqual({name for name in before.keys() | after.keys() if before.get(name) != after.get(name)
                                      and not name.endswith(".legacy-settled.json")}, set())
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
        verb = rng.choice(("create", "rename", "delete", "add", "add", "remove", "remove", "reorder", "reorder", "comment"))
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
        elif items:
            edit(request, "playlist-edit-comment", row, occurrence_id=rng.choice(items), comment=rng.choice(("", "Outra")))

    def queue(self, request):
        rng = self.rng
        count = len(ok(request("queue"))["tracks"])
        verb = rng.choice(("clear", "enqueue", "enqueue", "enqueue", "remove", "save", "drop"))
        if verb == "clear":
            ok(request("queue-clear"))
        elif verb == "remove" and count:
            ok(request("queue-remove", rows=rng.sample(range(count), rng.randint(1, min(count, 3)))))
        elif verb == "save" and count:
            ok(request("queue-snapshot-save-as", name=self.title()))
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
        self.case.record(listens=plan, plays=plan[:2], removals=plan[2:4])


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
                        rng.choice((work.rate, work.rate, work.flag, work.playlist, work.playlist, work.queue))(steady(request))
                work.listens()
            with case.client() as request:
                expected = newer_view(request)
            preview = case.go_back("--preview")
            report = case.go_back()
            self.assertEqual((preview["carried"], preview["stays"]), (report["carried"], report["stays"]))
            case.check_originals(self)

            found = older_view(case)
            for part in ("playlists", "queue", "history"):
                self.assertEqual(found[part], expected[part], part)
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
            placed = rows(case.live("playlists"), "SELECT title_snapshot,track_path FROM playlist_items")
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
