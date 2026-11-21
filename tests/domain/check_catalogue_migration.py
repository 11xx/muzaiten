"""Exercise native opening and migration of a populated Core schema 12 pair."""

from contextlib import closing
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True, timeout=30).stdout


def snapshot(directory, core_version):
    snapshot = {}
    for name, version in (("core.sqlite", core_version), ("history.sqlite", 4)):
        path = directory / name
        with closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            assert db.execute("PRAGMA foreign_key_check").fetchall() == []
            tables = tuple(name for (name,) in db.execute(
                "SELECT name FROM sqlite_master WHERE type='table' AND name!='ops_catalogue_revision'"
            ))
            snapshot[name] = {table: sorted(db.execute(f'SELECT * FROM "{table}"'), key=repr) for table in tables}
            if name == "core.sqlite" and version == 13:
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
    # All existing table definitions and records belong to schema 12. Remove
    # the sole schema-13 table to reconstruct the previous on-disk layout.
    with closing(sqlite3.connect(core)) as db, db:
        db.execute("DROP TABLE ops_catalogue_revision")
        db.execute("PRAGMA user_version=12")

    before = snapshot(directory, 12)
    for table in ("record", "ops_file_placement", "ops_file_capture", "ops_file_slot_assertion",
                  "ops_binding_content", "ops_rating_act", "ops_rating_intent", "ops_rating_publication"):
        assert before["core.sqlite"][table], table
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "12")
    assert core.read_bytes() == held_bytes
    assert snapshot(directory, 12) == before
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 13) == before
    run(caller, "--binding-migration-read", profile, generation, "13")
    assert snapshot(directory, 13) == before
    print("Core 12 to 13 preserved every previous row and both accepted witnesses")
