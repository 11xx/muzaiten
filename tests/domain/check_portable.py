"""Exercise portable admission and publication using the selected product stores."""

from hashlib import sha1
import json
import os
from pathlib import Path
import signal
import socket
import sqlite3
import subprocess
import sys
import tarfile
import time
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "musicdata"))
from check_reader import annotation, archive_header, link, places, row
from check_structure import Fixture, header, identity

ctl, desktop, pair, core, native, codec, contract = map(Path, sys.argv[1:8])
fixture = Fixture(codec)
origin, listener, history, playlist = (identity(kind) for kind in ("origin", "listener", "history", "playlist"))
recording, peer = (identity("recording", i) for i in (1, 2))
term = "musicbrainz-recording:7e848978-ddb3-43f9-914a-a45359b0a56d"


def run(*args, env=None, code=0, data=None):
    result = subprocess.run(args, input=data, capture_output=True, timeout=40, env=env)
    assert result.returncode == code, (args, result)
    return result.stdout


def document(path, carrier, *records):
    path.write_bytes(fixture.document(carrier, *records))
    return path


def raw_records(path):
    twin = run(native, "dump", path, "--profile", "muzaiten")
    return [json.loads(line) for line in twin.splitlines()]


def verify(path):
    run(native, path)
    if (reference := os.getenv("MZT_REFERENCE_READER")):
        report = json.loads(run(reference, "check", path))
        assert report["counts"]["header"] == 1


def selected(root):
    root.mkdir(mode=0o700)
    generation = run(core, "mint").decode().strip()
    run(pair, root, generation, "init")
    return generation, os.environ | {"MUZAITEN_STATE_ROOT": str(root), "MUZAITEN_STORE_GENERATION": generation}


def command(env, *args, code=0):
    return json.loads(run(ctl, "--json", *args, env=env, code=code))


def check_snapshot(root, generation, checked_recording, checked_listen, held):
    expected = f"held {held} {held}\n".encode()
    assert expected in run(pair, root, generation, "read", checked_recording, checked_listen)


def verify_spool_scope(root, env):
    key = sha1(str(root / "state").encode()).hexdigest()[:8]
    address = str(Path(os.environ["XDG_RUNTIME_DIR"]) / f"muzaiten-{key}.sock")
    def request(connection, verb, args):
        message = json.dumps({"command": verb, "args": args}).encode() + b"\n"
        assert len(message) < 256
        connection.sendall(message)
        with connection.makefile("rb") as reply:
            return json.loads(reply.readline())

    args = {"store_generation": env["MUZAITEN_STORE_GENERATION"]}
    with socket.socket(socket.AF_UNIX) as uploader, socket.socket(socket.AF_UNIX) as stranger:
        uploader.settimeout(3)
        stranger.settimeout(3)
        uploader.connect(address)
        stranger.connect(address)
        wrong_generation = request(stranger, "portable-prepare",
                                   {"store_generation": "another-generation", "ancestors": 0})
        assert wrong_generation["code"] == "wrong-owner"
        offer = request(uploader, "portable-prepare", args | {"ancestors": 0})
        assert offer["ok"]
        assert request(stranger, "portable-import", args | {"operation": offer["operation"]})["code"] == "wrong-owner"
    spool = Path(offer["stage"])
    for _ in range(100):
        if not spool.exists():
            break
        time.sleep(0.01)
    assert not spool.exists()


def live_fixture(root, env, file, first, last, playlist_id, directory):
    with (directory / "desktop.log").open("wb") as log, subprocess.Popen([desktop], env=env, stdout=log, stderr=log) as app:
        try:
            for _ in range(100):
                probe = subprocess.run([ctl, "--json", "status"], capture_output=True, env=env, timeout=3)
                if probe.returncode == 0:
                    break
                assert app.poll() is None
                time.sleep(0.05)
            else:
                raise AssertionError("Desktop IPC did not become ready")
            verify_spool_scope(root, env)
            history_file = directory / "history.mhm"
            imported = command(env, "import", history_file)
            assert imported["listens"] == 2 and not imported["replayed"], imported
            history_copy = directory / "live-history.mhm"
            command(env, "export", "history", listener, history_copy)
            assert [r["listen"] for r in raw_records(history_copy) if "listen" in r] == [
                r["listen"] for r in raw_records(history_file) if "listen" in r]
            result = command(env, "import", file)
            assert result["playlists"] == 1 and not result["replayed"], result
            assert not list((root / "state" / "portable-transfers").glob("portable-transfer-*"))
            output = directory / "live-export.mzt"
            command(env, "export", "playlist", playlist_id, output)
            verify(output)
            rows = [body["occurrence"] for body in raw_records(output) if "occurrence" in body]
            assert rows[0]["id"] == first and rows[-1]["id"] == last, (rows[:1], rows[-1:])
        finally:
            app.terminate()
            app.wait(timeout=15)
    output = directory / "reopened-export.mzt"
    command(env, "export", "playlist", playlist_id, output)
    rows = [body["occurrence"] for body in raw_records(output) if "occurrence" in body]
    assert rows[0]["id"] == first and rows[-1]["id"] == last


def test_selected(directory):
    root = directory / "selected"
    generation, env = selected(root)
    pair_path = root, generation
    artistless = row("recording", 1)
    original = header("mzt")
    original["header"]["name"] = "Imported order"
    note = {"ext": {"kind": "example.observation/1", "class": "personal",
                    "about": [recording], "value": {"authorization": []}}}
    first = document(directory / "small.mzt", "mzt", original, artistless, *places(recording, 2, 1), note)
    run(native, first)
    result = command(env, "import", first)
    assert result["playlists"] == 1 and result["proposals"] == 0 and not result["replayed"], result
    retry = command(env, "import", first)
    assert retry == result | {"replayed": True}, retry
    assert command(env | {"MUZAITEN_STORE_GENERATION": "legacy"}, "import", first, code=1)["code"] == "unavailable"

    stale_header = header("mzt")
    stale_header["header"].update(revision=identity("revision", 2), base_revision=identity("revision", 99))
    stale = document(directory / "stale.mzt", "mzt", stale_header, artistless, *places(recording, 1, 2))
    assert command(env, "import", stale)["proposals"] == 1
    proposal, = command(env, "proposals", playlist)["orders"]
    retained = command(env, "proposals", playlist, proposal["digest"])["occurrences"]
    assert [place["occurrence"] for place in retained] == [identity("occurrence", n) for n in (1, 2)]
    export = directory / "selected.mzt"
    command(env, "export", "playlist", playlist, export)
    private = raw_records(export)
    assert note in private
    current = [record["occurrence"]["id"] for record in private if "occurrence" in record]
    assert current == [identity("occurrence", n) for n in (2, 1)], current
    verify(export)
    data = export.read_bytes()
    assert command(env, "export", "playlist", playlist, export, code=1)["error"] == "OUTPUT-EXISTS"
    assert export.read_bytes() == data
    bad = directory / "late.mzt"
    bad.write_bytes(stale.read_bytes() + b"\0")
    assert command(env, "import", bad, code=1)["code"] == "document"
    huge = directory / "sparse.mzt"
    with huge.open("wb") as handle:
        handle.write(first.read_bytes()[:12])
        handle.truncate((1 << 30) + 1)
    assert command(env, "import", huge, code=1)["code"] == "resource-limit"
    assert command(env, "proposals", playlist)["orders"] == [proposal]
    race_header = header("mzt")
    race_header["header"]["revision"] = identity("revision", 7)
    race = document(directory / "race.mzt", "mzt", race_header, artistless, *places(recording, 1, 2))
    assert run(pair, *pair_path, "portable-edit-race", race, playlist).startswith(b"retained local edit")

    # Hold a second recording and repeat listens outside the playlist's closure.
    root_header = archive_header("mlb", listeners=[listener], histories=[history], playlists=[playlist])
    plays = [row("listen", i, history=history, origin=origin, recording=peer, witness="manual",
                 at={"precision": "second", "utc": 1000, "anchor": "unknown"}) for i in (1, 2)]
    section = {"section": {k: original["header"][k] for k in ("playlist", "revision", "kind", "name")}}
    bundle = document(directory / "root.mlb", "mlb", root_header, artistless, row("recording", 2),
                      row("history", listener=listener, kind="native"), *plays, section, *places(recording, 2, 1))
    base = {"generation": root_header["header"]["generation"], "sha256": raw_records(bundle)[-1]["trailer"]["sha256"]}
    tip_header = archive_header("mlb", number=2, listeners=[listener])
    tip_header["header"]["base"] = base
    tip = document(directory / "tip.mlb", "mlb", tip_header, annotation(1, peer, value=85),
                   annotation(2, peer, kind="preference/1", value="like"))
    assert command(env, "import", tip, code=1)["code"] == "invalid-ancestry"
    listen = identity("listen")
    check_snapshot(*pair_path, peer, listen, 0)
    fault_args = [pair, *pair_path, "portable-import", tip, bundle]
    assert run(*fault_args, env=env | {"MZT_PAIR_FAULT": "portable-before"}, code=-signal.SIGKILL) == b"transaction-boundary\n"
    check_snapshot(*pair_path, peer, listen, 0)
    assert run(*fault_args, env=env | {"MZT_PAIR_FAULT": "portable-after"}, code=-signal.SIGKILL) == b"transaction-boundary\n"
    check_snapshot(*pair_path, peer, listen, 1)
    receipt = command(env, "import", tip, "--base", bundle)
    assert receipt["replayed"] and receipt["listens"] == 2

    exported_history = directory / "history.mhm"
    command(env, "export", "history", listener, exported_history)
    verify(exported_history)
    rows = raw_records(exported_history)
    assert [item["listen"] for item in rows if "listen" in item] == [item["listen"] for item in plays]
    assert [item["annotation"] for item in rows if "annotation" in item] == [
        annotation(1, peer, value=85)["annotation"], annotation(2, peer, kind="preference/1", value="like")["annotation"]]
    whole = directory / "library.mlb"
    command(env, "export", "library", whole)
    verify(whole)
    public_bundle = directory / "sharing.mlb"
    command(env, "export", "library", public_bundle, "--sharing")
    verify(public_bundle)
    shared = directory / "sharing.mzt"
    command(env, "export", "playlist", playlist, shared, "--sharing")
    verify(shared)
    assert note not in raw_records(shared)

    match_header = header("mzt")
    match_header["header"]["playlist"] = identity("playlist", 2)
    proofs = [row("evidence", i, kind="authority-resolution/1", subject=subject, origin=origin, at=0,
                  method="observed", attribution={}, value={"requested": term, "resolved": term, "outcome": "same"})
              for i, subject in enumerate((recording, peer), 1)]
    links = [link(i, subject, term, "identified-by", state="accepted", cites=[identity("evidence", i)])
             for i, subject in enumerate((recording, peer), 1)]
    match_input = document(directory / "match.mzt", "mzt", match_header, artistless, row("recording", 2),
                           *proofs, *links, *places(recording, 3), *places(peer, 4))
    run(native, match_input)
    assert command(env, "matches", recording)["matches"] == []
    command(env, "import", match_input)
    offered, = command(env, "matches", recording)["matches"]
    assert offered["other"] == peer and offered["basis"] == term and not offered["withdraw"]
    heads = (core, *pair_path, "heads-link", recording, "same-as", "entity", peer)
    assert run(*heads).startswith(b"inactive ")
    accepted = command(env, "match", "accept", recording, peer, term)
    assert run(*heads).startswith(b"accepted ")
    withdrawn, = command(env, "matches", recording)["matches"]
    assert withdrawn["withdraw"] and withdrawn["basis"] == accepted["revision"]
    command(env, "match", "withdraw", recording, peer, accepted["revision"])
    assert not run(*heads).startswith(b"accepted ")
    assert run(core, *pair_path, "trust", origin) == b"none\n"
    after_match = directory / "history-after-match.mhm"
    command(env, "export", "history", listener, after_match)
    assert [r for r in raw_records(after_match) if "listen" in r or "annotation" in r] == [
        r for r in rows if "listen" in r or "annotation" in r]
    check_snapshot(*pair_path, peer, listen, 1)
    print("offline selection, refusal, atomic rollback, lost reply, exports, evidence match and withdrawal")


def test_pinned(directory):
    with tarfile.open(contract, "r:gz") as corpus:
        def extract(name, target):
            target.write_bytes(corpus.extractfile(name).read())
            return target

        for case in ("stale-base", "historyless-revision-proposal", "alias-continuity", "export-alias-either-endpoint"):
            folder = directory / case
            folder.mkdir()
            root = folder / "profile"
            generation, env = selected(root)
            extension = "mhm" if case == "export-alias-either-endpoint" else "mzt"
            here = f"conformance/scenarios/{case}"
            first = extract(f"{here}/input-0.{extension}", folder / f"base.{extension}")
            command(env, "import", first)
            if case in ("stale-base", "historyless-revision-proposal"):
                changed = extract(f"{here}/input-1.mzt", folder / "incoming.mzt")
                assert command(env, "import", changed)["proposals"] == 1
            if case == "alias-continuity":
                subjects = (recording.encode(), peer.encode())
                admitted = run(core, root, generation, "canonical", "same-as", peer, "all")
                assert all(b"member " + subject in admitted for subject in subjects)
                separate = run(core, root, generation, "canonical", "same-as", peer)
                assert b"member " + subjects[0] not in separate
                bad = extract("vectors/invalid/SAMEAS-KIND/doc.bin", folder / "wrong-kind.mzt")
                assert command(env, "import", bad, code=1)["error"] == "SAMEAS-KIND"
            output = folder / f"out.{extension}"
            if extension == "mhm":
                command(env, "export", "history", identity("listener", 2), output)
                assert raw_records(output)[1:-1] == raw_records(first)[1:-1]
            else:
                command(env, "export", "playlist", playlist, output)
                assert [r for r in raw_records(output) if "occurrence" in r] == [
                    r for r in raw_records(first) if "occurrence" in r]
            verify(output)
    print("pinned stale-base, historyless proposals, alias continuity, either-endpoint export and wrong-kind refusal")


def test_private_derived_privacy(directory):
    """Non-same-as private-derived links across all states enforce sharing refusal,
    preserve private provenance, omit derived catalogue identities, survive checkpoint
    restore, and backfill across Core schema 20 -> 21."""
    reference = os.getenv("MZT_REFERENCE_READER")

    def project_and_check_refused(source_path, target_path, *extra_args):
        refused = subprocess.run([native, "project", source_path, target_path, *extra_args],
                                 capture_output=True, text=True, timeout=40)
        assert refused.returncode == 1 and "PRIV-SHARING-PRIVATE-DERIVED" in refused.stderr, (
            source_path, extra_args, refused.returncode, refused.stdout, refused.stderr)
        assert not target_path.exists()
        if reference:
            included = [extra_args[i + 1] for i in range(len(extra_args) - 1) if extra_args[i] == "--include"]
            policy_path = target_path.with_suffix(".policy.json")
            policy_path.write_text(json.dumps({"included": included}))
            ref_refused = subprocess.run([reference, "project", "--policy", policy_path, source_path, target_path],
                                         capture_output=True, text=True, timeout=40)
            assert ref_refused.returncode != 0 and "PRIV-SHARING-PRIVATE-DERIVED" in (
                ref_refused.stdout + ref_refused.stderr), (source_path, ref_refused)
            assert not target_path.exists()

    def make_link(num, src, dst, rel, state, derived):
        item = link(num, src, dst, rel, state=state)
        item["link"]["sensitivity"] = "private-derived"
        item["link"]["private_derived"] = derived
        return item

    # 1. Cover file-of (all 5 states), listing-of, plays-recording, and identified-by.
    cases = [
        ("file-of-candidate", "file-of", "candidate"),
        ("file-of-disputed", "file-of", "disputed"),
        ("file-of-rejected", "file-of", "rejected"),
        ("file-of-retracted", "file-of", "retracted"),
        ("file-of-accepted", "file-of", "accepted"),
        ("listing-of-retracted", "listing-of", "retracted"),
        ("plays-recording-rejected", "plays-recording", "rejected"),
        ("identified-by-disputed", "identified-by", "disputed"),
    ]
    for idx, (label, rel, state) in enumerate(cases, start=10):
        folder = directory / f"pd-{label}"
        folder.mkdir()
        root = folder / "profile"
        generation, env = selected(root)
        rec = identity("recording", idx)
        pl = identity("playlist", idx)
        lst = identity("listener", idx)
        hist = identity("history", idx)
        lis = identity("listen", idx)
        before_rec = []
        after_rec = []
        if rel == "file-of":
            src = identity("file", idx)
            after_rec.append(row("file", idx, locator=f"file:///private/{label}.flac"))
            lnk = make_link(idx, src, rec, rel, state, rec)
        elif rel == "listing-of":
            src = identity("listing", idx)
            after_rec.append(row("listing", idx, service="fixture", instance="inst", key=label, scope="account"))
            lnk = make_link(idx, src, rec, rel, state, rec)
        elif rel == "plays-recording":
            trk = identity("track", idx)
            rel_rec = row("release", idx, title=f"Album {idx}",
                          media=[{"position": 1, "tracks": [{"id": trk, "position": 1, "title": f"T{idx}"}]}])
            before_rec.append(rel_rec)
            lnk = make_link(idx, trk, rec, rel, state, rec)
        else:
            lnk = make_link(idx, rec, term, rel, state, rec)

        hdr = archive_header("mlb", idx, listeners=[lst], histories=[hist], playlists=[pl])
        sec = {"section": {"playlist": pl, "revision": identity("revision", idx), "kind": "playlist", "name": label}}
        play = row("listen", idx, history=hist, origin=origin, recording=rec, witness="manual",
                   at={"precision": "second", "utc": (1000 + idx) * 1000, "anchor": "unknown"})
        bundle = document(folder / "in.mlb", "mlb", hdr, *before_rec, row("recording", idx), *after_rec,
                          row("history", idx, listener=lst, kind="native"), play, lnk, sec, *places(rec, idx))
        command(env, "import", bundle)

        core_db = root / "data/generations" / generation / "core.sqlite"
        with sqlite3.connect(f"{core_db.as_uri()}?mode=ro", uri=True) as db:
            rows_pd = db.execute(
                "SELECT l.private_derived, i.public_id FROM link l LEFT JOIN identity i ON i.rid=l.private_rid"
            ).fetchall()
            assert rows_pd == [(1, rec)], (label, rows_pd)

        # Sharing MZT must refuse with PRIV-SHARING-PRIVATE-DERIVED.
        shared_mzt = folder / "shared.mzt"
        err_mzt = command(env, "export", "playlist", pl, shared_mzt, "--sharing", code=1)
        assert err_mzt["error"] == "PRIV-SHARING-PRIVATE-DERIVED", (label, err_mzt)
        assert not shared_mzt.exists()

        # Sharing MHM (both default and --include personal) must refuse with PRIV-SHARING-PRIVATE-DERIVED.
        shared_mhm = folder / "shared.mhm"
        err_mhm = command(env, "export", "history", lst, shared_mhm, "--sharing", code=1)
        assert err_mhm["error"] == "PRIV-SHARING-PRIVATE-DERIVED", (label, err_mhm)
        assert not shared_mhm.exists()
        err_mhm_p = command(env, "export", "history", lst, shared_mhm, "--sharing", "--include", "personal", code=1)
        assert err_mhm_p["error"] == "PRIV-SHARING-PRIVATE-DERIVED", (label, err_mhm_p)
        assert not shared_mhm.exists()

        # Private MZT must carry the provenance link and fail downstream projection.
        priv_mzt = folder / "priv.mzt"
        command(env, "export", "playlist", pl, priv_mzt)
        verify(priv_mzt)
        dumped_mzt = raw_records(priv_mzt)
        assert any("link" in r and r["link"]["relation"] == rel and r["link"]["state"] == state
                   and r["link"].get("private_derived") == rec for r in dumped_mzt), (label, dumped_mzt)
        project_and_check_refused(priv_mzt, folder / "downstream.mzt")
        project_and_check_refused(priv_mzt, folder / "downstream-u.mzt", "--include", "unclassified")

        # Private MHM carries MHM-tier-legal provenance links (identified-by) and fails downstream projection.
        priv_mhm = folder / "priv.mhm"
        command(env, "export", "history", lst, priv_mhm)
        verify(priv_mhm)
        if rel == "identified-by":
            dumped_mhm = raw_records(priv_mhm)
            assert any("link" in r and r["link"]["relation"] == "identified-by"
                       and r["link"].get("private_derived") == rec for r in dumped_mhm), (label, dumped_mhm)
            project_and_check_refused(priv_mhm, folder / "downstream.mhm", "--include", "personal")

        # Verify Core schema 20 -> 21 backfill and checkpoint restore on one representative non-same-as case.
        if label == "file-of-retracted":
            # Checkpoint capture + restore preserves private_rid and sharing refusal.
            ckpt_dir = folder / "ckpt"
            ckpt_dir.mkdir(mode=0o700)
            pt = command(env, "checkpoint", "advance", ckpt_dir)
            tip = pt["segments"][-1]
            lineage = [pt[k] for k in ("installation", "core_origin", "history_origin")]
            restored_parent = folder / "restore-parent"
            restored_parent.mkdir(mode=0o700)
            restored_root = restored_parent / "restored"
            command(env, "checkpoint", "restore", ckpt_dir, *lineage, tip["generation"], tip["sha256"],
                    restored_root, "restore-pd", "--own-library")
            restored_env = env | {"MUZAITEN_STATE_ROOT": str(restored_root), "MUZAITEN_STORE_GENERATION": "selected"}
            err_restored = command(restored_env, "export", "playlist", pl, folder / "restored-shared.mzt",
                                   "--sharing", code=1)
            assert err_restored["error"] == "PRIV-SHARING-PRIVATE-DERIVED", err_restored

            # Simulate a pre-migration schema-20 DB with private_derived=1 AND private_rid IS NULL.
            with sqlite3.connect(core_db) as db:
                with db:
                    db.execute("UPDATE link SET private_rid=NULL")
                    db.execute("DROP TABLE IF EXISTS ops_retired_listing_owner")
                    for index in ("ops_track_owner_release", "occurrence_recording", "occurrence_bound",
                                  "ops_rating_act_recording",
                                  "ops_binding_restore_target", "ops_binding_restore_recording"):
                        db.execute(f"DROP INDEX IF EXISTS {index}")
                    db.execute("DROP TABLE IF EXISTS ops_observation_identity_conversion")
                    db.execute("DROP TABLE IF EXISTS ops_observation_identity_v29_retired")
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
                    for trig in ("ops_file_summary_pending_capture_ins", "ops_file_summary_pending_capture_upd",
                                 "ops_file_summary_pending_capture_del", "ops_file_summary_pending_summary_ins",
                                 "ops_file_summary_pending_summary_upd", "ops_file_summary_pending_summary_del"):
                        db.execute(f"DROP TRIGGER IF EXISTS {trig}")
                    db.execute("DROP TABLE IF EXISTS ops_artwork_index")
                    db.execute("DROP TABLE IF EXISTS ops_file_summary_pending")
                    db.execute("DROP TABLE IF EXISTS ops_file_summary")
                    db.execute("DROP TABLE IF EXISTS ops_chromaprint_band")
                    db.execute("DROP TABLE IF EXISTS ops_chromaprint_index")
                    db.execute("DROP TABLE IF EXISTS ops_adhoc_content")
                    db.execute("DROP TABLE IF EXISTS ops_binding_content_work")
                    db.execute("DROP TABLE IF EXISTS ops_binding_content_match_policy")
                    db.execute("DROP TABLE IF EXISTS ops_binding_audio_proof")
                    db.execute("DROP TABLE IF EXISTS ops_adhoc_file")
                    db.execute("DROP TABLE IF EXISTS ops_file_locator")
                    db.execute("DROP INDEX IF EXISTS ops_pair_event_state")
                    db.execute("DROP TABLE ops_queue_occurrence_hint")
                    db.execute("PRAGMA user_version=20")
                    assert db.execute("SELECT private_derived, private_rid FROM link").fetchall() == [(1, None)]
                db.execute("PRAGMA wal_checkpoint(TRUNCATE)")
            # Reopening via a writer command upgrades schema 20 -> 35 and backfills link.private_rid.
            command(env, "genre-alias", "set", "backfill-probe", "backfill-canonical")
            with sqlite3.connect(f"{core_db.as_uri()}?mode=ro", uri=True) as db:
                assert db.execute("PRAGMA user_version").fetchone() == (35,)
                assert db.execute(
                    "SELECT l.private_derived, i.public_id FROM link l LEFT JOIN identity i ON i.rid=l.private_rid"
                ).fetchall() == [(1, rec)]
            err_after = command(env, "export", "playlist", pl, folder / "after-backfill.mzt", "--sharing", code=1)
            assert err_after["error"] == "PRIV-SHARING-PRIVATE-DERIVED", err_after

    # 2. History-store listen-of private-derived link must refuse MZT --sharing and MHM --sharing
    #    and carry provenance in private MHM.
    hist_dir = directory / "pd-listen-of"
    hist_dir.mkdir()
    hroot = hist_dir / "profile"
    _, henv = selected(hroot)
    rec = identity("recording", 40)
    pl = identity("playlist", 40)
    lst = identity("listener", 40)
    hist = identity("history", 40)
    lis = identity("listen", 40)
    hdr = archive_header("mlb", 40, listeners=[lst], histories=[hist], playlists=[pl])
    sec = {"section": {"playlist": pl, "revision": identity("revision", 40), "kind": "playlist", "name": "ListenOf"}}
    play = row("listen", 40, history=hist, origin=origin, recording=rec, witness="manual",
               at={"precision": "second", "utc": 1040 * 1000, "anchor": "unknown"})
    lnk = make_link(40, lis, rec, "listen-of", "candidate", rec)
    command(henv, "import", document(hist_dir / "in.mlb", "mlb", hdr, row("recording", 40),
                                     row("history", 40, listener=lst, kind="native"), play, lnk, sec, *places(rec, 40)))
    assert command(henv, "export", "playlist", pl, hist_dir / "sh.mzt", "--sharing", code=1)[
        "error"] == "PRIV-SHARING-PRIVATE-DERIVED"
    assert command(henv, "export", "history", lst, hist_dir / "sh.mhm", "--sharing", code=1)[
        "error"] == "PRIV-SHARING-PRIVATE-DERIVED"
    priv_mhm = hist_dir / "priv.mhm"
    command(henv, "export", "history", lst, priv_mhm)
    verify(priv_mhm)
    project_and_check_refused(priv_mhm, hist_dir / "down.mhm", "--include", "personal")

    # 3. Non-occurrence reached catalogue identity (artist via trusted plays-recording -> release credit)
    #    marked private-derived must carry its provenance in private MZT and be omitted from sharing MZT.
    art_dir = directory / "pd-reached-artist"
    art_dir.mkdir()
    aroot = art_dir / "profile"
    agen, aenv = selected(aroot)
    run(core, aroot, agen, "trust-user", "grant", origin)
    rec = identity("recording", 50)
    art = identity("artist", 50)
    rel_id = identity("release", 50)
    trk = identity("track", 50)
    pl = identity("playlist", 50)
    hdr = header("mzt")
    hdr["header"].update(playlist=pl, revision=identity("revision", 50), name="ReachedArtist")
    rel_rec = row("release", 50, title="Private Artist Release",
                  media=[{"position": 1, "tracks": [{"id": trk, "position": 1, "title": "T50",
                                                     "credits": [{"artist": art, "name": "Secret Artist"}]}]}])
    art_rec = row("artist", 50, name="Secret Artist")
    plays_lnk = link(50, trk, rec, "plays-recording", state="accepted")
    art_pd = make_link(51, art, "musicbrainz-artist:7e848978-ddb3-43f9-914a-a45359b0a56d",
                       "identified-by", "retracted", art)
    command(aenv, "import", document(art_dir / "in.mzt", "mzt", hdr, art_rec, rel_rec, row("recording", 50),
                                     plays_lnk, art_pd, *places(rec, 50)))
    priv_art_mzt = art_dir / "priv.mzt"
    command(aenv, "export", "playlist", pl, priv_art_mzt)
    verify(priv_art_mzt)
    assert any("link" in r and r["link"].get("private_derived") == art for r in raw_records(priv_art_mzt))
    shared_art_mzt = art_dir / "shared.mzt"
    command(aenv, "export", "playlist", pl, shared_art_mzt, "--sharing")
    verify(shared_art_mzt)
    shared_dump = json.dumps(raw_records(shared_art_mzt))
    assert art not in shared_dump and rel_id not in shared_dump and "Secret Artist" not in shared_dump, shared_dump
    downstream_art = art_dir / "downstream-art.mzt"
    run(native, "project", priv_art_mzt, downstream_art)
    verify(downstream_art)
    downstream_dump = json.dumps(raw_records(downstream_art))
    assert art not in downstream_dump and rel_id not in downstream_dump and "Secret Artist" not in downstream_dump, downstream_dump

    print("non-same-as private-derived indexing, backfill, sharing refusal, provenance, and reached entity omission passed")


if __name__ == "__main__":
    with TemporaryDirectory(prefix="mzt-portable-") as scratch:
        directory = Path(scratch)
        test_selected(directory)
        test_pinned(directory)
        test_private_derived_privacy(directory)
        live_root = directory / "live"
        generation, live_env = selected(live_root)
        (live_root / "state").mkdir(exist_ok=True)
        (live_root / "state" / f"recovery-{generation}.json").write_text('{"decision":"declined"}')
        if len(sys.argv) == 9:
            large = Path(sys.argv[8])
            assert large.stat().st_size == 121824
            records = raw_records(large)
            places_in = [r["occurrence"]["id"] for r in records if "occurrence" in r]
            playlist_id = records[0]["header"]["playlist"]
            assert len(places_in) == 8193
            live_fixture(live_root, live_env, large, places_in[0], places_in[-1], playlist_id, directory)
        else:
            live_fixture(live_root, live_env, directory / "small.mzt",
                         identity("occurrence", 2), identity("occurrence"), playlist, directory)
        print("live desktop IPC staged reference and selected playlist export")
