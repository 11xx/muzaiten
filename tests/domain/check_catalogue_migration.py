"""Exercise native opening and migration of populated Core schemas 12 through 17 pairs."""

from contextlib import closing
from hashlib import sha256
from pathlib import Path
import json
import os
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory


def run(*args):
    return subprocess.run(args, check=True, capture_output=True, text=True, timeout=30).stdout


MPD_TABLES = {"mpd_import_batches", "mpd_import_tracks", "mpd_catalogues"}


PORTABLE_TABLES = ("ops_portable_proposal_record", "ops_portable_proposal", "ops_portable_order",
                   "ops_portable_import", "ops_portable_inert", "ops_portable_occurrence_owner", "ops_portable_meaning")


PROVENANCE_TABLES = ("ops_portable_extension_source", "ops_portable_scope", "ops_portable_listing_key",
                     "ops_portable_proposal_segment")


FILE_SUMMARY_PENDING_TRIGGERS = (
    "ops_file_summary_pending_capture_ins",
    "ops_file_summary_pending_capture_upd",
    "ops_file_summary_pending_capture_del",
    "ops_file_summary_pending_summary_ins",
    "ops_file_summary_pending_summary_upd",
    "ops_file_summary_pending_summary_del",
)


def drop_v31_file_summary_pending(db):
    db.execute("DROP TABLE IF EXISTS ops_retired_listing_owner")
    for index in ("ops_track_owner_release", "occurrence_recording", "occurrence_bound",
                  "ops_rating_act_recording",
                  "ops_binding_restore_target", "ops_binding_restore_recording"):
        db.execute(f"DROP INDEX IF EXISTS {index}")
    db.execute("DROP TABLE IF EXISTS ops_observation_identity_conversion")
    db.execute("DROP TABLE IF EXISTS ops_observation_identity_v29_retired")
    db.execute("DROP TABLE IF EXISTS ops_artwork_index")
    for name in FILE_SUMMARY_PENDING_TRIGGERS:
        db.execute(f"DROP TRIGGER IF EXISTS {name}")
    db.execute("DROP TABLE IF EXISTS ops_file_summary_pending")


def restore_v29_observation_table(db):
    drop_v31_file_summary_pending(db)
    db.execute("DROP TABLE IF EXISTS ops_local_credit_artist")
    db.execute("DROP TABLE IF EXISTS ops_observation_identity_v29")
    db.execute("DROP TABLE IF EXISTS ops_observation_identity")
    db.execute("""CREATE TABLE ops_observation_identity(
        extension TEXT NOT NULL COLLATE BINARY,
        account TEXT NOT NULL COLLATE BINARY,
        service TEXT NOT NULL COLLATE BINARY,
        item TEXT NOT NULL COLLATE BINARY,
        opaque_key TEXT NOT NULL COLLATE BINARY,
        subject_kind INTEGER NOT NULL,
        record_kind TEXT NOT NULL COLLATE BINARY,
        public_id TEXT NOT NULL COLLATE BINARY UNIQUE REFERENCES identity(public_id),
        PRIMARY KEY(extension,account,service,item,opaque_key,subject_kind,record_kind)
    ) WITHOUT ROWID""")


def strip_portable(db):
    restore_v29_observation_table(db)
    db.execute("DROP TABLE IF EXISTS ops_file_summary")
    db.execute("DROP TABLE IF EXISTS ops_chromaprint_band")
    db.execute("DROP TABLE IF EXISTS ops_chromaprint_index")
    db.execute("DROP TABLE IF EXISTS ops_adhoc_content")
    for name in ("ops_binding_content_work", "ops_binding_content_match_policy", "ops_binding_audio_proof"):
        db.execute(f"DROP TABLE IF EXISTS {name}")
    db.execute("DROP TABLE IF EXISTS ops_adhoc_file")
    db.execute("DROP TABLE IF EXISTS ops_file_locator")
    db.execute("DROP INDEX IF EXISTS ops_pair_event_state")
    db.execute("DROP TABLE IF EXISTS ops_queue_occurrence_hint")
    db.execute("DROP TABLE IF EXISTS ops_genre_settings")
    db.execute("DROP INDEX IF EXISTS ops_portable_private_origin")
    db.execute("DROP TABLE IF EXISTS ops_portable_proposal_carrier")
    for name in PROVENANCE_TABLES:
        db.execute(f"DROP TABLE IF EXISTS {name}")
    for name in PORTABLE_TABLES:
        db.execute(f"DROP TABLE {name}")


def strip_mpd(db, *, portable=True):
    if portable:
        strip_portable(db)
    db.execute("DROP VIEW published_mpd_catalogue")
    for name in ("mpd_catalogues", "mpd_import_tracks", "mpd_import_batches"):
        db.execute(f"DROP TABLE {name}")


def snapshot(directory, core_version, *, history_version=9, ignore_catalogue=False, include_playlists=False):
    snapshot = {}
    for name, version in (("core.sqlite", core_version), ("history.sqlite", history_version)):
        path = directory / name
        with closing(sqlite3.connect(f"{path.as_uri()}?mode=ro", uri=True)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            assert db.execute("PRAGMA foreign_key_check").fetchall() == []
            installed = {name for name, in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
            playlists = {"playlist", "occurrence", "playlist_history"}
            if name == "core.sqlite":
                assert installed & playlists == (playlists if version >= 14 else set())
                assert ("ops_queue_doc" in installed) == (version >= 15)
                if version >= 15:
                    assert db.execute("SELECT * FROM ops_queue_doc").fetchall() == []
                if not include_playlists:
                    assert all(db.execute(f"SELECT * FROM {table}").fetchall() == [] for table in installed & playlists)
                assert installed & MPD_TABLES == (MPD_TABLES if version >= 16 else set())
                if version >= 16:
                    assert all(db.execute(f"SELECT * FROM {table}").fetchall() == [] for table in MPD_TABLES)
                assert installed & set(PORTABLE_TABLES) == (set(PORTABLE_TABLES) if version >= 17 else set())
                if version >= 17:
                    assert all(db.execute(f"SELECT * FROM {table}").fetchall() == [] for table in PORTABLE_TABLES)
            if name == "history.sqlite":
                assert bool(db.execute("SELECT 1 FROM sqlite_master WHERE name='history_timeline_recent'").fetchone()) == (version >= 6)
            if name == "core.sqlite":
                assert installed & set(PROVENANCE_TABLES) == (set(PROVENANCE_TABLES) if version >= 18 else set())
                assert ("ops_portable_proposal_carrier" in installed) == (version >= 19)
                assert ("ops_genre_settings" in installed) == (version >= 20)
                if version >= 20:
                    assert db.execute("SELECT * FROM ops_genre_settings").fetchall() == []
                assert ("ops_queue_occurrence_hint" in installed) == (version >= 21)
                if version >= 21:
                    assert db.execute("SELECT * FROM ops_queue_occurrence_hint").fetchall() == []
                assert bool(db.execute("SELECT 1 FROM sqlite_master WHERE type='index' AND name='ops_pair_event_state'").fetchone()) == (version >= 22)
                assert ("ops_file_locator" in installed) == (version >= 23)
                assert ("ops_adhoc_file" in installed) == (version >= 24)
                if version >= 24:
                    assert db.execute("SELECT * FROM ops_adhoc_file").fetchall() == []
                assert ("ops_binding_audio_proof" in installed) == (version >= 25)
                assert ("ops_binding_content_match_policy" in installed) == (version >= 25)
                assert ("ops_binding_content_work" in installed) == (version >= 25)
                if version >= 25:
                    for table in ("ops_binding_audio_proof", "ops_binding_content_match_policy", "ops_binding_content_work"):
                        assert db.execute(f"SELECT * FROM {table}").fetchall() == []
                assert ("ops_adhoc_content" in installed) == (version >= 26)
                if version >= 26:
                    assert db.execute("SELECT * FROM ops_adhoc_content").fetchall() == []
                assert ("ops_chromaprint_index" in installed) == (version >= 27)
                assert ("ops_chromaprint_band" in installed) == (version >= 27)
                if version >= 27:
                    assert db.execute("SELECT * FROM ops_chromaprint_index").fetchall() == []
                    assert db.execute("SELECT * FROM ops_chromaprint_band").fetchall() == []
                assert ("ops_file_summary" in installed) == (version >= 28)
                if version >= 28:
                    assert db.execute("SELECT * FROM ops_file_summary").fetchall() == []
                assert ("ops_local_credit_artist" in installed) == (version >= 30)
                assert ("ops_observation_identity_v29" in installed) == (version >= 30)
                if version >= 30:
                    assert db.execute("SELECT * FROM ops_local_credit_artist").fetchall() == []
                assert ("ops_file_summary_pending" in installed) == (version >= 31)
                triggers = {name for name, in db.execute("SELECT name FROM sqlite_master WHERE type='trigger'")}
                assert (set(FILE_SUMMARY_PENDING_TRIGGERS).issubset(triggers)) == (version >= 31)
                assert ("ops_artwork_index" in installed) == (version >= 33)
                assert ("ops_observation_identity_v29_retired" in installed) == (version >= 34)
                assert ("ops_retired_listing_owner" in installed) == (version >= 34)
                assert ("ops_observation_identity_conversion" in installed) == (version >= 34)
                if version >= 34:
                    assert db.execute("SELECT * FROM ops_observation_identity_v29_retired").fetchall() == []
                    assert db.execute("SELECT * FROM ops_retired_listing_owner").fetchall() == []
                    assert db.execute("SELECT * FROM ops_observation_identity_conversion").fetchall() == []
            tables = installed - {"ops_queue_doc", "ops_queue_occurrence_hint", "ops_file_locator", "ops_adhoc_file",
                                  "ops_adhoc_content", "ops_chromaprint_index", "ops_chromaprint_band", "ops_file_summary",
                                  "ops_file_summary_pending", "ops_artwork_index",
                                  "ops_local_credit_artist", "ops_observation_identity_v29",
                                  "ops_observation_identity_v29_retired", "ops_retired_listing_owner", "ops_observation_identity_conversion",
                                  "ops_binding_audio_proof", "ops_binding_content_match_policy", "ops_binding_content_work",
                                  "history_timeline", "history_recovery_occurrence", "history_count_edit_origin",
                                  "ops_portable_proposal_carrier", "ops_genre_settings"} - MPD_TABLES - set(PORTABLE_TABLES + PROVENANCE_TABLES)
            if name == "core.sqlite" and version >= 30:
                tables.discard("ops_observation_identity")
            if not include_playlists:
                tables -= playlists
            if ignore_catalogue:
                tables.discard("ops_catalogue_revision")
            snapshot[name] = {table: sorted(db.execute(f'SELECT * FROM "{table}"'), key=repr) for table in tables}
            if name == "core.sqlite" and version >= 30:
                snapshot[name]["ops_observation_identity"] = sorted(
                    db.execute('SELECT * FROM "ops_observation_identity_v29"'), key=repr)
            if name == "core.sqlite" and ignore_catalogue and version >= 15:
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
        strip_mpd(db)
        for name in ("ops_queue_doc", "playlist_history", "occurrence", "playlist"):
            db.execute(f"DROP TABLE IF EXISTS {name}")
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
    assert snapshot(directory, 35) == before
    run(caller, "--binding-migration-read", profile, generation, "35")
    assert snapshot(directory, 35) == before
    print("Core 13 to 35 preserved every previous row and both accepted witnesses")

    with closing(sqlite3.connect(core)) as db, db:
        strip_mpd(db)
        for name in ("ops_queue_doc", "playlist_history", "occurrence", "playlist", "ops_catalogue_revision"):
            db.execute(f"DROP TABLE {name}")
        db.execute("PRAGMA user_version=12")
    before = snapshot(directory, 12, ignore_catalogue=True)
    run(caller, "--binding-migration-read", profile, generation, "12")
    assert snapshot(directory, 12, ignore_catalogue=True) == before
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, ignore_catalogue=True) == before
    print("Core 12 upgrade preserved every previous row and both accepted witnesses")

    # A native writer seeds a valid draft-4 header, occurrence and history.
    # Strip the schema-15 and schema-16 additions, then compare every held row and
    # both witnesses across read-only opening and native writer migration.
    run(sys.argv[2], "--seed-playlist", profile, generation)
    with closing(sqlite3.connect(core)) as db, db:
        strip_mpd(db)
        db.execute("DROP TABLE ops_queue_doc")
        db.execute("PRAGMA user_version=14")
    before = snapshot(directory, 14, include_playlists=True)
    for table in ("playlist", "occurrence", "playlist_history", "ops_rating_act", "ops_binding_content",
                  "ops_file_capture", "ops_catalogue_revision"):
        assert before["core.sqlite"][table], table
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "14")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    print("Core 14 to 35 preserved every previous row and both accepted witnesses")

    with closing(sqlite3.connect(core)) as db, db:
        strip_mpd(db)
        db.execute("PRAGMA user_version=15")
    before = snapshot(directory, 15, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "15")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    print("Core 15 to 35 added an empty MPD catalogue and preserved rows and accepted witnesses")

    with closing(sqlite3.connect(core)) as db, db:
        strip_portable(db)
        db.execute("PRAGMA user_version=16")
    with closing(sqlite3.connect(directory / "history.sqlite")) as db, db:
        db.execute("DROP TABLE history_count_edit_origin")
        db.execute("DROP INDEX history_lineage_listener")
        db.execute("DROP INDEX history_link_target")
        db.execute("DROP TRIGGER history_timeline_native")
        db.execute("DROP TABLE history_timeline")
        db.execute("DROP TABLE history_recovery_occurrence")
        db.execute("CREATE INDEX history_count_subject ON history_assertion_key(kind,second,third,first)")
        db.execute("PRAGMA user_version=5")
    before = snapshot(directory, 16, history_version=5, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "16")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    print("Core 16 / History 5 upgrade added interchange tables and a timeline index, preserving rows and witnesses")

    # Schema 23 -> 35 upgrade preserves every previous row and accepted witnesses.
    with closing(sqlite3.connect(core)) as db, db:
        restore_v29_observation_table(db)
        for table in ("ops_file_summary", "ops_chromaprint_band", "ops_chromaprint_index", "ops_adhoc_content",
                      "ops_binding_content_work", "ops_binding_content_match_policy",
                      "ops_binding_audio_proof", "ops_adhoc_file"):
            db.execute(f"DROP TABLE IF EXISTS {table}")
        db.execute("PRAGMA user_version=23")
    before = snapshot(directory, 23, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "23")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    print("Core 23 to 35 preserved every previous row and both accepted witnesses")

    # Schema 27 -> 35 upgrade preserves every previous row and accepted witnesses.
    with closing(sqlite3.connect(core)) as db, db:
        restore_v29_observation_table(db)
        db.execute("DROP TABLE IF EXISTS ops_file_summary")
        db.execute("PRAGMA user_version=27")
    before = snapshot(directory, 27, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "27")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    print("Core 27 to 35 preserved every previous row and both accepted witnesses")

    # Schema 28 -> 35 upgrade drops and recreates ops_file_summary with radio columns while preserving all other rows.
    with closing(sqlite3.connect(core)) as db, db:
        restore_v29_observation_table(db)
        db.execute("DROP TABLE IF EXISTS ops_file_summary")
        db.execute("""CREATE TABLE ops_file_summary(
        file_rid INTEGER PRIMARY KEY REFERENCES ops_file_capture(file_rid) ON DELETE CASCADE,
        version INTEGER NOT NULL CHECK(version>0),
        title TEXT NOT NULL,
        artist_name TEXT NOT NULL,
        album_artist_name TEXT NOT NULL,
        album_title TEXT NOT NULL,
        title_sort TEXT NOT NULL,
        artist_sort TEXT NOT NULL,
        album_artist_sort TEXT NOT NULL,
        album_sort TEXT NOT NULL,
        date TEXT NOT NULL,
        original_date TEXT NOT NULL,
        track_number INTEGER NOT NULL,
        disc_number INTEGER NOT NULL,
        duration_ms INTEGER NOT NULL,
        sample_rate_hz INTEGER NOT NULL,
        bitrate_kbps INTEGER NOT NULL,
        channels INTEGER NOT NULL,
        bit_depth INTEGER NOT NULL,
        codec TEXT NOT NULL,
        file_rating INTEGER NOT NULL
    )""")
        db.execute("PRAGMA user_version=28")
    before = snapshot(directory, 28, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "28")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    with closing(sqlite3.connect(f"{core.as_uri()}?mode=ro", uri=True)) as db:
        cols = {row[1] for row in db.execute("PRAGMA table_info(ops_file_summary)")}
        assert {"genres", "media_tags", "mb_recording_id", "mb_release_group_id"}.issubset(cols), cols
    print("Core 28 to 35 rebuilt ops_file_summary with radio columns and preserved rows and witnesses")

    # Schema 29 -> 35 upgrade migrates observation identity, retains v29 rows, and creates retirement/conversion/local-credit tables.
    with closing(sqlite3.connect(core)) as db, db:
        restore_v29_observation_table(db)
        db.execute("PRAGMA user_version=29")
    before = snapshot(directory, 29, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "29")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    with closing(sqlite3.connect(f"{core.as_uri()}?mode=ro", uri=True)) as db:
        obs_cols = {row[1] for row in db.execute("PRAGMA table_info(ops_observation_identity)")}
        assert {"scope", "extension", "account", "service", "item", "opaque_key", "record_kind", "public_id"} == obs_cols, obs_cols
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='index' AND name='ops_observation_by_id'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_local_credit_artist'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_v29_retired'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_retired_listing_owner'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_conversion'").fetchone()
    print("Core 29 to 35 migrated observation coordinates and preserved rows and witnesses")

    # Schema 30 -> 35 upgrade installs ops_file_summary_pending + triggers, ops_artwork_index, and v34 conversion tables.
    with closing(sqlite3.connect(core)) as db, db:
        drop_v31_file_summary_pending(db)
        db.execute("PRAGMA user_version=30")
    before = snapshot(directory, 30, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "30")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    with closing(sqlite3.connect(f"{core.as_uri()}?mode=ro", uri=True)) as db:
        capture_count = db.execute("SELECT count(*) FROM ops_file_capture").fetchone()[0]
        pending_count = db.execute("SELECT count(*) FROM ops_file_summary_pending").fetchone()[0]
        assert pending_count == capture_count and pending_count > 0, (pending_count, capture_count)
    print("Core 30 to 35 installed ops_file_summary_pending, ops_artwork_index, and v34 conversion tables")

    # Schema 33 -> 35 upgrade creates ops_observation_identity_v29_retired and ops_observation_identity_conversion.
    with closing(sqlite3.connect(core)) as db, db:
        db.execute("DROP TABLE IF EXISTS ops_retired_listing_owner")
        for index in ("ops_track_owner_release", "occurrence_recording", "occurrence_bound",
                      "ops_rating_act_recording",
                      "ops_binding_restore_target", "ops_binding_restore_recording"):
            db.execute(f"DROP INDEX IF EXISTS {index}")
        db.execute("DROP TABLE IF EXISTS ops_observation_identity_conversion")
        db.execute("DROP TABLE IF EXISTS ops_observation_identity_v29_retired")
        db.execute("PRAGMA user_version=33")
    before = snapshot(directory, 33, include_playlists=True)
    held_bytes = core.read_bytes()
    run(caller, "--binding-migration-read", profile, generation, "33")
    assert core.read_bytes() == held_bytes
    run(caller, "--rating-publication-stamp", profile, generation)
    assert snapshot(directory, 35, include_playlists=True) == before
    with closing(sqlite3.connect(f"{core.as_uri()}?mode=ro", uri=True)) as db:
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_v29_retired'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_retired_listing_owner'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE type='table' AND name='ops_observation_identity_conversion'").fetchone()
    print("Core 33 to 35 created v29 retirement and conversion state tables, preserving rows and witnesses")

    # Offline selected search reads the existing profile before any writer upgrades it.
    library = profile / "data" / "library.sqlite"
    with closing(sqlite3.connect(library)) as db, db:
        db.execute("DROP VIEW visible_mpd_tracks")
        strip_mpd(db, portable=False)
        db.execute("DELETE FROM schema_migrations WHERE version=20")
        assert db.execute("SELECT max(version) FROM schema_migrations").fetchone() == (19,)
    before = sha256(library.read_bytes()).digest()
    search = subprocess.run([sys.argv[3], "search", "--cache-info"], capture_output=True, text=True,
                            env=os.environ | {"MUZAITEN_STATE_ROOT": str(profile),
                                              "MUZAITEN_STORE_GENERATION": generation}, timeout=30)
    assert search.returncode == 0, search.stderr
    assert json.loads(search.stdout)["track_count"] > 0
    assert sha256(library.read_bytes()).digest() == before
    with closing(sqlite3.connect(f"{library.as_uri()}?mode=ro", uri=True)) as db:
        assert db.execute("SELECT max(version) FROM schema_migrations").fetchone() == (19,)
