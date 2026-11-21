"""Exercise native opening and migration of populated Core schema 12 and 13 pairs."""

from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True, timeout=30).stdout


def snapshot(directory, core_version, *, ignore_catalogue=False):
    snapshot = {}
    for name, version in (("core.sqlite", core_version), ("history.sqlite", 4)):
        path = directory / name
        with closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            assert db.execute("PRAGMA foreign_key_check").fetchall() == []
            installed = {name for name, in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
            playlists = {"playlist", "occurrence", "playlist_history"}
            if name == "core.sqlite":
                assert installed & playlists == (playlists if version == 14 else set())
                assert all(db.execute(f"SELECT * FROM {table}").fetchall() == [] for table in installed & playlists)
            tables = installed - playlists
            if ignore_catalogue:
                tables.discard("ops_catalogue_revision")
            snapshot[name] = {table: sorted(db.execute(f'SELECT * FROM "{table}"'), key=repr) for table in tables}
            if name == "core.sqlite" and ignore_catalogue and version == 14:
                assert db.execute("SELECT * FROM ops_catalogue_revision").fetchall() == [(1, 0)]
        snapshot[f"{name}.accepted"] = path.with_suffix(".sqlite.accepted").read_bytes()
    return snapshot


with TemporaryDirectory(prefix="mzt-catalogue-migration-") as scratch:
    caller = Path(sys.argv[1])
    root = Path(scratch)
    profile, media = root / "profile", root / "media"
    media.mkdir()
    file = media / "rating.flac"
    run("ffmpeg", "-nostdin", "-v", "error", "-f", "lavfi", "-i", "sine=frequency=450:duration=0.2",
        "-metadata", "TITLE=Schema 12 fixture", "-metadata", "ALBUM=Fixture", "-metadata", "ALBUMARTIST=Fixture",
        "-metadata", "TRACKNUMBER=1", "-metadata", "DISCNUMBER=1", file)
    generation = run(caller, "--rating-publication-init", profile, media).splitlines()[-1]
    assert "state 12" in run(caller, "--rating-publication-rate", profile, generation, file, "87")

    directory = profile / "data" / "generations" / generation
    core = directory / "core.sqlite"
    # Reconstruct the schema-13 disk layout with populated scanner, binding,
    # rating and catalogue state and the original accepted witnesses.
    with closing(sqlite3.connect(core)) as db, db:
        for name in ("playlist_history", "occurrence", "playlist"):
            db.execute(f"DROP TABLE {name}")
        db.execute("PRAGMA user_version=13")

    before = snapshot(directory, 13)
    assert before["core.sqlite"]["ops_catalogue_revision"][0][1] > 0
    for table in ("record", "ops_file_placement", "ops_file_capture", "ops_file_slot_assertion",
                  "ops_binding_content", "ops_rating_act", "ops_rating_intent", "ops_rating_publication"):
        assert before["core.sqlite"][table], table
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "13")
    assert core.read_bytes() == held_bytes
    assert snapshot(directory, 13) == before
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 14) == before
    run(caller, "--binding-migration-read", profile, generation, "14")
    assert snapshot(directory, 14) == before
    print("Core 13 to 14 preserved every previous row and both accepted witnesses")

    with closing(sqlite3.connect(core)) as db, db:
        for name in ("playlist_history", "occurrence", "playlist", "ops_catalogue_revision"):
            db.execute(f"DROP TABLE {name}")
        db.execute("PRAGMA user_version=12")
    before = snapshot(directory, 12, ignore_catalogue=True)
    run(caller, "--binding-migration-read", profile, generation, "12")
    assert snapshot(directory, 12, ignore_catalogue=True) == before
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 14, ignore_catalogue=True) == before
    print("Core 12 upgrade preserved every previous row and both accepted witnesses")
