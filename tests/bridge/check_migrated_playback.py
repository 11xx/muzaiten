"""Exercise automatic and reviewed playback through the adopted native runtime."""

from contextlib import closing
from datetime import datetime, timezone
import fcntl
import json
import os
import sqlite3
from pathlib import Path
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from check_cutover import LegacyCutover, prep


def use_real_media(case, *, unproven=False, differing=False):
    media = case.data / "media"
    path = media / "02.mp3"
    stamp = path.stat()
    while int(time.time()) <= int(stamp.st_ctime):
        time.sleep(0.025)
    scanned_at = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
    if unproven:
        # Keep the legacy size and mtime but invalidate automatic ctime ordering.
        while int(time.time()) <= int(datetime.fromisoformat(scanned_at).replace(tzinfo=timezone.utc).timestamp()):
            time.sleep(0.025)
        path.chmod(0o600)
    original = prep.legacy_fixture.track(2)
    with prep.connect(case.library) as db, db:
        # The native scan reads actual metadata. The cut retains a successful legacy row
        # with an independently recorded timestamp and the pre-existing clear revision.
        db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
        db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                   "metadata_scanned=1,duration_ms=? WHERE path=?",
                   (str(path), str(media), stamp.st_size + differing, int(stamp.st_mtime), scanned_at,
                    999999 if differing else None, original))
        if unproven:
            proven = media / "01.flac"
            stat = proven.stat()
            db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                       "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                       (str(proven), str(media), stat.st_size, int(stat.st_mtime), scanned_at,
                        prep.legacy_fixture.track(1)))
        db.execute("UPDATE user_track_flags SET track_path=? WHERE track_path=?", (str(path), original))
    with prep.connect(case.history) as db, db:
        db.execute("UPDATE rating_events SET track_path=? WHERE track_path=?",
                   (path.as_uri(), prep.legacy_fixture.uri(2)))
        db.execute("UPDATE listens SET path=? WHERE id=7", (str(path),))
    with prep.connect(case.data / "playlists.sqlite") as db, db:
        db.execute("UPDATE playlist_items SET track_path=? WHERE track_path=?", (str(path), original))
    with prep.connect(case.state / "state.sqlite") as db, db:
        for key in ("queue.state", "queue.snapshots"):
            (value,) = db.execute("SELECT value FROM settings WHERE key=?", (key,)).fetchone()
            changed = value.replace(original, str(path))
            json.loads(changed)
            db.execute("UPDATE settings SET value=? WHERE key=?", (changed, key))
    return path, stamp


def without_placements(case, prepared):
    """Model an adoption that placed no files and kept native playback witnesses."""
    generation = case.data / "generations" / prepared["generation"]
    with prep.connect(generation / "core.sqlite") as db, db:
        carried = db.execute("""SELECT r.absolute_path||'/'||p.relative_path,i.public_id,c.recording
            FROM ops_file_placement p JOIN ops_file_root r USING(root) JOIN identity i ON i.rid=p.file_rid
            JOIN ops_file_capture c ON c.file_rid=p.file_rid WHERE c.observed_at=0""").fetchall()
        assert carried
        for table in ("ops_file_summary", "ops_binding_scan_recording", "ops_file_capture", "ops_file_placement",
                      "ops_file_root"):
            db.execute(f"DELETE FROM {table}")
    with prep.connect(case.library) as db:
        rows = {path: (int(scanned), duration) for path, scanned, duration in
                db.execute("SELECT path,strftime('%s',scanned_at),duration_ms FROM tracks")}
    with prep.connect(generation / "bridge-runtime/state/.legacy-playback.sqlite") as db, db:
        for path, file, recording in carried:
            stat, (scanned, duration) = Path(path).stat(), rows[path]
            # Only a file unchanged since before the older scan proves itself.
            if stat.st_ctime_ns // 10**9 < scanned:
                db.execute("""INSERT INTO witness(file,recording,path,device,inode,bytes,mtime,mtime_ns,ctime,ctime_ns,
                    duration) VALUES(?,?,?,?,?,?,?,?,?,?,?)""",
                    (file, recording, path, str(stat.st_dev), str(stat.st_ino), stat.st_size,
                     *divmod(stat.st_mtime_ns, 10**9), *divmod(stat.st_ctime_ns, 10**9), duration or 0))


def scan_separately(case, prepared, exercise):
    """Scan as such an adoption did, which gave every file an identity of its own."""
    core = case.data / "generations" / prepared["generation"] / "core.sqlite"
    with prep.connect(core) as db, db:
        assert db.execute("UPDATE principal_trust SET basis='withheld' WHERE basis='predecessor'").rowcount == 1
    exercise(case, "scan")
    with prep.connect(core) as db, db:
        db.execute("UPDATE principal_trust SET basis='predecessor' WHERE basis='withheld'")


def replace_media(path, stamp):
    replacement = path.with_name("replacement.mp3")
    changed = bytearray(path.read_bytes())
    changed[len(changed) // 2] ^= 1
    replacement.write_bytes(changed)
    os.utime(replacement, ns=(stamp.st_atime_ns, stamp.st_mtime_ns))
    replacement.replace(path)
    assert path.stat().st_ino != stamp.st_ino


def replace_with_different_audio(path):
    replacement = path.with_name("different.mp3")
    prep.subprocess.run(
        ["ffmpeg", "-v", "error", "-nostdin", "-y", "-f", "lavfi",
         "-i", "sine=frequency=660:duration=2", "-c:a", "libmp3lame",
         "-metadata", "title=Replacement Recording", str(replacement)],
        check=True,
    )
    replacement.replace(path)


def check_reviewed_relinks(exercise, *, differing):
    with LegacyCutover().fixture() as case:
        path, stamp = use_real_media(case, unproven=True, differing=differing)

        def relink(*args, expected=0, env=None):
            return json.loads(case.run_cli(*case.command, *args, expected=expected, env=env or case.selected()).stdout)

        if not differing:
            for args in (("relink-preview",), ("relink-confirm", "0" * 64)):
                refused = relink(*args, expected=2, env=case.env)
                assert refused["code"] == "Unopened", refused

        prepared = case.prepare("reviewed-relink")
        case.cutover("confirm")
        without_placements(case, prepared)
        scan_separately(case, prepared, exercise)
        exercise(case, "blocked")

        generation = case.data / "generations" / prepared["generation"]
        state = generation / "bridge-runtime/state"
        witness = state / ".legacy-playback.sqlite"
        with prep.connect(witness) as db:
            automatic = db.execute("SELECT * FROM witness").fetchall()
            assert [row[2] for row in automatic] == [str(path.with_name("01.flac"))], automatic
            assert not db.execute("SELECT 1 FROM sqlite_schema WHERE name='reviewed_witness'").fetchall()
        if differing:
            # A profile without a sidecar also supports an explicit review.
            witness.unlink()
        before = prep.fingerprint(case.root)
        opts = ("--include-differing",) if differing else ()
        preview = relink("relink-preview", *opts)
        assert preview["schema"] == "muzaiten-legacy-relink/1", preview
        assert preview == relink("relink-preview", *opts), preview
        assert preview["summary"]["eligible"] == 1, preview
        candidate, = preview["candidates"]
        assert candidate["path"] == str(path), candidate
        assert candidate["playlist_occurrences"] == 1 and candidate["queue_occurrences"] == 3, candidate
        assert candidate["scanner_file"] != candidate["file"], candidate
        assert candidate["mtime_match"], candidate
        digest = preview["review_digest"]
        assert len(digest) == 64 and int(digest, 16), digest
        if differing:
            assert candidate["classification"] == "metadata_differs", candidate
            assert not candidate["bytes_match"] and not candidate["duration_match"], candidate
            compatible = relink("relink-preview", "--compatible-only")
            assert compatible["summary"]["differing_excluded"] == 1 and not compatible["candidates"], compatible
            assert relink("relink-confirm", digest, expected=2)["code"] == "StaleRevision"
        else:
            assert candidate["classification"] == "compatible", candidate
            assert candidate["bytes_match"] and candidate["duration_match"], candidate
            plain = case.run_cli(prep.CTL, "legacy-bridge", "relink-preview", env=case.selected()).stdout
            assert all(value in plain for value in (str(path), "compatible", "Legacy", "Current", digest)), plain
            assert relink("relink-confirm", "0" * 64, expected=2)["code"] == "StaleRevision"
            lock = case.state / "muzaiten.lock"
            with lock.open("w") as owner:
                fcntl.flock(owner, fcntl.LOCK_EX)
                assert relink("relink-confirm", digest, expected=2)["code"] == "Busy"
                assert lock.is_file()
                lock.unlink()
        assert prep.fingerprint(case.root) == before

        if not differing:
            replace_media(path, stamp)
            before = prep.fingerprint(case.root)
            stale = relink("relink-confirm", digest, expected=2)
            assert stale["code"] == "StaleRevision", stale
            assert relink("relink-preview")["summary"]["disk_changed"] == 1
            assert prep.fingerprint(case.root) == before

            exercise(case, "scan")
            before = prep.fingerprint(case.root)
            preview = relink("relink-preview")
            assert prep.fingerprint(case.root) == before
            assert preview["summary"]["eligible"] == 1, preview
            assert preview["review_digest"] != digest, preview
            digest = preview["review_digest"]

        before = prep.fingerprint(case.root)
        confirmed = relink("relink-confirm", digest, *opts)
        assert confirmed["confirmed"] == 1, confirmed
        relative_witness = str(witness.relative_to(case.root))
        after = prep.fingerprint(case.root)
        after.pop(relative_witness)
        before.pop(relative_witness, None)
        # Includes the Core occurrences, recording/alias/annotation tables, scan
        # captures, History listens, and selected generation pointer.
        assert before == after
        assert witness.stat().st_mode & 0o777 == 0o600
        assert not list(state.glob("relink-stage.*"))
        with prep.connect(witness) as db:
            assert db.execute("PRAGMA application_id").fetchone() == (1297763408,)
            if not differing:
                assert db.execute("SELECT * FROM witness").fetchall() == automatic
            else:
                assert not db.execute("SELECT 1 FROM sqlite_schema WHERE name='witness'").fetchall()
            assert db.execute("SELECT file,recording,path,duration,review_digest FROM reviewed_witness").fetchall() == [
                (candidate["file"], candidate["recording"], str(path), candidate["current_duration_ms"], digest)
            ]
        remaining = relink("relink-preview", *opts)
        assert not remaining["candidates"] and remaining["summary"]["already_linked"] == 1, remaining
        before = prep.fingerprint(case.root)
        assert relink("relink-confirm", digest, *opts, expected=2)["code"] == "StaleRevision"
        assert prep.fingerprint(case.root) == before

        if not differing:
            # A witness table using non-canonical column collation (e.g. COLLATE RTRIM)
            # must neither match a trailing-space file ID during playback/reconciliation nor pass relink-confirm.
            valid_witness = witness.read_bytes()
            with prep.connect(witness) as db:
                row = db.execute("SELECT file,recording,path,device,inode,bytes,mtime,mtime_ns,ctime,ctime_ns,duration,"
                                 "reviewed_at,review_digest FROM reviewed_witness").fetchone()
                assert row is not None
            for ddl, params in (
                ("CREATE TABLE witness(file TEXT NOT NULL COLLATE RTRIM,recording TEXT NOT NULL,path TEXT NOT NULL,"
                 "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
                 "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
                 "PRIMARY KEY(file COLLATE BINARY,recording COLLATE BINARY)) WITHOUT ROWID",
                 (row[0] + " ", *row[1:11])),
                ("CREATE TABLE reviewed_witness(file TEXT NOT NULL COLLATE RTRIM,recording TEXT NOT NULL,path TEXT NOT NULL,"
                 "device TEXT NOT NULL,inode TEXT NOT NULL,bytes INTEGER NOT NULL,mtime INTEGER NOT NULL,"
                 "mtime_ns INTEGER NOT NULL,ctime INTEGER NOT NULL,ctime_ns INTEGER NOT NULL,duration INTEGER NOT NULL,"
                 "reviewed_at INTEGER NOT NULL,review_digest TEXT NOT NULL,"
                 "PRIMARY KEY(file COLLATE BINARY,recording COLLATE BINARY)) WITHOUT ROWID",
                 (row[0] + " ", *row[1:])),
            ):
                witness.unlink()
                table = "reviewed_witness" if "reviewed_witness" in ddl else "witness"
                with closing(sqlite3.connect(witness)) as db, db:
                    db.execute("PRAGMA application_id = 1297763408")
                    db.execute(ddl)
                    placeholders = ",".join("?" * len(params))
                    db.execute(f"INSERT INTO {table} VALUES({placeholders})", params)
                witness.chmod(0o600)
                rtrim_bytes = witness.read_bytes()
                exercise(case, "blocked")
                rtrim_preview = relink("relink-preview")
                assert rtrim_preview["summary"]["eligible"] >= 1, rtrim_preview
                refused_relink = relink("relink-confirm", rtrim_preview["review_digest"], expected=2)
                assert refused_relink["code"] == "Refused", refused_relink
                assert "Invalid playback witness database" in refused_relink["error"], refused_relink
                assert witness.read_bytes() == rtrim_bytes
            witness.write_bytes(valid_witness)
            witness.chmod(0o600)

        # Reviewed playback relinks authorize playback without merging recording identities.
        reconcile_reviewed = relink("reconcile-identities")
        if differing:
            assert reconcile_reviewed["checked"] == 0 and reconcile_reviewed["linked"] == 0, reconcile_reviewed
        else:
            # 01.flac was already unified via unmodified adoption witness; 02.mp3 is reviewed-only.
            assert reconcile_reviewed["checked"] == 1 and reconcile_reviewed["linked"] == 0, reconcile_reviewed
        exercise(case, "play", expect_unified=False)
        if not differing:
            # Replacing a file with different audio detaches the scanner recording on re-scan;
            # the adopted occurrence stays blocked until a fresh review confirms the new capture,
            # and confirming --include-differing must NEVER merge the different recording identity.
            replace_with_different_audio(path)
            exercise(case, "scan")
            exercise(case, "blocked")
            refreshed = relink("relink-preview", "--include-differing")
            assert refreshed["summary"]["eligible"] == 1 and refreshed["review_digest"] != digest, refreshed
            assert relink("relink-confirm", refreshed["review_digest"], "--include-differing")["confirmed"] == 1
            reconcile_diff = relink("reconcile-identities")
            assert reconcile_diff["linked"] == 0, reconcile_diff
            exercise(case, "reconcile-reject-replacement")
        exercise(case, "saved", expect_unified=False)


def check_identity_reconciliation(exercise):
    with LegacyCutover().fixture() as case:
        media = case.data / "media"
        flac_path = media / "01.flac"
        mp3_path = media / "02.mp3"
        flac_stamp = flac_path.stat()
        mp3_stamp = mp3_path.stat()
        while int(time.time()) <= int(max(flac_stamp.st_ctime, mp3_stamp.st_ctime)):
            time.sleep(0.025)
        scanned_at = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
        orig_flac = prep.legacy_fixture.track(1)
        orig_mp3 = prep.legacy_fixture.track(2)
        with prep.connect(case.library) as db, db:
            db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
            db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                       "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                       (str(flac_path), str(media), flac_stamp.st_size, int(flac_stamp.st_mtime), scanned_at, orig_flac))
            db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                       "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                       (str(mp3_path), str(media), mp3_stamp.st_size, int(mp3_stamp.st_mtime), scanned_at, orig_mp3))
            db.execute("UPDATE user_track_ratings SET track_path=? WHERE track_path=?", (str(flac_path), orig_flac))
            db.execute("UPDATE user_track_flags SET track_path=? WHERE track_path=?", (str(mp3_path), orig_mp3))
        with prep.connect(case.history) as db, db:
            db.execute("UPDATE rating_events SET track_path=? WHERE track_path=?",
                       (flac_path.as_uri(), prep.legacy_fixture.uri(1)))
            db.execute("UPDATE rating_events SET track_path=? WHERE track_path=?",
                       (mp3_path.as_uri(), prep.legacy_fixture.uri(2)))
            db.execute("UPDATE listens SET path=? WHERE id=7", (str(mp3_path),))
        with prep.connect(case.data / "playlists.sqlite") as db, db:
            db.execute("UPDATE playlist_items SET track_path=? WHERE track_path=?", (str(mp3_path), orig_mp3))
        with prep.connect(case.state / "state.sqlite") as db, db:
            for key in ("queue.state", "queue.snapshots"):
                (value,) = db.execute("SELECT value FROM settings WHERE key=?", (key,)).fetchone()
                changed = value.replace(orig_mp3, str(mp3_path))
                json.loads(changed)
                db.execute("UPDATE settings SET value=? WHERE key=?", (changed, key))

        def cli(*args, expected=0, env=None):
            return json.loads(case.run_cli(*case.command, *args, expected=expected, env=env or case.selected()).stdout)

        refused_legacy = cli("reconcile-identities", expected=2, env=case.env)
        assert refused_legacy["schema"] == "muzaiten-legacy-identity-reconcile/1", refused_legacy
        assert refused_legacy["code"] == "Unopened", refused_legacy

        prepared = case.prepare("identity-reconcile")
        case.cutover("confirm")
        without_placements(case, prepared)
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        saved_witness = witness.read_bytes()
        # Scan without the witness file first so reconciliation can be exercised explicitly via CLI.
        witness.unlink()
        scan_separately(case, prepared, exercise)
        exercise(case, "blocked")
        witness.write_bytes(saved_witness)
        witness.chmod(0o600)

        first = cli("reconcile-identities")
        assert first == {
            "schema": "muzaiten-legacy-identity-reconcile/1",
            "checked": 2,
            "matched": 2,
            "already_linked": 0,
            "linked": 2,
            "skipped": 0,
        }, first

        core_db = generation / "core.sqlite"
        with prep.connect(core_db) as db:
            (frontier_after_first,) = db.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()

        second = cli("reconcile-identities")
        assert second == {
            "schema": "muzaiten-legacy-identity-reconcile/1",
            "checked": 2,
            "matched": 2,
            "already_linked": 2,
            "linked": 0,
            "skipped": 0,
        }, second
        with prep.connect(core_db) as db:
            (frontier_after_second,) = db.execute("SELECT frontier FROM core_meta WHERE singleton=1").fetchone()
        assert frontier_after_second == frontier_after_first, (frontier_after_first, frontier_after_second)

        plain = case.run_cli(prep.CTL, "legacy-bridge", "reconcile-identities", env=case.selected()).stdout
        assert all(text in plain for text in ("checked 2", "matched 2", "already linked 2", "linked 0")), plain

        # Verify unified ratings, zero duplicates across Explorer/Search/Radio, single-file rating intents,
        # and then retract 01.flac's same-as link via SplitRatingBinding.
        exercise(case, "verify-unified")

        # Retracted same-as link must never be overridden by CLI or runtime reconciliation.
        after_split = cli("reconcile-identities")
        assert after_split == {
            "schema": "muzaiten-legacy-identity-reconcile/1",
            "checked": 2,
            "matched": 2,
            "already_linked": 1,
            "linked": 0,
            "skipped": 1,
        }, after_split
        exercise(case, "verify-split")


def check_reconciliation_fences_and_candidates(exercise):
    with LegacyCutover().fixture() as case:
        media = case.data / "media"
        flac_path = media / "01.flac"
        mp3_path = media / "02.mp3"
        flac_stamp = flac_path.stat()
        mp3_stamp = mp3_path.stat()
        while int(time.time()) <= int(max(flac_stamp.st_ctime, mp3_stamp.st_ctime)):
            time.sleep(0.025)
        scanned_at = datetime.now(timezone.utc).strftime("%Y-%m-%d %H:%M:%S")
        orig_flac = prep.legacy_fixture.track(1)
        orig_mp3 = prep.legacy_fixture.track(2)
        with prep.connect(case.library) as db, db:
            db.execute("INSERT INTO scan_roots(path,created_at) VALUES(?,datetime('now'))", (str(media),))
            db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                       "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                       (str(flac_path), str(media), flac_stamp.st_size, int(flac_stamp.st_mtime), scanned_at, orig_flac))
            db.execute("UPDATE tracks SET path=?,parent_dir=?,file_size=?,file_mtime=?,scanned_at=?,"
                       "metadata_scanned=1,duration_ms=NULL WHERE path=?",
                       (str(mp3_path), str(media), mp3_stamp.st_size, int(mp3_stamp.st_mtime), scanned_at, orig_mp3))
        with prep.connect(case.data / "playlists.sqlite") as db, db:
            db.execute("UPDATE playlist_items SET track_path=? WHERE track_path=?", (str(mp3_path), orig_mp3))
        with prep.connect(case.state / "state.sqlite") as db, db:
            for key in ("queue.state", "queue.snapshots"):
                (value,) = db.execute("SELECT value FROM settings WHERE key=?", (key,)).fetchone()
                changed = value.replace(orig_mp3, str(mp3_path))
                json.loads(changed)
                db.execute("UPDATE settings SET value=? WHERE key=?", (changed, key))

        prepared = case.prepare("reconcile-fences")
        case.cutover("confirm")
        without_placements(case, prepared)
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        saved_witness = witness.read_bytes()
        witness.unlink()
        scan_separately(case, prepared, exercise)
        exercise(case, "scan")
        witness.write_bytes(saved_witness)
        witness.chmod(0o600)

        # Exercise stale frontier, standing candidate head, and concurrent disk witness change
        # directly against writer admission.
        exercise(case, "reconcile-fences")

        # CLI reconcile-identities must skip both the candidate-blocked 01.flac and ctime-changed 02.mp3.
        res = json.loads(case.run_cli(*case.command, "reconcile-identities", env=case.selected()).stdout)
        assert res == {
            "schema": "muzaiten-legacy-identity-reconcile/1",
            "checked": 2,
            "matched": 1,
            "already_linked": 0,
            "linked": 0,
            "skipped": 2,
        }, res

        # Replacing 02.mp3 with different audio and rescanning produces a fresh scanner capture
        # matching disk at the old path, while .legacy-playback.sqlite still holds the original
        # adoption witness. Submitting the fresh replacement capture directly to writer admission
        # must be rejected without admitting an alias.
        replace_with_different_audio(mp3_path)
        exercise(case, "scan")
        exercise(case, "reconcile-reject-replacement")


def run_case():
    caller = Path(sys.argv[1]).resolve()

    def exercise(case, phase, *, expect_unified=True):
        env = dict(case.selected(), MUZAITEN_BRIDGE_PLAYBACK_FIXTURE=str(case.root),
                   MUZAITEN_BRIDGE_PLAYBACK_PHASE=phase,
                   MUZAITEN_BRIDGE_EXPECT_UNIFIED="1" if expect_unified else "0")
        case.run_cli(caller, env=env)

    with LegacyCutover().fixture() as case:
        path, stamp = use_real_media(case)
        prepared = case.prepare("migrated-playback")
        selected = case.cutover("confirm")
        assert selected["selected"] == prepared["generation"], selected
        initial_state = case.data / "generations" / prepared["generation"] / "bridge-runtime/state"
        initial_witness = initial_state / ".legacy-playback.sqlite"
        assert initial_witness.is_file() and (initial_witness.stat().st_mode & 0o777) == 0o600
        assert not list(initial_state.glob(".legacy-playback.sqlite.stage*"))
        assert not (case.workspace / "legacy-bridge/cut").exists()

        # Model an already adopted store created before playback witnesses were retained.
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        without_placements(case, prepared)
        witness.rename(case.workspace / "initial-playback-proof.sqlite")
        scan_separately(case, prepared, exercise)
        exercise(case, "blocked")
        assert case.cutover("confirm")["replayed"]
        exercise(case, "play")

        # Rolling back and making .legacy-playback.sqlite non-private (0o644) must refuse
        # resume before switching the selector; restoring 0o600 restores resume and playback,
        # and active resume/confirm replay also refuse while the witness is 0o644.
        pointer = case.data / "generations/selected.cbor"
        rollback_file = case.data / "generations/.legacy-rollback.cbor"
        assert case.cutover("rollback")["selected"] == "legacy"
        valid_rollback = rollback_file.read_bytes()
        valid_witness = witness.read_bytes()
        witness.chmod(0o644)
        refused_resume = case.cutover("resume", 2)
        assert "Playback witness database must be private" in refused_resume["issues"][0]["error"], refused_resume
        assert not pointer.exists()
        assert rollback_file.read_bytes() == valid_rollback
        assert witness.read_bytes() == valid_witness
        witness.chmod(0o600)
        assert case.cutover("resume")["selected"] == prepared["generation"]
        exercise(case, "play")
        witness.chmod(0o644)
        refused_active_resume = case.cutover("resume", 2)
        assert "Playback witness database must be private" in refused_active_resume["issues"][0]["error"], refused_active_resume
        refused_active_confirm = case.cutover("confirm", 2)
        assert "Playback witness database must be private" in refused_active_confirm["issues"][0]["error"], refused_active_confirm
        witness.chmod(0o600)
        assert case.cutover("resume")["replayed"]
        exercise(case, "play")

    with LegacyCutover().fixture() as case:
        # Keep the original pathname, byte length, and exact mtime, substituting a new inode
        # before scanning. The scan must finish, but the substituted inode must neither be
        # aliased by reconciliation nor become available to the adopted occurrence.
        path, stamp = use_real_media(case)
        prepared = case.prepare("substituted-inode")
        case.cutover("confirm")
        generation = case.data / "generations" / prepared["generation"]
        witness = generation / "bridge-runtime/state/.legacy-playback.sqlite"
        without_placements(case, prepared)
        replace_media(path, stamp)
        scan_separately(case, prepared, exercise)
        exercise(case, "blocked")
        reconcile = json.loads(case.run_cli(*case.command, "reconcile-identities", env=case.selected()).stdout)
        assert reconcile["linked"] == 0 and reconcile["skipped"] >= 1, reconcile
        witness.rename(case.workspace / "replayed-playback-proof.sqlite")
        assert case.cutover("confirm")["replayed"]
        exercise(case, "blocked")

    check_reviewed_relinks(exercise, differing=False)
    check_reviewed_relinks(exercise, differing=True)
    check_identity_reconciliation(exercise)
    check_reconciliation_fences_and_candidates(exercise)


if __name__ == "__main__":
    run_case()
