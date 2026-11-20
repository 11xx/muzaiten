"""Hand-seeded four-owner inputs and their caller-visible expectations."""

from contextlib import closing
import json
from pathlib import Path
import shutil
import sqlite3
import sys
import tarfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "legacy_parity"))
from check import wav

MBID = "00000000-0000-4000-8000-000000000001"
UPDATED = "2024-01-02 03:04:05"
# Unequal timestamp domains are intentional. Event IDs are insertion
# coordinates, and the old explicit value supplies the asserted predecessor.
TIME = 1_700_000_000

RATINGS = {
    # old UI effective value, active portable value, number of current heads, is clear
    1: (70, 70, 1, False),
    2: (None, None, 1, True),
    3: (None, None, 0, False),
    4: (61, 61, 1, False),
    5: (70, 80, 2, False),
    6: (65, 65, 2, False),
    7: (90, 85, 1, False),
    8: (90, 90, 1, False),
    9: (90, 90, 1, False),
    10: (90, None, 1, True),
    11: (32, None, 0, False),
}

EVENTS = {
    1: [(None, 50), (50, 50), (50, 50), (50, 70)],
    2: [(None, 70), (70, None)],
    5: [(None, 70), (45, 80)],
    6: [(None, 40)],
    8: [(None, 90)],
    9: [(None, 90)],
    10: [(None, 90), (90, None)],
}
CURRENT = {1: 70, 4: 61, 5: 70, 6: 65, 8: 90, 9: 90}
TAG = {6: (20, "15"), 7: (90, "85"), 8: (90, "85"), 9: (90, "85"),
       10: (90, "85"), 11: (32, "321/1023")}

SCROBBLE_TOKEN = "synthetic-forbidden-retained-credential"
CUSTOM_DESTINATION = "12345678-1234-4234-8234-111111111111"
PRIVATE_ACCOUNT = "synthetic-forbidden-account"


def track(number):
    suffix = {1: "flac", 2: "mp3", 3: "opus"}.get(number, "wav")
    return f"/synthetic-media/{number:02d}.{suffix}"


def uri(number):
    return Path(track(number)).as_uri()


def schema(archive, name):
    with tarfile.open(archive) as bundle:
        return bundle.extractfile(f"profiles/org.muzaiten/{name}.sql").read().decode()


def install_schemas(archive, source):
    with closing(sqlite3.connect(":memory:")) as db:
        db.executescript(schema(archive, "muzaiten-library19"))
        for schema_name, file_name in (("library", "library"), ("playlists", "playlists"), ("state", "state")):
            with closing(sqlite3.connect(source / f"{file_name}.sqlite")) as dest:
                db.backup(dest, name=schema_name)
    with closing(sqlite3.connect(source / "history.sqlite")) as db, db:
        db.executescript(schema(archive, "muzaiten-schema8"))


def seed(archive, source, *, version=19):
    source.mkdir(mode=0o700)
    (source / ".synthetic-legacy-bridge").write_text('{"lineage":"0192c1d8-2301-788a-bcac-313000000019"}')
    install_schemas(archive, source)
    media = source / "media"
    media.mkdir(mode=0o700)
    for n in (1, 2, 3):
        name = Path(track(n)).name
        shutil.copyfile(Path(__file__).with_name("fixtures") / name, media / name)
    for n, (_, text) in TAG.items():
        (media / Path(track(n)).name).write_bytes(
            wav(f"Track {n}".encode(), MBID.encode(), (0, 40, 0, -40), text.encode()))
    for audio in media.iterdir():
        audio.chmod(0o400)
    with closing(sqlite3.connect(source / "library.sqlite")) as lib, lib:
        lib.executemany("INSERT INTO schema_migrations VALUES (?,?)", [(v, UPDATED) for v in range(1, version + 1)])
        if version == 18:
            lib.execute("DROP TABLE search_content_state")
        for n in RATINGS:
            audio = media / Path(track(n)).name
            rating = TAG[n][0] if n in TAG else None
            scale = "unknown" if n == 11 else "musicbee-compatible" if rating is not None else "none"
            lib.execute("""INSERT INTO tracks
                (id,path,parent_dir,filename,title,duration_ms,rating_0_100,rating_source,
                 musicbrainz_recording_id,file_size,file_mtime,scanned_at,codec)
                VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?)""",
                        (n, track(n), "/synthetic-media", Path(track(n)).name, f"Track {n}",
                         3000 + n, rating, scale, MBID if n <= 3 else None,
                         (audio.stat().st_size if audio.is_file() else 44 + n), TIME, UPDATED, Path(track(n)).suffix[1:]))
        lib.executemany("INSERT INTO user_track_ratings VALUES (?,?,?)",
                        [(track(n), value, UPDATED) for n, value in CURRENT.items()])
        lib.execute("INSERT INTO pending_track_rating_writes VALUES (?,?,?,?,?)",
                    (track(6), 55, "pending", "synthetic failure", UPDATED))
        lib.executemany("INSERT INTO user_track_flags VALUES (?,?,?,?)",
                        [(track(1), 1, 0, UPDATED), (track(2), 0, 1, UPDATED)])
        lib.execute("INSERT INTO app_settings VALUES ('lastfm.sessionKey',?,?)", (SCROBBLE_TOKEN, UPDATED))
    with closing(sqlite3.connect(source / "playlists.sqlite")) as db, db:
        db.executemany("INSERT INTO schema_migrations VALUES (?,?)", [(v, UPDATED) for v in range(1, 5)])
        db.execute("INSERT INTO playlists VALUES (5,'Synthetic repeats','Private note',?,?)", (TIME, TIME + 1))
        paths = [uri(1), track(2), track(1), "/synthetic-media/unavailable.wav"]
        db.executemany("""INSERT INTO playlist_items(id,playlist_id,ordinal,track_path,title_snapshot,
                          added_at,modified_at,status) VALUES (?,5,?,?,?,?,?,?)""",
                       [(n + 11, n, p, f"Item {n}", TIME, TIME, "missing" if n == 3 else "matched")
                        for n, p in enumerate(paths)])
    with closing(sqlite3.connect(source / "state.sqlite")) as db, db:
        db.execute("INSERT INTO meta VALUES('schemaVersion','1')")
        queue = [{"path": p, "title": f"Queue item {n}"} for n, p in enumerate([track(2), uri(1), track(2)])]
        state = {
            "queue.state": {"queueId": "current", "queueSourcePlaylistId": "5", "tracks": queue},
            "queue.cursor": {"queueId": "current", "index": 1, "playNextInsertIndex": 3},
            "queue.snapshots": {"saved": [{"id": "saved", "name": "Saved", "savedAt": TIME, "sourcePlaylistId": "5",
                                           "tracks": list(reversed(queue[:2])), "index": 0, "playNextInsertIndex": 1}]},
            "unrelated.private.setting": PRIVATE_ACCOUNT,
        }
        db.executemany("INSERT INTO settings VALUES (?,?,?)",
                       [(key, json.dumps(value), UPDATED) for key, value in state.items()])
    completion = None
    with closing(sqlite3.connect(source / "history.sqlite")) as db, db:
        db.execute("INSERT INTO meta VALUES('schemaVersion','8'),('deliveriesMigratedFromLegacyFlags','1')")
        for n, events in EVENTS.items():
            for old, new in events:
                act = db.execute("""INSERT INTO rating_events
                    (occurred_at,track_path,old_user_rating,old_effective_rating,new_rating,
                     source_surface,playing_track_path,playing_source,radio_active)
                    VALUES (?,?,?,?,?,'playlist',?,'queue',1)""", (TIME, uri(n), old, old, new, track(2)))
                if n == 8:
                    completion = {"event": act.lastrowid, "accepted": 90}
        db.executemany("""INSERT INTO listens
            (id,listened_at,title,artist,path,duration_ms,track_json,owed_lastfm,sent_lastfm)
            VALUES (?,?,?,'Artist',?,120001,?,1,?)""",
                       [(7, TIME, "As played", uri(1), json.dumps({"path": uri(1)}), 0),
                        (9, TIME + 60, "As played", track(1), json.dumps({"path": track(1)}), 1)])
        db.execute("UPDATE listens SET owed_listenbrainz=1 WHERE id=9")
        db.execute("INSERT INTO listen_deliveries VALUES(7,'lastfm',0),(9,'lastfm',1),(7,?,0)",
                   (CUSTOM_DESTINATION,))
        db.execute("""INSERT INTO play_events
            (id,started_at,ended_at,played_ms,duration_ms,completion,outcome,user_initiated,source,shuffle_mode,
             track_path,previous_track_path,session_id,track_json)
            VALUES(5,?,?,54000,120002,0.45,'next',1,'saved-queue','off',?,?,'historical-session',?)""",
                   (TIME + 1, TIME + 55, track(2), uri(1), json.dumps({"path": track(2)})))
    raw = {track(n): {"text": text, "scale": "unknown" if n == 11 else "musicbee-compatible", "key": "RATING"}
           for n, (_, text) in TAG.items()}
    raw[track(8)]["completion"] = completion
    (source / "observations.json").write_text(json.dumps(raw))
