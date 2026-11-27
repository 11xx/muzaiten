"""Reopen the output of the real offline legacy preparation command."""

import ast
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import sqlite3
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_source import APP, CONTRACT, CTL, connect, fingerprint
import legacy_fixture


def rated_flac(path, rating):
    original = (Path(__file__).parent / "fixtures/01.flac").read_bytes()
    assert original[:4] == b"fLaC"
    offset = 4
    blocks = []
    while True:
        flags = original[offset]
        size = int.from_bytes(original[offset + 1:offset + 4], "big")
        body = original[offset + 4:offset + 4 + size]
        blocks.append((flags & 127, body))
        offset += 4 + size
        if flags & 128:
            break
    vendor = b"legacy preparation fixture"
    comment = f"RATING={rating}".encode()
    vorbis = struct.pack("<I", len(vendor)) + vendor + struct.pack("<II", 1, len(comment)) + comment
    blocks = [(kind, body) for kind, body in blocks if kind != 4] + [(4, vorbis)]
    path.write_bytes(b"fLaC" + b"".join(bytes([kind | (128 if i == len(blocks) - 1 else 0)])
        + len(body).to_bytes(3, "big") + body for i, (kind, body) in enumerate(blocks)) + original[offset:])
    path.chmod(0o400)


class PrepareLegacy(unittest.TestCase):
    def setUp(self):
        trial = Path(self.enterContext(tempfile.TemporaryDirectory(prefix="legacy-prepare-")))
        self.root = trial / "source"
        self.data = self.root / "data"
        self.state = self.root / "state"
        self.workspace = trial / "workspace"
        self.root.mkdir(mode=0o700)
        self.workspace.mkdir(mode=0o700)
        self.state.mkdir(mode=0o700)
        legacy_fixture.seed(CONTRACT, self.data)
        (self.data / ".synthetic-legacy-bridge").unlink()
        (self.data / "observations.json").unlink()
        shutil.move(self.data / "state.sqlite", self.state / "state.sqlite")
        self.env = dict(os.environ, MUZAITEN_STATE_ROOT=str(self.root), MUZAITEN_STORE_GENERATION="legacy")
        self.command = [CTL, "--json", "legacy-bridge"]
        self.library = self.data / "library.sqlite"
        self.history = self.data / "history.sqlite"

    def run_cli(self, *arguments, expected=0, env=None):
        result = subprocess.run(arguments, capture_output=True, text=True, timeout=30, env=env or self.env)
        self.assertEqual(result.returncode, expected, (arguments, result.stdout, result.stderr))
        return result

    def digest(self):
        result = self.run_cli(*self.command, "inspect")
        return json.loads(result.stdout)["source_digest"]

    def prepare(self, operation, digest, expected=0, extra=()):
        before = fingerprint(self.root)
        reply = self.run_cli(*self.command, "prepare", self.workspace, operation, digest, *extra, expected=expected)
        self.assertEqual(before, fingerprint(self.root))
        for private in (legacy_fixture.SCROBBLE_TOKEN, legacy_fixture.PRIVATE_ACCOUNT):
            self.assertNotIn(private, reply.stdout + reply.stderr)
        return json.loads(reply.stdout)

    def test_reopened_pair_and_stable_retry(self):
        with connect(self.data / "playlists.sqlite") as db, db:
            self.assertEqual(db.execute("UPDATE playlist_items SET status='approx' WHERE ordinal=0").rowcount, 1)
        with connect(self.state / "state.sqlite") as db, db:
            (raw,) = db.execute("SELECT value FROM settings WHERE key='queue.snapshots'").fetchone()
            snapshots = json.loads(raw)
            snapshots["saved"][0]["id"] = "current"
            db.execute("UPDATE settings SET value=? WHERE key='queue.snapshots'", (json.dumps(snapshots),))
        with connect(self.library) as db, db:
            db.execute("CREATE TABLE scrobbler_session_routes(id TEXT PRIMARY KEY, backend TEXT NOT NULL,"
                       " slot TEXT NOT NULL, account TEXT NOT NULL)")
            db.execute("INSERT INTO scrobbler_session_routes VALUES(?,'session-memory',?,?)",
                       (legacy_fixture.CUSTOM_DESTINATION, legacy_fixture.SCROBBLE_TOKEN, legacy_fixture.PRIVATE_ACCOUNT))
        with connect(self.history) as db, db:
            db.execute("""INSERT INTO imported_listens(source,listened_at,title,artist,matched_track_path)
                VALUES('lastfm',1700000000,'Earlier', 'Artist',?)""", (legacy_fixture.track(1),))
        self.run_cli(sys.executable, "-c", """
import os, sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("PRAGMA journal_mode=WAL").fetchone()
db.execute("PRAGMA wal_autocheckpoint=0")
db.execute("INSERT INTO queue_removals(occurred_at,track_path,was_radio_pick,was_unheard,radio_active)"
           " VALUES(1700000000,?,1,1,1)", (sys.argv[2],))
db.commit()
os._exit(0)
""", self.history, legacy_fixture.track(2))
        with closing(sqlite3.connect(self.history.as_uri() + "?immutable=1", uri=True)) as main:
            self.assertEqual(main.execute("SELECT count(*) FROM queue_removals").fetchone(), (0,))
        digest = self.digest()
        first = self.prepare("first", digest)
        self.assertEqual(first["reopened_core"], dict(recordings=11, files=11, playlists=1, queues=2,
                                                     occurrences=9, rating_contexts=13))
        self.assertEqual(first["reopened_history"], dict(listens=3, imported=1, play_events=1,
                                                        radio_picks=0, queue_removals=1))
        output = Path(first["output"])
        generation = first["generation"]
        self.assertFalse((output / "data/generations/selected.cbor").exists())
        self.assertFalse((self.data / "generations/selected.cbor").exists())
        for file in self.workspace.rglob("*"):
            if file.is_file():
                contents = file.read_bytes()
                for value in (legacy_fixture.SCROBBLE_TOKEN, legacy_fixture.PRIVATE_ACCOUNT):
                    self.assertNotIn(value.encode(), contents, file)
        owners = first["preview"]["delivery"]
        self.assertTrue(any(o["destination"] == "lastfm" and o["route"] == "legacy-route" and
                            o["execution"] == "deferred" for o in owners))
        self.assertTrue(any(o["destination"] == "lastfm" and o["route"] == "legacy-marked" for o in owners))
        self.assertIn(dict(destination=legacy_fixture.CUSTOM_DESTINATION, route="session-only-restart",
                           sent=False, count=1, execution="deferred"), owners)
        admitted = {row["path"]: row for row in first["rating_sample"]}
        self.assertEqual(admitted[legacy_fixture.track(1)]["value"], 70)
        self.assertTrue(admitted[legacy_fixture.track(2)]["cleared"])
        self.assertEqual(admitted[legacy_fixture.track(5)]["legacy_effective"], 70)
        self.assertTrue(admitted[legacy_fixture.track(5)]["conflict"])
        self.assertEqual(admitted[legacy_fixture.track(5)]["value"], 80)
        self.assertEqual(admitted[legacy_fixture.track(9)]["value"], 90)
        self.assertTrue(admitted[legacy_fixture.track(10)]["cleared"])
        stored = output / "data/generations" / generation
        with connect(stored / "core.sqlite") as db:
            persisted_queue = db.execute(
                "SELECT role,current_index,play_next_index FROM ops_queue_doc ORDER BY role").fetchall()
            self.assertEqual(persisted_queue, [("current", 1, 3), ("saved", 0, 1)])
            members = db.execute("""SELECT o.occurrence_rid,i.public_id,o.status
                FROM occurrence o JOIN playlist p USING(playlist_rid)
                LEFT JOIN identity i ON i.rid=o.recording_rid
                WHERE p.kind='playlist' AND o.current=1 ORDER BY o.place""").fetchall()
            self.assertEqual(len({identity for identity, _, _ in members}), 4)
            first_record = admitted[legacy_fixture.track(1)]["recording"]
            second_record = admitted[legacy_fixture.track(2)]["recording"]
            self.assertEqual([(record, status) for _, record, status in members],
                             [(first_record, "resolved"), (second_record, "resolved"),
                              (first_record, "resolved"), (None, "missing")])
            self.assertNotEqual(first_record, second_record)
            self.assertNotEqual(first_record, admitted[legacy_fixture.track(3)]["recording"])
        with connect(stored / "history.sqlite") as db:
            self.assertEqual(db.execute(
                "SELECT count(DISTINCT public_id),count(DISTINCT recording_id) FROM history_listen"
                " WHERE witness='bridge' AND rid NOT IN (SELECT subject_rid FROM history_evidence"
                " WHERE kind='org.muzaiten.legacy-import/1')").fetchone(), (2, 1))

        selected_env = dict(self.env, MUZAITEN_STATE_ROOT=str(output), MUZAITEN_STORE_GENERATION=generation)
        self.run_cli(CTL, "--json", "genre-alias", "set", "scene", "style", env=selected_env)
        reread = self.run_cli(CTL, "--json", "genre-alias", "list", env=selected_env)
        self.assertEqual(json.loads(reread.stdout), [dict(alias="scene", canonical="style")])
        self.assertEqual(self.prepare("first", digest), first | {"replayed": True, "reviewable": False})

        with connect(self.library) as db, db:
            db.execute("UPDATE tracks SET title='Changed title' WHERE id=1")
        self.assertIn("cut changed", self.prepare("first", digest, 2)["issues"][0]["error"])
        changed = self.digest()
        self.assertIn("another cut", self.prepare("first", changed, 2)["issues"][0]["error"])
        second = self.prepare("second", changed)
        self.assertNotEqual(generation, second["generation"])
        second_ids = {row["path"]: row["recording"] for row in second["rating_sample"]}
        self.assertEqual(second_ids, {path: row["recording"] for path, row in admitted.items()})
        self.run_cli(sys.executable, "-IB", Path(__file__).with_name("check_cutover.py"), CTL, APP, CONTRACT,
                     "LegacyCutover.test_selection_roundtrip")

    def test_schema_twenty_and_guarded_tag_read(self):
        self.run_cli(CTL, "genre-alias", "list")
        with connect(self.library) as db, db:
            db.execute("DELETE FROM app_settings WHERE key='lastfm.sessionKey'")
            db.execute("INSERT INTO app_settings VALUES('scrobble.offline','true','2026-01-01')")
            db.executemany("INSERT INTO mpd_import_batches VALUES(?)", [("active",), ("incomplete",)])
            db.executemany("INSERT INTO mpd_import_tracks(batch,uri,title,payload_bytes) VALUES(?,'01.flac',?,24)",
                           [("active", "Published title"), ("incomplete", "Unpublished replacement")])
            db.execute("INSERT INTO mpd_catalogues(source,batch,music_directory,config_path)"
                       " VALUES('source','active','/synthetic','/synthetic/config')")
        self.run_cli(APP, "--demo-screens", self.root.parent / "screens", "--demo-size", "640x480",
                     "--demo-file-explorer-system-path", self.root)
        media = self.data / "media"
        rating_paths = {number: legacy_fixture.track(number) for number in legacy_fixture.RATINGS}
        with connect(self.library) as lib, lib, connect(self.history) as history, history:
            lib.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
            for number, (_, raw) in legacy_fixture.TAG.items():
                stamped = media / f"rating-{number}.flac"
                rated_flac(stamped, raw)
                observed = stamped.stat()
                original = rating_paths[number]
                lib.execute("UPDATE tracks SET path=?,parent_dir=?,filename=?,file_size=?,file_mtime=?,codec='flac' WHERE id=?",
                            (str(stamped), str(media), stamped.name, observed.st_size, int(observed.st_mtime), number))
                for table in ("user_track_ratings", "pending_track_rating_writes"):
                    lib.execute(f"UPDATE {table} SET track_path=? WHERE track_path=?", (str(stamped), original))
                history.execute("UPDATE rating_events SET track_path=? WHERE track_path=?",
                                (stamped.as_uri(), legacy_fixture.uri(number)))
                rating_paths[number] = str(stamped)
        with connect(self.data / "playlists.sqlite") as db, db:
            db.execute("UPDATE playlist_items SET status='missing',scan_missing=1 WHERE ordinal=0")
        result = self.prepare("twenty", self.digest(), extra=("--media-root", media))
        self.assertEqual(result["preview"]["source"]["stores"]["library"], 20)
        self.assertEqual(result["preview"]["source"]["stores"]["playlists"], 5)
        self.assertEqual(result["preview"]["source"]["rows"]["library"]["mpd_published_tracks"], 1)
        self.assertEqual(result["preview"]["source"]["rows"]["library"]["mpd_unpublished_tracks"], 1)
        self.assertEqual(result["preview"]["source"]["rows"]["playlists"]["scan_marked_missing"], 1)
        self.assertEqual(result["preview"]["source"]["rows"]["playlists"]["missing_without_scan_mark"], 1)
        self.assertNotIn("Unpublished replacement", json.dumps(result))
        self.assertEqual(result["reopened_core"]["recordings"], 11)
        ratings = {row["path"]: row for row in result["rating_sample"]}
        for number, expected in legacy_fixture.RATINGS.items():
            row = ratings[rating_paths[number]]
            self.assertEqual((row.get("legacy_effective"), row.get("value"), row["heads"], row["cleared"]),
                             expected, number)
        reasons = {(row["reference"], row["reason"]) for row in result["preview"]["examples"]}
        for number, reason in ((6, "pending_disagrees"), (8, "write_completion_unknown"),
                               (9, "write_completion_unknown"), (10, "stale_tag_after_clear"),
                               (11, "unknown_tag_scale")):
            self.assertIn((rating_paths[number], reason), reasons)

        outside = self.root.parent / "outside-media"
        outside.mkdir(mode=0o700)
        external = outside / "tag.flac"
        shutil.copy2(rating_paths[7], external)
        alias = media / "alias"
        alias.symlink_to(outside, target_is_directory=True)
        unsafe = alias / external.name
        with connect(self.library) as db, db:
            db.execute("UPDATE tracks SET path=?,parent_dir=?,filename=? WHERE id=7",
                       (str(unsafe), str(alias), external.name))
        guarded = self.prepare("read-guard", self.digest(), extra=("--media-root", media))
        recovered = next(row for row in guarded["rating_sample"] if row["path"] == str(unsafe))
        self.assertEqual(recovered["legacy_effective"], 90)
        self.assertNotIn("value", recovered)
        self.assertIn({"reference": str(unsafe), "reason": "raw_tag_unavailable"}, guarded["preview"]["examples"])

    def test_large_and_id3_prefixed_flac_rating_adoption(self):
        media = self.data / "media"
        large = media / "large-rated.flac"
        wrapped = media / "id3-wrapped-rated.flac"
        try:
            rated_flac(large, "85")
            large.chmod(0o600)
            payload = large.read_bytes()
            min_size = (33 << 20)
            with large.open("ab") as handle:
                chunk = b"\x00" * (1 << 20)
                remaining = max(0, min_size - len(payload))
                while remaining > 0:
                    step = min(remaining, len(chunk))
                    handle.write(chunk[:step])
                    remaining -= step
            large.chmod(0o400)
            self.assertGreater(large.stat().st_size, 32 << 20)

            rated_flac(wrapped, "70")
            wrapped.chmod(0o600)
            title_payload = b"\x03ID3 Wrapped FLAC"
            frame = b"TIT2" + struct.pack("!I", len(title_payload)) + b"\x00\x00" + title_payload
            body = frame + bytes(16)
            syncsafe_len = bytes((len(body) >> shift) & 127 for shift in (21, 14, 7, 0))
            wrapped.write_bytes(b"ID3\x03\x00\x00" + syncsafe_len + body + wrapped.read_bytes())
            wrapped.chmod(0o400)

            large_stat = large.stat()
            wrapped_stat = wrapped.stat()
            sparse_invalid = media / "sparse-64m-invalid.flac"
            with sparse_invalid.open("wb") as handle:
                handle.truncate(64 << 20)
            sparse_invalid.chmod(0o400)
            sparse_stat = sparse_invalid.stat()
            with connect(self.library) as lib, lib:
                lib.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
                lib.execute("UPDATE tracks SET path=?,parent_dir=?,filename=?,file_size=?,file_mtime=?,codec='flac',"
                            "rating_0_100=90,rating_source='musicbee-compatible',metadata_scanned=1 WHERE id=7",
                            (str(large), str(media), large.name, large_stat.st_size, int(large_stat.st_mtime)))
                lib.execute("UPDATE tracks SET path=?,parent_dir=?,filename=?,file_size=?,file_mtime=?,codec='flac',"
                            "rating_0_100=70,rating_source='musicbee-compatible',metadata_scanned=1 WHERE id=3",
                            (str(wrapped), str(media), wrapped.name, wrapped_stat.st_size, int(wrapped_stat.st_mtime)))
                lib.execute("""INSERT INTO tracks
                    (id,path,parent_dir,filename,title,duration_ms,rating_0_100,rating_source,
                     file_size,file_mtime,scanned_at,metadata_scanned,codec)
                    VALUES (12,?,?,?,'Sparse invalid',3000,80,'musicbee-compatible',?,?,?,1,'flac')""",
                            (str(sparse_invalid), str(media), sparse_invalid.name,
                             sparse_stat.st_size, int(sparse_stat.st_mtime), legacy_fixture.UPDATED))

            result = self.prepare("large-id3-flac", self.digest(), extra=("--media-root", media))
            ratings = {row["path"]: row for row in result["rating_sample"]}
            self.assertEqual(ratings[str(large)].get("value"), 85, ratings[str(large)])
            self.assertEqual(ratings[str(large)]["heads"], 1, ratings[str(large)])
            self.assertEqual(ratings[str(wrapped)].get("value"), 70, ratings[str(wrapped)])
            self.assertEqual(ratings[str(wrapped)]["heads"], 1, ratings[str(wrapped)])
            self.assertNotIn("value", ratings[str(sparse_invalid)], ratings[str(sparse_invalid)])
            unavailable = {row["reference"] for row in result["preview"]["examples"]
                           if row["reason"] == "raw_tag_unavailable"}
            self.assertNotIn(str(large), unavailable)
            self.assertNotIn(str(wrapped), unavailable)
            self.assertIn(str(sparse_invalid), unavailable)
        finally:
            for artifact in (large, media / "sparse-64m-invalid.flac"):
                if artifact.exists():
                    artifact.chmod(0o600)
                    artifact.unlink()

    def test_orphan_relation_and_borrowed_destination(self):
        (self.workspace / "prepared-borrowed").mkdir(mode=0o700)
        borrowed = self.workspace / "prepared-borrowed/untouched"
        borrowed.write_bytes(b"owned by the caller")
        self.assertIn("occupied", self.prepare("borrowed", self.digest(), 2)["issues"][0]["error"])
        self.assertEqual(borrowed.read_bytes(), b"owned by the caller")
        with connect(self.history) as db, db:
            db.execute("INSERT INTO listen_deliveries VALUES (999, 'lastfm', 0)")
        self.assertIn("owning row", self.prepare("orphan", self.digest(), 2)["issues"][0]["error"])
        self.assertFalse((self.workspace / "prepared-orphan").exists())

    def test_cutover_and_selected_runtime(self):
        script = Path(__file__).with_name("check_cutover.py")
        tree = ast.parse(script.read_text(encoding="utf-8"), filename=str(script))
        names = []
        for node in tree.body:
            if isinstance(node, ast.ClassDef) and node.name == "LegacyCutover":
                names = [
                    item.name
                    for item in node.body
                    if isinstance(item, ast.FunctionDef) and item.name.startswith("test_")
                ]
                break
        self.assertTrue(names)
        for name in names:
            with self.subTest(cutover=name):
                self.run_cli(sys.executable, "-IB", script, CTL, APP, CONTRACT, f"LegacyCutover.{name}")

    def test_schema_nine_imported_history_shape(self):
        # Exercise admission and mapping independently of the producer.
        with connect(self.history) as db, db:
            db.execute("""INSERT INTO imported_listens(id,source,listened_at,artist,title,album)
                VALUES(33,'listenbrainz',1700000500,'Same artist','Same title','Prior observation')""")
        eight = self.prepare("eight", self.digest())
        self.assertEqual(eight["reopened_history"]["imported"], 1)

        def read(result):
            path = Path(result["output"]) / "data/generations" / result["generation"] / "history.sqlite"
            with connect(path) as db:
                prior = db.execute("""SELECT l.public_id FROM history_listen l JOIN history_record r USING(rid)
                    WHERE l.witness='bridge' AND instr(r.body,CAST('Prior observation' AS BLOB))>0""").fetchone()
                keyed = db.execute("SELECT public_id,recording_id FROM history_listen"
                                   " WHERE witness='provider-row' ORDER BY public_id").fetchall()
                facts = [row[0] for row in db.execute("""SELECT r.body FROM history_evidence e JOIN history_record r USING(rid)
                    WHERE e.kind='org.muzaiten.legacy-import/1'""")]
            return prior, keyed, facts

        original, _, _ = read(eight)
        self.assertIsNotNone(original)
        with connect(self.history) as db, db:
            db.execute("UPDATE meta SET value='9' WHERE key='schemaVersion'")
        refused = self.run_cli(*self.command, "inspect", expected=2)
        self.assertIn("incompatible uniqueness", refused.stdout)
        with connect(self.history) as db, db:
            db.executescript("""
                ALTER TABLE imported_listens RENAME TO previous_import;
                CREATE TABLE imported_listens(id INTEGER PRIMARY KEY, source TEXT NOT NULL,
                    listened_at INTEGER NOT NULL, title TEXT NOT NULL, artist TEXT NOT NULL, album TEXT,
                    mb_recording_id TEXT, matched_track_path TEXT, provider_account TEXT,
                    provider_row TEXT, provider_evidence BLOB,
                    UNIQUE(source,provider_account,provider_row),
                    CHECK((provider_account IS NULL) = (provider_row IS NULL)));
                CREATE UNIQUE INDEX imported_local ON imported_listens(source,listened_at,artist,title)
                    WHERE provider_row IS NULL;
                INSERT INTO imported_listens SELECT *,NULL,NULL,NULL FROM previous_import;
                DROP TABLE previous_import;
            """)
            db.executemany("""INSERT INTO imported_listens VALUES(?, 'listenbrainz', 1700000500,
                'Same title', 'Same artist', ?, NULL, ?, ?, ?, ?)""", [
                    (31, "Edition A", legacy_fixture.track(1), "synthetic-account", "producer-row-a",
                     b'{"inserted_at":2.5,"listen_id":null,"listened_at":1700000500,"recording_mbid":null,"recording_msid":"00000000-0000-4000-8000-000000000031"}'),
                    (32, "Edition B", legacy_fixture.track(2), "synthetic-account", "producer-row-b",
                     b'{"listened_at":1700000500,"recording_msid":"00000000-0000-4000-8000-000000000032"}'),
                    (34, "Other account", legacy_fixture.track(1), "other-account", "producer-row-a", None),
                ])
        result = self.prepare("nine", self.digest())
        self.assertEqual(result["preview"]["source"]["stores"]["history"], 9)
        self.assertEqual(result["reopened_history"]["imported"], 4)
        prior, keyed, facts = read(result)
        self.assertEqual(prior, original)
        self.assertEqual(len(keyed), 3)
        self.assertEqual(len({row[1] for row in keyed}), 2)
        self.assertEqual(len(facts), 4)
        self.assertEqual(sum(b"provider_account" in record for record in facts), 3)
        self.assertEqual(sum(b"producer-row-a" in record for record in facts), 2)
        self.assertEqual(sum(b"producer-row-b" in record for record in facts), 1)
        self.assertTrue(any(b'"inserted_at":2.5,"listen_id":null' in record for record in facts))
        with connect(self.history) as db, db:
            db.execute("UPDATE imported_listens SET id=id+100 WHERE provider_row IS NOT NULL")
        updated, reordered, _ = read(self.prepare("reordered", self.digest()))
        self.assertEqual((updated, reordered), (original, keyed))
        with connect(self.history) as db, db:
            db.execute("UPDATE imported_listens SET provider_evidence=? WHERE id=131",
                       (b'{"inserted_at":true,"listened_at":1700000500}',))
        refusal = self.prepare("bad-evidence", self.digest(), 2)
        self.assertIn("evidence value", refusal["issues"][0]["error"])
        with connect(self.history) as db, db:
            (ddl,) = db.execute("SELECT sql FROM sqlite_master WHERE name='imported_listens'").fetchone()
            weak = ddl.replace("(provider_row IS NULL))", "(provider_row IS NULL) OR 1)")
            self.assertNotEqual(ddl, weak)
            db.execute("PRAGMA writable_schema=ON")
            db.execute("UPDATE sqlite_master SET sql=? WHERE name='imported_listens'", (weak,))
        refused = self.run_cli(*self.command, "inspect", expected=2)
        self.assertIn("missing paired provider nullability", refused.stdout)
        with connect(self.history) as db, db:
            db.execute("PRAGMA writable_schema=ON")
            db.execute("UPDATE sqlite_master SET sql=? WHERE name='imported_listens'", (ddl,))
        with connect(self.history) as db, db:
            db.execute("DROP INDEX imported_local")
            db.execute("CREATE UNIQUE INDEX imported_local ON imported_listens(source,listened_at,artist,title)"
                       " WHERE provider_account IS NULL")
        refused = self.run_cli(*self.command, "inspect", expected=2)
        self.assertIn("incompatible provider index", refused.stdout)


if __name__ == "__main__":
    unittest.main()
