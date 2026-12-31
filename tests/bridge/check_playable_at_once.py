"""Use an upgraded library through the ordinary runtime before any scan has read a file."""

from contextlib import closing, contextmanager
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from check_umber_ipc import UnixJsonClient, isolated_env, wait_for_runtime_ready, wrap_dbus, write_minimal_png

CTL = Path(sys.argv.pop(1)).resolve()
APP = Path(os.path.abspath(sys.argv.pop(1)))
FIRST, SECOND, THIRD, OTHER = "Morning Tide", "Harbour Lights", "Low Water", "Paper Lanterns"


def song(path, frequency, *, seconds=12, **tags):
    path.parent.mkdir(parents=True, exist_ok=True)
    staged = path.with_name("." + path.name)
    metadata = [part for key, value in tags.items() for part in ("-metadata", f"{key}={value}")]
    subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                    f"sine=frequency={frequency}:duration={seconds}", *metadata, str(staged)], check=True, timeout=30)
    os.utime(staged, ns=(1_700_000_000_123_456_789 + frequency * 10**9,) * 2)
    staged.replace(path)


def until(predicate, what, timeout=20):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if result := predicate():
            return result
        time.sleep(0.03)
    raise AssertionError(f"Timed out waiting for {what}")


class Session:
    def __init__(self, case, client):
        self.case, self.client = case, client

    def ask(self, command, *, ok=True, **args):
        reply = self.client.request({"command": command, "args": args}, timeout=20)
        if ok:
            self.case.assertTrue(reply.get("ok"), (command, args, reply))
        return reply

    def tracks(self, **args):
        return {row["title"]: row for row in self.ask("library-tracks", **args)["tracks"]}

    def playing(self, title):
        return until(lambda: (status := self.ask("status"))["playback"]["state"] == "playing"
                     and (status.get("track") or {}).get("title") == title and status, f"{title} to play")

    def refused(self, row):
        """What the listener reads when a queued song cannot be played."""
        self.client.events.clear()
        self.ask("queue-jump", ok=False, occurrence=row["occurrence_id"])
        event = self.client.read_event(lambda event: event.get("event") == "track_skipped", timeout=10)
        self.case.assertIsNotNone(event, self.client.events)
        return event["message"]

    def advances(self):
        first = self.ask("status")["playback"]["elapsed"]
        until(lambda: self.ask("status")["playback"]["elapsed"] > first, "the position to advance")

    def queue(self):
        return self.ask("queue")["tracks"]

    def listed(self):
        """Path and rating of every row, so that a song listed twice shows."""
        rows = ((row["path"], row.get("rating")) for row in self.ask("library-tracks")["tracks"])
        return sorted(rows, key=lambda row: (row[0], row[1] or 0))

    def found(self, query):
        return {row["title"] for row in self.ask("search", query=query)["results"]}

    def playlist(self, name="Evening"):
        found, = (row for row in self.ask("playlists-list")["playlists"] if row["name"] == name)
        key = {"core_id": found["core_id"]} if found.get("core_id") else {"id": found["id"]}
        return key, [row["track"] for row in self.ask("playlist-tracks", **key)["items"]]

    def scan(self, **args):
        self.client.events.clear()
        self.ask("library-scan-start", **args)
        done = self.client.read_event(lambda event: event.get("message") == "Library metadata complete", timeout=40)
        self.case.assertIsNotNone(done, self.client.events)
        until(lambda: self.ask("library-scan-status")["idle"], "the scan to settle")
        outcome = self.ask("library-scan-status")["last_outcome"]
        self.case.assertFalse(outcome["error"], outcome)


class PlayableAtOnce(unittest.TestCase):
    maxDiff = None

    def setUp(self):
        self.trial = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="playable-at-once-")))
        self.env, self.root, self.socket = isolated_env(self.trial)
        self.media = self.trial / "music"
        self.workspace = self.trial / "workspace"
        self.workspace.mkdir(mode=0o700)
        album = self.media / "Coastline"
        self.first, self.second, self.third = (album / f"{n}.flac" for n in ("a", "b", "c"))
        self.other = self.media / "Lanterns/one.mp3"
        # The older library does not record a label, so a scan learns more
        # about this album than the upgrade carries.
        shared = dict(artist="The Quay", album_artist="The Quay", album="Coastline", date="2011", genre="Folk",
                      LABEL="Quay Records")
        for path, title, track, frequency in ((self.first, FIRST, 3, 440), (self.second, SECOND, 1, 550),
                                              (self.third, THIRD, 2, 660)):
            song(path, frequency, title=title, track=track, **shared)
        song(self.other, 770, title=OTHER, artist="Night Market", album="Lanterns", date="2019", genre="Folk")
        write_minimal_png(album / "cover.png", 32, 32)

    def identify(self, path, frequency, recording, **tags):
        song(path, frequency, artist="The Quay", album_artist="The Quay", album="Coastline", date="2011", genre="Folk",
             MUSICBRAINZ_TRACKID=recording, **tags)

    def generation(self, name):
        return dict(self.env, MUZAITEN_STORE_GENERATION=name)

    def cli(self, *arguments, expected=0, generation="selected"):
        result = subprocess.run([CTL, "--json", *map(str, arguments)], env=self.generation(generation),
                                capture_output=True, text=True, timeout=60)
        self.assertEqual(result.returncode, expected, (arguments, result.stdout, result.stderr))
        return json.loads(result.stdout) if result.stdout.strip() else {}

    @contextmanager
    def runtime(self, generation="selected", root=None):
        log = self.trial / "runtime.log"
        env, address = self.generation(generation), self.socket
        if root:
            env["MUZAITEN_STATE_ROOT"] = str(root)
            digest = hashlib.sha1(str(root / "state").encode()).hexdigest()
            address = address.with_name(f"muzaiten-{digest[:8]}.sock")
        with log.open("ab") as output:
            process = subprocess.Popen(wrap_dbus([str(APP)]), env=env, stdout=output, stderr=output)
            try:
                wait_for_runtime_ready(address, process, timeout=20)
                with UnixJsonClient(str(address), timeout=20) as client:
                    session = Session(self, client)
                    session.ask("hello", client_id="listener", actor_id="listener", access_tier="admin")
                    session.ask("subscribe", domains=["notices", "playback"])
                    yield session
                    session.ask("runtime-shutdown")
                process.wait(timeout=20)
            except BaseException:
                print(log.read_text(errors="replace")[-4000:], file=sys.stderr)
                raise
            finally:
                if process.poll() is None:
                    process.terminate()
                    process.wait(timeout=10)

    def older_library(self, *folders):
        """Scan and use a library with the older stores."""
        with self.runtime("legacy") as listener:
            for folder in (self.media, *folders):
                listener.ask("library-roots-add", path=str(folder))
            listener.scan(root=str(self.media))
            self.assertEqual(set(listener.tracks()), {FIRST, SECOND, THIRD, OTHER})
            listener.ask("rate", path=str(self.second), rating=80)
            key = listener.ask("playlist-create", name="Evening")["id"]
            listener.ask("playlist-add-items", id=key, paths=[str(self.first), str(self.other)])
            listener.ask("queue-replace", paths=[str(self.second), str(self.third), str(self.other)], play=False)

    def upgrade(self):
        command = ("legacy-bridge",)
        digest = self.cli(*command, "inspect", generation="legacy")["source_digest"]
        self.receipt = self.cli(*command, "prepare", self.workspace, "upgrade", digest, generation="legacy")
        self.assertTrue(self.receipt["reviewable"], self.receipt)
        self.confirmation = (self.workspace, "upgrade", digest, self.receipt["preparation_digest"])
        self.cli(*command, "confirm", *self.confirmation, "--prior", "legacy", generation="legacy")
        self.core = self.root / "data/generations" / self.receipt["generation"] / "core.sqlite"

    def rows(self, sql, *arguments):
        with closing(sqlite3.connect(self.core.as_uri() + "?mode=ro", uri=True)) as db:
            return db.execute(sql, arguments).fetchall()

    def files(self):
        """Current file and recording identities by path, with whether a scan read them."""
        return {path: (file, recording, bool(observed)) for path, file, recording, observed in self.rows("""
            SELECT r.absolute_path||'/'||p.relative_path,i.public_id,c.recording,c.observed_at
            FROM ops_file_placement p JOIN ops_file_root r USING(root) JOIN identity i ON i.rid=p.file_rid
            JOIN ops_file_capture c ON c.file_rid=p.file_rid WHERE p.present=1""")}

    def assert_unread(self):
        files = self.files()
        self.assertEqual(set(files), {str(p) for p in (self.first, self.second, self.third, self.other)})
        self.assertFalse(any(read for _, _, read in files.values()), files)
        # Only a scan proves content.
        self.assertEqual(self.rows("SELECT count(*) FROM ops_binding_content"), [(0,)])
        return files

    def test_everything_works_before_a_scan(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        with self.runtime() as listener:
            with self.subTest("browse"):
                artists = {row["name"]: row for row in listener.ask("library-artists")["artists"]}
                self.assertEqual(set(artists), {"The Quay", "Night Market"})
                albums = {row["title"]: row for row in listener.ask("library-albums")["albums"]}
                self.assertEqual({title: row["track_count"] for title, row in albums.items()},
                                 {"Coastline": 3, "Lanterns": 1})
                library = listener.tracks()
                self.assertEqual(set(library), {FIRST, SECOND, THIRD, OTHER})
                genres = [row["name"] for row in listener.ask("library-artists", group_mode="genre")["artists"]]
                self.assertEqual(genres, ["Folk"])
            with self.subTest("rating kept"):
                self.assertEqual(library[SECOND]["rating"], 80, library[SECOND])
            with self.subTest("search"):
                results = listener.ask("search", query="lantern")["results"]
                self.assertEqual([row["path"] for row in results], [str(self.other)])
            with self.subTest("restored queue"):
                queue = listener.queue()
                self.assertEqual([row["path"] for row in queue], [str(p) for p in (self.second, self.third, self.other)])
                listener.ask("queue-jump", occurrence=queue[0]["occurrence_id"])
                listener.playing(SECOND)
                listener.advances()
            with self.subTest("next song"):
                listener.ask("next")
                listener.playing(THIRD)
                listener.ask("seek", ms=11000)
                listener.playing(OTHER)
            with self.subTest("library"):
                listener.ask("play-file", path=str(self.first))
                listener.playing(FIRST)
                listener.advances()
            with self.subTest("playlist"):
                key, rows = listener.playlist()
                self.assertEqual([row["path"] for row in rows], [str(self.first), str(self.other)])
                listener.ask("playlist-play", **key, index=1)
                listener.playing(OTHER)
            with self.subTest("add to playlist"):
                listener.ask("playlist-add-items", **key, paths=[str(self.third)])
                until(lambda: [row["path"] for row in listener.playlist()[1]]
                      == [str(self.first), str(self.other), str(self.third)], "the added song")
            with self.subTest("artwork"):
                art = listener.ask("artwork-resolve", source="local", path=str(self.first),
                                   directory=str(self.first.parent))
                self.assertEqual(art.get("status"), "ready", art)
            with self.subTest("rate, love and ban"):
                listener.ask("rate", path=str(self.first), rating=60)
                until(lambda: listener.tracks()[FIRST]["rating"] == 60, "the new rating")
                # The file keeps its tag until a scan has read it.
                pending, = listener.ask("rating-review-list")["items"]
                self.assertEqual((pending["path"], pending["can_apply"]), (str(self.first), False))
                for path, title, preference in ((self.first, FIRST, "like"), (self.other, OTHER, "dislike")):
                    listener.ask("prefer", path=str(path), preference=preference)
                    listener.ask("play-file", path=str(path))
                    listener.playing(title)
                    until(lambda: listener.ask("status")["track"].get("preference") == preference, preference)
            with self.subTest("radio"):
                self.assertEqual(listener.ask("start-radio", path=str(self.second))["radio"], "started")
                listener.playing(SECOND)
                until(lambda: listener.ask("radio-reasons")["active"], "Radio")
        self.assertEqual(self.assert_unread(), carried)

    def test_changed_and_missing_files_wait_for_a_scan(self):
        self.older_library()
        self.upgrade()
        song(self.second, 880, title="Evening Tide", track=1, artist="The Quay", album="Coastline")
        self.third.unlink()
        with self.runtime() as listener:
            changed, missing, _ = listener.queue()
            self.assertIn("The file changed after the older library recorded it. Scan the library to play it.",
                          listener.refused(changed))
            self.assertIn("The file is missing. Reconnect its drive, or scan the library if the file moved.",
                          listener.refused(missing))
            # Playback goes on with the next song that has its recorded file.
            listener.playing(OTHER)
            self.assertIn("Scan the library, then rate it.",
                          listener.ask("rate", ok=False, path=str(self.second), rating=10)["error"])
            listener.scan(root=str(self.media))
            listener.ask("play-file", path=str(self.second))
            listener.playing("Evening Tide")
            self.assertNotIn(THIRD, listener.tracks())

    def test_replaced_song_with_another_recording_id(self):
        self.identify(self.second, 550, "11111111-1111-4111-8111-111111111111", title=SECOND, track=1)
        self.older_library()
        self.upgrade()
        before = self.files()[str(self.second)][1]
        self.identify(self.second, 880, "22222222-2222-4222-8222-222222222222", title="Evening Tide", track=1)
        with self.runtime() as listener:
            listener.scan(root=str(self.media))
            self.assertIn((str(self.second), None), listener.listed())
        self.assertNotEqual(self.files()[str(self.second)][1], before)

    def scan_nested(self, folder):
        self.older_library(self.second.parent)
        self.upgrade()
        carried = self.assert_unread()
        with self.runtime() as listener:
            before = listener.listed()
            self.assertEqual([path for path, _ in before], sorted(carried))
            listener.scan(root=str(folder))
            self.assertEqual(listener.listed(), before)
        scanned = self.files()
        self.assertEqual({path: ids[:2] for path, ids in scanned.items()}, {path: ids[:2] for path, ids in carried.items()})
        self.assertEqual({path for path, ids in scanned.items() if ids[2]},
                         {path for path in carried if Path(path).is_relative_to(folder)})
        self.assertEqual(self.rows("SELECT count(*) FROM ops_file_placement"), [(4,)])

    def test_nested_folders_list_each_song_once(self):
        self.scan_nested(self.media)

    def test_inner_folder_scanned_alone(self):
        self.scan_nested(self.second.parent)

    def test_only_a_scanned_file_is_fingerprinted(self):
        self.older_library()
        self.upgrade()
        song(self.second, 880, seconds=19, title="Evening Tide", track=1, artist="The Quay", album="Coastline")
        for selection in (("--path", self.second), ("--all",)):
            self.cli("identity", "fingerprint", *selection)
        self.assertEqual(self.rows("SELECT count(*) FROM ops_chromaprint_index"), [(0,)])
        with self.runtime() as listener:
            listener.scan(root=str(self.media))
        self.assertEqual(self.cli("identity", "fingerprint", "--all")["admitted"], 4)

    def test_drive_missing_during_the_first_scan(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        away = self.trial / "away"
        # The drive holds the whole library, or is mounted inside a folder that stays readable.
        for name in (".", "Coastline"):
            with self.subTest(folder=name), self.runtime() as listener:
                folder = self.media / name
                before = listener.listed()
                folder.rename(away)
                folder.mkdir()
                listener.ask("library-scan-start", root=str(self.media))
                until(lambda: listener.ask("library-scan-status")["idle"], "the scan of the empty folder")
                folder.rmdir()
                away.rename(folder)
                if name == "Coastline":
                    listener.scan(root=str(self.media))
                self.assertEqual(listener.listed(), before)
                self.assertEqual({path: ids[:2] for path, ids in self.files().items()},
                                 {path: ids[:2] for path, ids in carried.items()})
                self.assertEqual([row["path"] for row in listener.queue()],
                                 [str(p) for p in (self.second, self.third, self.other)])
                self.assertEqual([row["path"] for row in listener.playlist()[1]], [str(self.first), str(self.other)])
                listener.ask("queue-jump", occurrence=listener.queue()[0]["occurrence_id"])
                listener.playing(SECOND)
                listener.ask("stop")

    def test_a_failed_read_leaves_the_song_available(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        for path in carried:
            os.chmod(path, 0)
        with self.runtime() as listener:
            listener.scan(root=str(self.media))
            self.assertEqual(set(listener.tracks()), {FIRST, SECOND, THIRD, OTHER})
            for path in carried:
                os.chmod(path, 0o600)
            listener.ask("play-file", path=str(self.first))
            listener.playing(FIRST)
            self.assertEqual({path: ids[2] for path, ids in self.files().items()}, dict.fromkeys(carried, False))
            listener.scan(root=str(self.media))
        self.assertEqual({path: ids[2] for path, ids in self.files().items()}, dict.fromkeys(carried, True))

    def test_absent_drive_serves_as_soon_as_it_returns(self):
        self.older_library()
        away = self.trial / "away"
        self.media.rename(away)
        self.upgrade()
        carried = self.assert_unread()
        with self.runtime() as listener:
            # A list never asks the drive about its rows.
            self.assertEqual(set(listener.tracks()), {FIRST, SECOND, THIRD, OTHER})
            self.assertEqual([row["path"] for row in listener.queue()],
                             [str(p) for p in (self.second, self.third, self.other)])
            self.assertEqual([row["path"] for row in listener.playlist()[1]], [str(self.first), str(self.other)])
            self.assertIn("Reconnect its drive", listener.refused(listener.queue()[0]))
            listener.ask("library-scan-start", root=str(self.media))
            until(lambda: listener.ask("library-scan-status")["idle"], "the failed scan to end")
            away.rename(self.media)
            listener.ask("play-file", path=str(self.first))
            listener.playing(FIRST)
            self.assertEqual(set(listener.tracks()), {FIRST, SECOND, THIRD, OTHER})
        self.assertEqual(self.assert_unread(), carried)

    def test_scan_verifies_files_under_their_own_identities(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        identities = {path: ids[:2] for path, ids in carried.items()}
        recordings = self.rows("SELECT count(DISTINCT recording) FROM ops_file_capture")
        retagged = self.third.with_name(".retagged.flac")
        subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-i", self.third, "-c", "copy", "-metadata",
                        "title=Low Water (live)", retagged], check=True, timeout=30)
        retagged.replace(self.third)
        moved = self.media / "Sorted/lanterns.mp3"
        moved.parent.mkdir()
        self.other.rename(moved)
        identities[str(moved)] = identities.pop(str(self.other))
        with self.runtime() as listener:
            listener.ask("play-file", path=str(self.second))
            occurrence = listener.playing(SECOND)["track"]["occurrence_id"]
            before = {row["title"]: row["track_count"] for row in listener.ask("library-albums")["albums"]}
            self.assertEqual((listener.found("water"), listener.found("lantern")), ({THIRD}, {OTHER}))
            events = listener.client.events
            events.clear()
            listener.scan(root=str(self.media))
            albums = [(row["title"], row["track_count"]) for row in listener.ask("library-albums")["albums"]]
            self.assertEqual(sorted(albums), sorted(before.items()))
            self.assertEqual(set(listener.tracks()), {FIRST, SECOND, "Low Water (live)", OTHER})
            # The same session finds the new title and every other song.
            until(lambda: listener.found("water") == {"Low Water (live)"}, "the new title in search")
            self.assertEqual((listener.found("quay"), listener.found("lantern")),
                             ({FIRST, SECOND, "Low Water (live)"}, {OTHER}))
            status = listener.playing(SECOND)
            self.assertEqual(status["track"]["occurrence_id"], occurrence)
            self.assertFalse([event for event in events if event.get("event") == "track_skipped"])
            listener.advances()
            self.assertEqual(listener.tracks()[SECOND]["rating"], 80)
            # The song that played through the scan can still be rated and liked.
            listener.ask("rate", rating=90)
            listener.ask("prefer", preference="like")
            until(lambda: listener.tracks()[SECOND]["rating"] == 90
                  and listener.ask("status")["track"].get("preference") == "like", "the new annotations")
            self.assertEqual([row["path"] for row in listener.playlist()[1]], [str(self.first), str(moved)])
            for path, title in ((moved, OTHER), (self.third, "Low Water (live)"), (self.first, FIRST)):
                listener.ask("play-file", path=str(path))
                listener.playing(title)
        scanned = self.files()
        self.assertTrue(all(read for _, _, read in scanned.values()), scanned)
        self.assertEqual({path: ids[:2] for path, ids in scanned.items()}, identities)
        self.assertEqual(self.rows("SELECT count(DISTINCT recording) FROM ops_file_capture"), recordings)
        self.assertEqual(self.rows("SELECT count(*) FROM ops_binding_content"), [(4,)])

    def test_album_stays_whole_while_a_scan_reads_it(self):
        self.older_library()
        self.upgrade()
        self.assert_unread()
        earlier = self.trial / "earlier.sqlite"
        with closing(sqlite3.connect(self.core)) as db, closing(sqlite3.connect(earlier)) as copy:
            db.backup(copy)
        with self.runtime() as listener:
            listener.scan(root=str(self.media))
            scanned = listener.ask("library-albums")["albums"]
        self.assertTrue(all(row[2] for row in self.files().values()))
        # Return one song of the album to its state before the scan.
        with closing(sqlite3.connect(self.core)) as db, db:
            db.execute("ATTACH ? AS earlier", (str(earlier),))
            (file,), = db.execute("SELECT file_rid FROM ops_file_placement WHERE relative_path='Coastline/c.flac'")
            db.execute("DELETE FROM ops_binding_content WHERE file_rid=?", (file,))
            for table in ("ops_file_placement", "ops_file_capture", "ops_file_summary"):
                db.execute(f"DELETE FROM {table} WHERE file_rid=?", (file,))
                db.execute(f"INSERT INTO {table} SELECT * FROM earlier.{table} WHERE file_rid=?", (file,))
        self.assertEqual([path for path, row in self.files().items() if not row[2]], [str(self.third)])
        with self.runtime() as listener:
            albums = listener.ask("library-albums")["albums"]
            self.assertEqual([(row["selection_key"], row["track_count"]) for row in albums],
                             [(row["selection_key"], row["track_count"]) for row in scanned])

    def forget_places(self, where="1"):
        """Return files to an adoption that placed none of them."""
        with closing(sqlite3.connect(self.core)) as db, db:
            chosen = [row[0] for row in db.execute(f"SELECT file_rid FROM ops_file_placement WHERE {where}")]
            for table in ("ops_file_summary", "ops_binding_scan_recording", "ops_file_capture", "ops_file_placement"):
                db.executemany(f"DELETE FROM {table} WHERE file_rid=?", ((file,) for file in chosen))
            db.execute("DELETE FROM ops_file_root WHERE root NOT IN (SELECT root FROM ops_file_placement)")

    def test_installation_adopted_without_placements(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        self.forget_places()
        self.assertEqual(self.files(), {})
        # Core alone holds what this needs.
        for store in (*(self.root / "data").glob("*.sqlite*"), *(self.root / "state").glob("*.sqlite*")):
            store.rename(self.trial / store.name)
        with self.runtime() as listener:
            # A search that comes first may see an empty index.
            listener.found("lantern")
            until(lambda: len(self.files()) == 4, "the older library's files")
            self.assertEqual(self.assert_unread(), carried)
            until(lambda: len(listener.tracks()) == 4, "the library")
            until(lambda: listener.found("lantern") == {OTHER}, "the older library's songs in search")
            until(lambda: [row["path"] for row in listener.queue()]
                  == [str(p) for p in (self.second, self.third, self.other)], "the restored queue")
            listener.ask("play-file", path=str(self.first))
            listener.playing(FIRST)
        # An interruption leaves some files placed. The next start adds the rest, once.
        records = "SELECT kind,count(*) FROM record GROUP BY kind"
        held = self.rows(records)
        self.forget_places("relative_path LIKE '%/b.flac' OR relative_path LIKE '%/one.mp3'")
        self.assertEqual(len(self.files()), 2)
        with self.runtime():
            until(lambda: len(self.files()) == 4, "the remaining files")
        self.assertEqual(self.assert_unread(), carried)
        placed = self.rows("SELECT * FROM ops_file_placement ORDER BY file_rid")
        with self.runtime() as listener:
            self.assertEqual(len(listener.listed()), 4)
        self.assertEqual(self.rows("SELECT * FROM ops_file_placement ORDER BY file_rid"), placed)
        self.assertEqual(self.rows(records), held)

    def test_installation_scanned_in_part(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        self.forget_places()
        # Scan one folder as a version did that did not know the older files.
        with closing(sqlite3.connect(self.core)) as db, db:
            db.execute("UPDATE principal_trust SET basis='withheld' WHERE basis='predecessor'")
        with self.runtime() as listener:
            listener.scan(root=str(self.other.parent))
        with closing(sqlite3.connect(self.core)) as db, db:
            db.execute("UPDATE principal_trust SET basis='predecessor' WHERE basis='withheld'")
        apart, = self.files().values()
        self.assertNotEqual(apart[0], carried[str(self.other)][0])
        with self.runtime() as listener:
            until(lambda: len(self.files()) == 4, "the unscanned files")
            until(lambda: len(listener.listed()) == 4, "the library")
        self.assertEqual(self.files(), {**carried, str(self.other): apart})

    def test_checkpoint_and_export_before_a_scan(self):
        self.older_library()
        self.upgrade()
        carried = self.assert_unread()
        folder = self.trial / "checkpoint"
        folder.mkdir(mode=0o700)
        checkpoint = self.cli("checkpoint", "advance", folder)
        tip = checkpoint["segments"][-1]
        with self.runtime() as listener:
            playlist = listener.playlist()[0]["core_id"]
        exported = self.trial / "evening.mzt"
        self.cli("export", "playlist", playlist, exported)
        restored = self.trial / "restored"
        self.cli("checkpoint", "restore", folder, *(checkpoint[key] for key in ("installation", "core_origin", "history_origin")),
                 tip["generation"], tip["sha256"], restored, "recovery", "--own-library")
        with self.runtime(root=restored) as listener:
            _, rows = listener.playlist()
            self.assertEqual([row["title"] for row in rows], [FIRST, OTHER])
            self.cli("import", exported)
        self.assertEqual(self.assert_unread(), carried)
        with self.runtime() as listener:
            listener.scan(root=str(self.media))
            self.assertEqual(len(listener.playlist()[1]), 2)
        self.assertEqual({path: ids[:2] for path, ids in self.files().items()},
                         {path: ids[:2] for path, ids in carried.items()})


if __name__ == "__main__":
    unittest.main()
