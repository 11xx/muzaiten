"""Profiles of every released schema and what an upgrade must make of them."""

from contextlib import closing
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess

SCHEMAS = Path(__file__).with_name("fixtures") / "schemas"
UPDATED = "2026-01-02 03:04:05"
TIME = 1_780_000_000
STORES = {"library": "data", "playlists": "data", "history": "data", "state": "state"}

# What the releases before the State database kept in the library, with values
# that no default has. The queue names its songs out of order.
def early_settings(version, songs):
    kept = {"albumGrid.view": '{"size":211}', "trackTable.view": '{"sort":"year"}'}
    if version >= 3:
        kept |= {"mainWindow.view": '{"split":[3,7]}', "mpd.host": "synthetic.invalid", "mpd.port": "6611",
                 "queue.state": json.dumps({"queueId": "current", "index": 1, "playNextInsertIndex": 2, "tracks": [
                     {"path": path, "title": title} for path, title in zip((songs[3], songs[0], songs[2]), "DAC")]})}
    if version >= 5:
        kept["playback.state"] = json.dumps({"path": songs[0], "positionMs": 61_000})
    return kept


# The first release that wrote each combination of schemas. None is a store
# that the release did not have.
RELEASES = {
    "2026.05.23": (2, None, None, None),
    "2026.05.24": (3, None, None, None),
    "2026.05.25": (5, None, None, None),
    "2026.05.29": (6, None, None, 1),
    "2026.05.31": (7, None, None, 1),
    "2026.06.06": (8, None, None, 1),
    "2026.06.11": (8, 2, 2, 1),
    "2026.06.13": (9, 2, 2, 1),
    "2026.06.20": (9, 4, 2, 1),
    "2026.07.07": (16, 4, 7, 1),
    "2026.07.19": (18, 4, 7, 1),
    "2026.08.19": (18, 4, 8, 1),
    "2026.9.11": (19, 4, 8, 1),
}


def store(root, name):
    return root / STORES[name] / f"{name}.sqlite"


def connect(path):
    return closing(sqlite3.connect(path))


def insert(db, table, **row):
    """Adds the columns that this schema has."""
    known = {column[1] for column in db.execute(f"PRAGMA table_info({table})")}
    row = {key: value for key, value in row.items() if key in known}
    if row:
        db.execute(f"INSERT INTO {table}({','.join(row)}) VALUES({','.join('?' * len(row))})", list(row.values()))


def seed(root, versions, media):
    """Fills a profile with the same content in the schemas of one release."""
    for directory in (root, root / "data", root / "state"):
        directory.mkdir(mode=0o700, exist_ok=True)
    songs = [f"{media}/{number}.flac" for number in range(1, 6)]
    for name, version in zip(STORES, versions):
        if version is None:
            continue
        with connect(store(root, name)) as db, db:
            db.executescript((SCHEMAS / f"{name}-{version}.sql").read_text())
            if name == "library":
                insert(db, "scan_roots", path=str(media), created_at=UPDATED)
                insert(db, "artists", id=1, name="An artist")
                insert(db, "albums", id=1, title="An album", album_artist_id=1)
                for number, path in enumerate(songs, 1):
                    insert(db, "tracks", id=number, path=path, parent_dir=str(media), filename=Path(path).name,
                           title=f"Song {number}", artist_name="An artist", album_artist_name="An artist",
                           album_title="An album", album_id=1, duration_ms=180_000, file_size=1000 + number,
                           file_mtime=TIME, scanned_at=UPDATED)
                for number, rating in ((1, 80), (2, 55)):
                    insert(db, "user_track_ratings", track_path=songs[number - 1], rating_0_100=rating, updated_at=UPDATED)
                insert(db, "user_track_flags", track_path=songs[2], never_radio=1, no_learn=0, updated_at=UPDATED)
                insert(db, "user_track_flags", track_path=songs[3], never_radio=0, no_learn=1, updated_at=UPDATED)
                insert(db, "app_settings", key="library.view", value="albums", updated_at=UPDATED)
                for key, value in early_settings(version, songs).items() if versions[3] is None else ():
                    insert(db, "app_settings", key=key, value=value, updated_at=UPDATED)
            elif name == "playlists":
                insert(db, "playlists", id=1, name="A playlist", created_at=TIME, updated_at=TIME)
                for ordinal, path in enumerate((songs[0], songs[1], songs[0])):
                    insert(db, "playlist_items", playlist_id=1, ordinal=ordinal, track_path=path, title_snapshot="Song",
                           added_at=TIME, modified_at=TIME)
            elif name == "history":
                for number in range(4):
                    # The first two are still owed to a scrobbler.
                    owed = int(number < 2)
                    insert(db, "listens", id=number + 1, listened_at=TIME + number, title=f"Song {number + 1}",
                           artist="An artist", path=songs[number], duration_ms=180_000,
                           track_json=json.dumps({"path": songs[number], "title": f"Song {number + 1}"}),
                           owed_lastfm=owed, sent_lastfm=0)
                    if owed:
                        insert(db, "listen_deliveries", listen_id=number + 1, destination_id="lastfm", sent=0)
            else:
                tracks = [{"path": path, "title": "Song"} for path in songs[:3]]
                for key, value in (("queue.state", json.dumps({"queueId": "current", "tracks": tracks})),
                                   ("window.size", "large")):
                    insert(db, "settings", key=key, value=value, updated_at=UPDATED)


def expected_counts(versions):
    library, playlists, history, state = versions
    flags = int(library >= 11)
    return {"files": 5, "ratings": 2, "never_radio": flags, "no_learn": flags,
            "playlists": int(playlists is not None), "playlist_places": 3 if playlists else 0,
            "queue_places": 3 if library >= 3 else 0, "listens": 4 if history else 0,
            "waiting_deliveries": 2 if history else 0}


def originals(root):
    """The old databases and everything SQLite may keep beside them, byte for byte."""
    found = {}
    for name in STORES:
        for suffix in ("", "-wal", "-shm", "-journal"):
            path = Path(f"{store(root, name)}{suffix}")
            if path.exists():
                found[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
    return found


def tree(root):
    return sorted(str(path.relative_to(root)) for path in root.rglob("*"))


def fingerprint(root):
    """Every file with its content. Files that locks and readers leave are no content."""
    return {str(path.relative_to(root)): os.readlink(path) if path.is_symlink() else hashlib.sha256(path.read_bytes()).hexdigest()
            for path in root.rglob("*") if (path.is_symlink() or path.is_file()) and not path.name.endswith((".lock", "-shm"))
            and not (path.name.endswith("-wal") and not path.stat().st_size)}


def pairs(root):
    generations = root / "data/generations"
    return sorted(generations.glob("localgen_*/")) if generations.exists() else []


def content(root):
    """What the selected pair holds, without the identities each conversion mints."""
    (pair,) = pairs(root)
    assert (root / "data/generations/selected.cbor").exists()
    result = {}
    with connect(pair / "core.sqlite") as core, connect(pair / "history.sqlite") as history:
        for db in (core, history):
            assert db.execute("PRAGMA quick_check").fetchall() == [("ok",)]
            assert not db.execute("PRAGMA foreign_key_check").fetchall()
        result["records"] = core.execute("SELECT kind,count(*) FROM record GROUP BY kind ORDER BY kind").fetchall()
        result["annotations"] = core.execute("""SELECT k.kind,a.state,count(*) FROM annotation_head h
            JOIN annotation_key k USING(k) JOIN annotation a ON a.rid=h.rid GROUP BY 1,2 ORDER BY 1,2""").fetchall()
        result["places"] = core.execute("""SELECT p.kind,count(*) FROM occurrence o JOIN playlist p USING(playlist_rid)
            WHERE o.current=1 AND p.retired=0 GROUP BY 1 ORDER BY 1""").fetchall()
        result["listens"] = history.execute("SELECT count(*) FROM history_listen").fetchone()
        result["evidence"] = history.execute(
            "SELECT kind,count(*) FROM history_evidence GROUP BY kind ORDER BY kind").fetchall()
    runtime = pair / "bridge-runtime"
    with connect(runtime / "data/library.sqlite") as db:
        result["folders"] = db.execute("SELECT path FROM scan_roots ORDER BY path").fetchall()
    with connect(runtime / "state/state.sqlite") as db:
        result["settings"] = db.execute("SELECT key,value FROM settings ORDER BY key").fetchall()
    with connect(runtime / "state/scrobble-delivery.sqlite") as db:
        result["deliveries"] = db.execute("SELECT count(*),sum(sent) FROM scrobble_delivery").fetchall()
    return result


def decode(data):
    """One record of the pair, in the deterministic CBOR that the stores write."""
    def value(at):
        kind, short = data[at] >> 5, data[at] & 31
        at += 1
        if kind == 7:
            return {20: False, 21: True, 22: None}[short], at
        number = short
        if short >= 24:
            size = 1 << (short - 24)
            number, at = int.from_bytes(data[at:at + size], "big"), at + size
        if kind in (0, 1):
            return (-1 - number if kind else number), at
        if kind in (2, 3):
            raw = data[at:at + number]
            return (raw.decode() if kind == 3 else raw), at + number
        if kind == 6:
            return value(at)
        items = []
        for _ in range(number * (kind - 3)):
            item, at = value(at)
            items.append(item)
        return (items if kind == 4 else dict(zip(items[::2], items[1::2]))), at
    return value(0)[0]


def environment(root, **extra):
    inherited = {key: value for key, value in os.environ.items() if key != "MUZAITEN_STORE_GENERATION"}
    return dict(inherited, MUZAITEN_STATE_ROOT=str(root), **extra)


def call(command, root, *options, expected=0, preload=None, **extra):
    """Runs one upgrade and returns its outcome, or None when a fault ended the process."""
    if preload:
        extra["LD_PRELOAD"] = str(preload)
    result = subprocess.run([command, *options], env=environment(root, **extra), capture_output=True, text=True, timeout=120)
    assert result.returncode in (expected, -9), (options, extra, result.returncode, result.stdout, result.stderr)
    return None if result.returncode == -9 else json.loads(result.stdout.splitlines()[-1])
