"""Open witnessed, populated Core 6 pairs with the native Core writer."""

from contextlib import closing
import gzip
import hashlib
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_paired as paired
from check_core import release
from check_reader import link, row
from check_structure import identity


fixtures = Path(__file__).resolve().parent / "fixtures"
metadata = json.loads((fixtures / "pair-r5-v6.json").read_text())
caller, paired.paired = map(Path, sys.argv[1:3])


def fixture(root, label):
    info = metadata[label]
    directory = root / "data" / "generations" / info["generation"]
    directory.mkdir(parents=True, mode=0o700)
    for store, witness in info["witnesses"].items():
        raw = gzip.decompress((fixtures / f"{store}.r5-v6-{label}.gz").read_bytes())
        assert hashlib.sha256(raw).hexdigest() == info["sha256"][store]
        for target, data in ((directory / store, raw), (directory / f"{store}.accepted", witness.encode())):
            target.write_bytes(data)
            target.chmod(0o600)
    return directory, info


def inspect(root, info, mode, *, error=None, **env):
    result = subprocess.run([caller, mode, root, info["generation"], *info["recordings"]],
                            capture_output=True, text=True, env=os.environ | env, timeout=25)
    if error:
        assert result.returncode == 1 and error in result.stderr, result
    else:
        assert result.returncode == 0, result


def state(directory, versions):
    result = {}
    for store, version in zip(("core.sqlite", "history.sqlite"), versions):
        with closing(sqlite3.connect(f"{(directory / store).as_uri()}?mode=ro", uri=True)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            assert db.execute("PRAGMA foreign_key_check").fetchall() == []
            if version == 34:
                for table in ("ops_rating_act", "ops_rating_intent", "ops_rating_publication",
                              "ops_genre_settings", "ops_queue_occurrence_hint", "ops_adhoc_file",
                              "ops_adhoc_content", "ops_chromaprint_index", "ops_chromaprint_band", "ops_file_summary",
                              "ops_file_summary_pending", "ops_local_credit_artist", "ops_artwork_index",
                              "ops_observation_identity_v29_retired", "ops_retired_listing_owner", "ops_observation_identity_conversion"):
                    assert db.execute(f"SELECT count(*) FROM {table}").fetchone() == (0,)
            tables = db.execute("SELECT name FROM sqlite_master WHERE type='table' AND name!='ops_source_group' "
                                "AND name NOT GLOB 'ops_file_*' AND name NOT GLOB 'ops_binding_*' AND name NOT GLOB 'history_count_*' AND name NOT GLOB 'history_timeline*' AND name NOT IN ('history_runtime','history_recovery_occurrence') "
                                "AND name NOT GLOB 'ops_rating_*' AND name NOT GLOB 'ops_portable_*' AND name NOT GLOB 'mpd_*' AND name NOT IN ('ops_catalogue_revision','ops_genre_settings','playlist','occurrence','playlist_history','ops_queue_doc','ops_queue_occurrence_hint','ops_adhoc_file','ops_adhoc_content','ops_chromaprint_index','ops_chromaprint_band','ops_local_credit_artist','ops_observation_identity_v29','ops_observation_identity_v29_retired','ops_retired_listing_owner','ops_observation_identity_conversion','ops_artwork_index')")
            result[store] = {name: sorted(db.execute(f'SELECT * FROM "{name}"').fetchall(), key=repr)
                             for (name,) in tables
                             if not (store == "core.sqlite" and version == 34 and name == "ops_observation_identity")}
            if store == "core.sqlite" and version == 34:
                v29_rows = sorted(db.execute('SELECT * FROM "ops_observation_identity_v29"').fetchall(), key=repr)
                result[store]["ops_observation_identity"] = v29_rows
                active_rows = sorted(db.execute('SELECT scope,extension,account,service,item,opaque_key,record_kind,public_id FROM "ops_observation_identity"').fetchall(), key=repr)
                expected_active = sorted(
                    ((1, ext, acct, svc, item, key, rk, pid) for (ext, acct, svc, item, key, _sk, rk, pid) in v29_rows),
                    key=repr,
                )
                assert active_rows == expected_active
        result[store]["witness"] = (directory / f"{store}.accepted").read_bytes()
    return result


def migrate(root, label):
    directory, info = fixture(root, label)
    before = state(directory, (6, 2))
    assert len(before["core.sqlite"]["ops_observation_identity"]) == info["mapping_rows"]
    core = directory / "core.sqlite"
    if label == "sources":
        original = core.read_bytes()
        inspect(root, info, "--migrate", error="not authorized", MZT_TEST_DENY_SOURCE_COMMIT="1")
        # History has committed its own schema upgrade before Core attempts
        # the source backfill. Both sets of facts and receipts must survive.
        assert state(directory, (6, 9)) == before
        assert core.read_bytes() == original
        with closing(sqlite3.connect(core)) as db:
            assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_source_group'").fetchone()
    inspect(root, info, "--migrate")
    assert state(directory, (34, 9)) == before
    inspect(root, info, "--reopen")
    assert state(directory, (34, 9)) == before
    with closing(sqlite3.connect(core)) as db:
        assert db.execute("SELECT canonical FROM ops_source_group").fetchall() == (
            [(paired.R,)] if label == "sources" else [])

    if label == "sources":
        pair = paired.Pair(None, None, root, info["generation"])
        assert pair.cut() == "cut 2 1 2 2 2 0 1"
        track, listing, file = (identity(kind, 1) for kind in ("track", "listing", "file"))
        facts = [row("recording"), release(1, 1, title="Edition"),
                 row("listing", service="alpha", key="shared-key", scope="account", instance=""),
                 row("file", locator="file:///synthetic/one.flac"),
                 link(1, track, paired.R, "plays-recording", state="accepted", origin=paired.ACTOR),
                 link(2, listing, track, "listing-of", state="accepted", origin=paired.ACTOR),
                 link(3, file, paired.R, "file-of", state="accepted", origin=paired.ACTOR)]
        assert pair.observe("hold-source-graph", core=facts).splitlines()[0] == "cross 2 2 1 1 1 1"
        assert pair.call("trust", "trust-index-fixture", paired.ACTOR, "grant").splitlines()[0] == "core 1 1"
        with closing(sqlite3.connect(core)) as db, db:
            db.execute("UPDATE ops_source_group SET body=x'80'")
        inspect(root, info, "--reopen", error="Invalid persisted source group")


with TemporaryDirectory(prefix="mzt-source-migration-") as scratch:
    root = Path(scratch)
    migrate(root / "sources", "sources")
    migrate(root / "mapped", "mapped")
    directory, info = fixture(root / "unsafe-partner", "sources")
    with closing(sqlite3.connect(directory / "history.sqlite")) as db:
        db.execute("PRAGMA user_version=99")
        db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    before = (directory / "core.sqlite").read_bytes()
    inspect(root / "unsafe-partner", info, "--migrate", error="Unsupported History schema")
    assert (directory / "core.sqlite").read_bytes() == before
    print("Core 6 migrations preserve records, mappings, receipts and witnesses across rollback and reopen")
