"""Upgrade a witnessed pair while keeping its facts, receipts and source index.

A refused schema commit must leave the original Core readable with schema 7.
"""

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

fixtures = Path(__file__).resolve().parent / "fixtures"
metadata = json.loads((fixtures / "pair-r5-v7.json").read_text())
placement, sources, paired = sys.argv[1:4]


def run(args, *, expected=None, env=None):
    result = subprocess.run(args, text=True, capture_output=True, timeout=25, env=os.environ | (env or {}))
    if expected:
        assert result.returncode == 1 and expected in result.stderr and not result.stdout, result
    else:
        assert result.returncode == 0, result
    return result.stdout.strip()


def state(directory, core_version, history_version=9):
    result = {}
    for store, version in (("core.sqlite", core_version), ("history.sqlite", history_version)):
        file = directory / store
        with closing(sqlite3.connect(file.as_uri() + "?mode=ro", uri=True)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            assert not db.execute("PRAGMA foreign_key_check").fetchall()
            names = {name for (name,) in db.execute("SELECT name FROM sqlite_master WHERE type='table'")}
            added = {"ops_file_root", "ops_file_placement"}
            added |= {"ops_file_capture", "ops_file_failure", "ops_file_scan_result"}
            added |= {"ops_file_root_unavailable", "ops_file_slot_assertion"}
            added |= {"ops_rating_act", "ops_rating_intent", "ops_rating_publication", "playlist", "occurrence", "playlist_history", "ops_queue_doc"}
            added |= {"mpd_import_batches", "mpd_import_tracks", "mpd_catalogues"}
            added |= {"ops_portable_import", "ops_portable_order", "ops_portable_proposal",
                      "ops_portable_proposal_record", "ops_portable_inert", "ops_portable_occurrence_owner",
                      "ops_portable_meaning", "ops_genre_settings", "ops_queue_occurrence_hint", "ops_adhoc_file",
                      "ops_adhoc_content", "ops_chromaprint_index", "ops_chromaprint_band", "ops_file_summary",
                      "ops_file_summary_pending", "ops_local_credit_artist", "ops_artwork_index",
                      "ops_observation_identity_v29_retired", "ops_retired_listing_owner", "ops_observation_identity_conversion"}
            assert names & added == (added if version == 34 else set())
            if version == 34:
                assert all(db.execute(f'SELECT count(*) FROM "{name}"').fetchone() == (0,) for name in added)
                assert "ops_observation_identity_v29" in names
            if store == "history.sqlite":
                assert ("history_runtime" in names) == (version >= 5)
                if version >= 5:
                    assert db.execute("SELECT count(*) FROM history_runtime").fetchone() == (0,)
                assert bool(db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'").fetchone())
                assert bool(db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()) == (3 <= version < 9)
            binding = {name for name in names if name.startswith("ops_binding_")}
            if store == "core.sqlite" and version == 34:
                assert db.execute("SELECT count(*) FROM ops_binding_installation").fetchone() == (1,)
                assert all(db.execute(f'SELECT count(*) FROM "{name}"').fetchone() == (0,)
                           for name in binding - {"ops_binding_installation"})
            skip = added | binding | {"ops_catalogue_revision", "ops_file_locator", "history_runtime",
                                      "history_timeline", "history_recovery_occurrence", "history_count_edit_origin",
                                      "ops_portable_scope", "ops_portable_extension_source", "ops_portable_listing_key",
                                      "ops_portable_proposal_segment", "ops_portable_proposal_carrier",
                                      "ops_observation_identity_v29"}
            if store == "core.sqlite" and version == 34:
                skip |= {"ops_observation_identity"}
            result[store] = {name: sorted(db.execute(f'SELECT * FROM "{name}"').fetchall(), key=repr)
                             for name in names - skip}
            if store == "core.sqlite" and version == 34:
                v29_rows = sorted(db.execute('SELECT * FROM "ops_observation_identity_v29"').fetchall(), key=repr)
                result[store]["ops_observation_identity"] = v29_rows
                active_rows = sorted(db.execute('SELECT scope,extension,account,service,item,opaque_key,record_kind,public_id FROM "ops_observation_identity"').fetchall(), key=repr)
                expected_active = sorted(
                    ((1, ext, acct, svc, item, key, rk, pid) for (ext, acct, svc, item, key, _sk, rk, pid) in v29_rows),
                    key=repr,
                )
                assert active_rows == expected_active
        result[store]["witness"] = file.with_name(f"{store}.accepted").read_bytes()
    return result


def upgrade(root, label, info):
    generation = info["generation"]
    directory = root / "data" / "generations" / generation
    directory.mkdir(parents=True, mode=0o700)
    for store, witness in info["witnesses"].items():
        raw = gzip.decompress((fixtures / f"{store}.r5-v7-{label}.gz").read_bytes())
        assert hashlib.sha256(raw).hexdigest() == info["sha256"][store]
        for target, data in ((directory / store, raw), (directory / f"{store}.accepted", witness.encode())):
            target.write_bytes(data)
            target.chmod(0o600)

    before = state(directory, 7, history_version=4)
    core = before["core.sqlite"]
    assert len(core["ops_observation_identity"]) == info["mapping_rows"]
    assert core["ops_command"] and core["principal_trust"] and core["record"]
    assert bool(core["ops_source_group"]) == (label == "sources")
    file = directory / "core.sqlite"
    original = file.read_bytes()
    run([placement, root, generation, "snapshot", "/synthetic/old"], expected="require a Core schema upgrade")
    run([placement, root, generation, "open"], expected="not authorized",
        env={"MZT_TEST_DENY_PLACEMENT_MIGRATION": "1"})
    # The paired opener upgrades History before it attempts the gated Core migration.
    assert state(directory, 7) == before and file.read_bytes() == original
    run([sources, "--reopen", root, generation, *info["recordings"]])
    assert state(directory, 34) == before
    run([sources, "--reopen", root, generation, *info["recordings"]])
    assert state(directory, 34) == before
    command, frontier = ("trust-index-fixture", 1) if label == "sources" else ("old-grant", 2)
    actor = "origin_00000000000000000000000005"
    assert run([paired, root, generation, "trust", command, actor, "grant"]).splitlines()[0] == f"core {frontier} 1"
    assert state(directory, 34) == before
    if label == "sources":
        baseline = run([paired, root, generation, "read"]).splitlines()[0]
        assert baseline == "cut 2 1 2 2 2 0 1"
        media = root / "private music"
        media.mkdir()
        (media / "placement.wav").touch()
        scan = json.loads(run([placement, root, generation, "scan", media, "private-only"]))
        assert scan["positives"] == 1 and scan["sourceWrites"] == 0
        assert run([paired, root, generation, "read"]).splitlines()[0] == baseline
        run([sources, "--reopen", root, generation, *info["recordings"]])


with TemporaryDirectory(prefix="mzt-placement-migration-") as scratch:
    for label, entry in metadata.items():
        upgrade(Path(scratch) / label, label, entry)
    print("Witnessed Core 7 pairs preserve held facts, private mappings, trust, frontiers, receipts and sources")
