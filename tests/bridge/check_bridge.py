"""Drive the test-only bridge across capture, checked bytes and reopened stores."""

from contextlib import closing
from hashlib import sha256
from itertools import permutations
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import monotonic

sys.path.insert(0, str(Path(__file__).resolve().parent))
from legacy_fixture import (CURRENT, CUSTOM_DESTINATION, EVENTS, MBID, PRIVATE_ACCOUNT, RATINGS, SCROBBLE_TOKEN,
                            TIME, UPDATED, seed, track, uri)

TESTS = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(TESTS / "domain"), str(TESTS / "musicdata")]
from check_assertions import Caller, group, link_view, revision
from check_binding_preview import check as check_binding_preview


def run(*args, data=None, refused=None):
    result = subprocess.run(args, input=data, capture_output=True, timeout=25)
    if refused is None:
        assert result.returncode == 0, (args, result.stdout, result.stderr)
        return result.stdout
    assert result.returncode != 0 and refused.encode() in result.stderr, (args, result)
    assert not result.stdout, result.stdout


def snapshot(path, independent=False):
    if independent:
        return json.loads(run(sys.executable, "-IB", __file__, "--snapshot", path))
    return {str(p.relative_to(path)): {"sha256": sha256(p.read_bytes()).hexdigest(), "bytes": p.stat().st_size,
                     "mtime_ns": p.stat().st_mtime_ns} for p in path.rglob("*") if p.is_file()}


def decode(data):
    return [json.loads(line) for line in data.splitlines()]


def bodies(records, kind):
    return [record[kind] for record in records if kind in record]


def put_json(value):
    return json.dumps(value, separators=(",", ":")).encode()


class Bridge:
    def __init__(self, root, native, reader, contract):
        self.root, self.native, self.reader, self.contract = root, native, reader, contract
        self.command = (sys.executable, "-IB", TESTS.parent / "src" / "bridge" / "legacy_bridge.py", "--native", native)

    def convert(self, source, name, refused=None):
        copy, bundle = self.root / (name + "-copy"), self.root / (name + ".mlb")
        result = run(*self.command, "convert", "--reader", self.reader, source, copy, bundle, refused=refused)
        if refused:
            assert not bundle.exists()
            return
        return bundle, copy, json.loads(result)

    def restore(self, bundle, name, refused=None):
        target = self.root / name
        result = run(*self.command, "restore", bundle, target, refused=refused)
        if refused:
            return
        receipt = json.loads(result)
        assert receipt == json.loads((target / "provenance.json").read_bytes())
        carrier = target / "specimen.mlb"
        rows = decode(run(self.native, "reopen", target, receipt["generation"], carrier))
        assert carrier.read_bytes() == bundle.read_bytes()
        assert not (target / "state" / "state.sqlite").exists()
        assert not (target / "data" / "playlists.sqlite").exists()
        assert not (target / "data" / "current-generation").exists()
        return receipt, {row["subject"]: row for row in rows}

    def bucket(self, copies, anchors=(), accept=False, prior=()):
        body = put_json(dict(copies=copies, anchors=anchors, accept=accept, prior=prior))
        return json.loads(run(*self.command, "bucket", data=body))

    def dump(self, bundle):
        return decode(run(self.reader, "dump", bundle))


def rating_mismatches(views, ids):
    mismatches = []
    for n, (_, active, heads, clear) in RATINGS.items():
        row = views[ids[uri(n)]["recording"]]
        for field, okay in (
            ("active value", row["value"] == active),
            ("conflict count", len(row["heads"]) == heads and row["conflict"] == (heads > 1)),
            ("clear", row["cleared"] == clear),
            ("installation trust", not row["trusted_by_installation"]),
        ):
            if not okay:
                mismatches.append((field, n))
    return mismatches

def ratings(bridge, bundle, records, copy, report):
    ids = report["identities"]
    paths = [track(n) for n in RATINGS]
    old = json.loads(run(bridge.native, "legacy-ratings", copy / "library.sqlite", *paths))
    assert old == {track(n): witness[0] for n, witness in RATINGS.items()}
    assert old == {track(n): report["ratings"][uri(n)]["legacy_effective"] for n in RATINGS}
    expected_reasons = {5: ["competing-heads"],
                        6: ["snapshot-disagrees", "pending-disagrees", "tag-disagrees", "competing-heads"],
                        8: ["completed-explicit-diverges"], 9: ["write-completion-unknown"],
                        10: ["stale-tag-after-clear"], 11: ["unknown-tag-scale"]}
    assert {n: report["ratings"][uri(n)]["reasons"] for n in RATINGS} == {
        n: expected_reasons.get(n, []) for n in RATINGS}
    assert report["ratings"][uri(8)]["reasons"] != report["ratings"][uri(9)]["reasons"]
    by_subject = {n: [row for row in bodies(records, "annotation")
                      if row["kind"] == "rating/1" and row["subject"] == ids[uri(n)]["recording"]] for n in RATINGS}
    assert {n: len(annotations) for n, annotations in by_subject.items()} == {
        1: 4, 2: 2, 3: 0, 4: 1, 5: 2, 6: 2, 7: 1, 8: 1, 9: 1, 10: 2, 11: 0}
    assert len({row["edit"] for row in by_subject[1]}) == 4
    assert sorted(row["value"] for row in by_subject[1]) == [50, 50, 50, 70]
    assert sorted(len(row["supersedes"]) for row in by_subject[1]) == [0, 1, 1, 1]
    assert not by_subject[4][0].get("edit") and not by_subject[7][0].get("edit")
    cause = [entry for entry in bodies(records, "evidence") if entry["kind"] == "rating-context/1"]
    assert len(cause) == sum(map(len, EVENTS.values()))
    assert all(row["value"]["surface"] == "playlist" and row["value"]["playing_source"] == "queue"
               for row in cause)
    flags = [(row["subject"], row["kind"], row["value"]) for row in bodies(records, "annotation")
             if row["kind"].startswith("org.muzaiten.")]
    assert set(flags) == {(ids[uri(n)]["recording"], kind, value)
                          for n, radio, learn in ((1, True, False), (2, False, True))
                          for kind, value in (("org.muzaiten.never-radio/1", radio), ("org.muzaiten.no-learn/1", learn))}

    started = monotonic()
    receipt, views = bridge.restore(bundle, "restored")
    elapsed = monotonic() - started
    mismatches = rating_mismatches(views, ids)
    assert not mismatches, (mismatches, views)
    assert receipt["bundle_sha256"] == report["digest"]
    assert receipt["playlist_queue"] == receipt["annotation_context"] == "carrier-only"
    assert receipt["operational_routes"] == "deferred"
    second, repeated = bridge.restore(bundle, "restored-again")
    assert second["generation"] != receipt["generation"] and repeated == views
    assert {k: v for k, v in second.items() if k != "generation"} == {
        k: v for k, v in receipt.items() if k != "generation"}
    before = snapshot(bridge.root / "restored")
    bridge.restore(bundle, "restored", refused="restore target already exists")
    assert snapshot(bridge.root / "restored") == before

    radio_receipt, _ = bridge.restore(bundle, "radio-restored")
    radio = json.loads(run(bridge.native, "radio-projection", bridge.root / "radio-restored",
                           radio_receipt["generation"], bundle, copy / "library.sqlite"))
    first, second = radio["files"][track(1)], radio["files"][track(2)]
    assert first["radio"] and not first["learn"] and first["listens"] == 3, radio
    assert not second["radio"] and second["learn"] and second["listens"] == 0, radio
    assert first["file"] == ids[uri(1)]["file"] and second["file"] == ids[uri(2)]["file"], radio
    assert radio["bridge_plays"] == 1 and first["plays"] == second["plays"] == 0, radio

    # Reproduce independent table mapping on actual draft-4 records, then let
    # the same coordinator and reader compute the result.
    wrong = [record for record in records if next(iter(record)) != "trailer"]
    position = next(i for i, record in enumerate(wrong) if "annotation" in record)
    changes = []
    for n in sorted(set(CURRENT) & set(EVENTS) - {6}):
        source = ids[uri(n)]["recording"]
        one = by_subject[n][0]
        bad = {k: v for k, v in one.items() if k != "edit"}
        bad.update(id=f"annotation_0000000000000000000000000{n}", state="set", value=CURRENT[n],
                   at=1_704_164_645_000, supersedes=[])
        assert bad["subject"] == source
        changes.append({"annotation": bad})
    wrong[position:position] = changes
    bad_path = bridge.root / "naive.mlb"
    bad_path.write_bytes(run(bridge.native, "seal", data=b"\n".join(map(put_json, wrong)) + b"\n"))
    _, bad_views = bridge.restore(bad_path, "naive-restore")
    rejected = rating_mismatches(bad_views, ids)
    assert ("conflict count", 1) in rejected and ("active value", 5) in rejected, rejected
    corrupt = bridge.root / "truncated.mlb"
    corrupt.write_bytes(bundle.read_bytes()[:-1])
    bridge.restore(corrupt, "truncated", refused="FRAME")
    assert not (bridge.root / "truncated").exists()
    print("Negative control: two-table mapper invented a conflict and displaced the active rating")
    return elapsed, receipt


def sections(bridge, bundle, records, ids):
    sections = {}
    for record in records:
        if "section" in record:
            section = record["section"]
            sections[section["name"]] = section, []
        if "occurrence" in record:
            sections[section["name"]][1].append(record["occurrence"])
    playlist, items = sections["Synthetic repeats"]
    assert [row.get("recording") for row in items] == [ids[uri(1)]["recording"], ids[uri(2)]["recording"],
                                                      ids[uri(1)]["recording"], None]
    assert [row.get("bound_to") for row in items] == [ids[uri(1)]["file"], ids[uri(2)]["file"], ids[uri(1)]["file"], None]
    assert len({row["id"] for row in items}) == len(items)
    assert items[-1]["status"] == "missing"
    for name, category, index, insert, order in (
        (None, "current", 1, 3, [2, 1, 2]), ("Saved", "saved", 0, 1, [1, 2]),
    ):
        queue, positions = sections[name]
        carried = queue["extensions"]["org.muzaiten.legacy-queue"]
        assert carried == {"legacy_id": category, "category": category, "index": index,
                           "play_next_insert_index": insert, "source_playlist": playlist["playlist"]}
        assert [row["recording"] for row in positions] == [ids[uri(n)]["recording"] for n in order]
    for section, occurrences in sections.values():
        extracted = bridge.root / (section["playlist"] + ".mzt")
        run(bridge.reader, "extract", bundle, section["playlist"], extracted)
        assert bodies(bridge.dump(extracted), "occurrence") == occurrences
    return playlist["playlist"]


def history(records, ids):
    listens = bodies(records, "listen")
    assert len(listens) == 4 and len({row["id"] for row in listens}) == 4
    by_at = {row["at"]["utc"]: row for row in listens}
    assert set(by_at) == {second * 1000 for second in (TIME, TIME + 1, TIME + 60, TIME + 120)}
    for seconds, n in ((TIME, 1), (TIME + 1, 2), (TIME + 60, 1), (TIME + 120, 3)):
        row = by_at[seconds * 1000]
        assert row["source"] == {"file": ids[uri(n)]["file"]}
        assert row["recording"] == ids[uri(n)]["recording"]
        assert row["at"] == {"utc": seconds * 1000, "anchor": "start", "precision": "second"}
    evidence = [row for row in bodies(records, "evidence") if row["kind"] == "playback/1"]
    assert len(evidence) == 1 and evidence[0]["subject"] == by_at[(TIME + 1) * 1000]["id"]
    assert evidence[0]["value"] == {
        "start": (TIME + 1) * 1000, "end": (TIME + 55) * 1000, "rendered_ms": 54000,
        "end_reason": "next", "source": "saved-queue", "session": "historical-session",
        "previous": ids[uri(1)]["recording"], "user_initiated": True}
    return by_at


def imported_history(bridge, history9=None):
    source = bridge.root / "history-imports"
    seed(bridge.contract, source)
    history_file = source / "history.sqlite"
    if history9:
        shutil.copyfile(history9, history_file)
        # The paired B0 witness names the first recording as its required
        # subject. The app fixture carries observations of track 01.
        (source / ".synthetic-legacy-bridge").write_text(
            '{"lineage":"0192c1d8-2301-788a-bcac-313000000010"}')
    else:
        with closing(sqlite3.connect(history_file)) as db, db:
            db.executemany("""INSERT INTO imported_listens
                (id,source,listened_at,title,artist,album,mb_recording_id,matched_track_path)
                VALUES (?,?,?,'As played','Artist',?,?,?)""", [
                    (41, "listenbrainz", TIME, "First release", MBID, track(1)),
                    (42, "lastfm", TIME, "Other release", None, None),
                ])
            db.execute("""INSERT INTO playcount_baselines
                (source,artist,title,matched_track_path,count,synced_at)
                VALUES ('lastfm','Artist','As played',?,7,?)""", (track(1), TIME))

    before = snapshot(source)
    bundle, _, report = bridge.convert(source, "history-imports")
    retry, _, repeated = bridge.convert(source, "history-imports-retry")
    assert retry.read_bytes() == bundle.read_bytes() and repeated == report
    assert snapshot(source) == before
    records = bridge.dump(bundle)

    rows = {row["subject"]: row["value"] for row in bodies(records, "evidence")
            if row["kind"] == "org.muzaiten.native-row/1" and row["value"]["table"] == "imported_listens"}
    listens = {row["id"]: row for row in bodies(records, "listen")}
    lineages = {row["id"]: row["kind"] for row in bodies(records, "history")}
    aggregates = [row for row in bodies(records, "evidence") if row["kind"] == "aggregate-count/1"]
    assert len(aggregates) == 1
    aggregate = aggregates[0]
    assert aggregate["value"]["count"] == 7
    assert aggregate["class"] == "private" and aggregate["subject"] in lineages
    assert set(rows).isdisjoint(delivery["listen"] for delivery in report["delivery"]["rows"])
    assert all(listens[key]["display"]["title"] == row["columns"]["title"] for key, row in rows.items())
    for key, row in rows.items():
        columns = row["columns"]
        lineage = lineages[listens[key]["history"]]
        if columns.get("provider_row") is None:
            assert listens[key]["witness"] == lineage == "bridge"
            assert "provider_account" not in columns and "provider_evidence" not in columns, columns
        else:
            assert listens[key]["witness"] == "provider-row" and lineage == "imported"

    if history9:
        assert report["imported_history"] == {"keyed_rows": 103, "unkeyed_rows": 1, "aggregate_rows": 1}
        assert len(listens) == 105
        fact_rows = [row["columns"] for row in rows.values() if row["columns"].get("provider_account")]
        assert {row["provider_account"] for row in fact_rows} == {"first-account", "neighbor-account"}
        alpha = [row for row in fact_rows if row["provider_row"] == "id:alpha"]
        assert len(alpha) == 2
        decoded = [json.loads(bytes.fromhex(row["provider_evidence"]["$bytes"])) for row in fact_rows]
        assert sum(row.get("listen_id") == "alpha" and row["recording_msid"] == "same-recording"
                   for row in decoded) == 2
        assert sum(row.get("inserted_at") == 2.5 for row in decoded) == 1
        assert sum("recording_mbid" in row and row["recording_mbid"] is None for row in decoded) == 1
        assert "discard-this" not in json.dumps(decoded)
    else:
        assert report["imported_history"] == {"keyed_rows": 0, "unkeyed_rows": 2, "aggregate_rows": 1}
        assert len(listens) == 5 and {row["rowid"] for row in rows.values()} == {41, 42}
        assert {listens[key]["at"]["utc"] for key in rows} == {TIME * 1000}
        older = {row["rowid"]: (listens[key], row["columns"]) for key, row in rows.items()}
        assert older[41][0]["recording"] == report["identities"][uri(1)]["recording"]
        assert older[41][1]["mb_recording_id"] == MBID and older[41][1]["album"] == "First release"
        assert "recording" not in older[42][0] and older[42][1]["album"] == "Other release"

    receipt, _ = bridge.restore(bundle, "history-imports-restored")
    store = bridge.root / "history-imports-restored/data/generations" / receipt["generation"] / "history.sqlite"
    with closing(sqlite3.connect(store.as_uri() + "?mode=ro", uri=True)) as db:
        own = db.execute("SELECT 1 FROM history_identity WHERE public_id=?", (aggregate["id"],))
        assert own.fetchone() == (1,), "aggregate missing from reopened History owner"
    print("History import records and the private aggregate reopened byte-for-byte", report["digest"],
          receipt["generation"])
    if save := os.environ.get("MUZAITEN_HISTORY_BRIDGE_EVIDENCE"):
        saved = Path(save)
        saved.mkdir(mode=0o700)
        shutil.copyfile(bundle, saved / "specimen.mlb")
        shutil.copytree(bridge.root / "history-imports-restored", saved / "restored")
        (saved / "convert.json").write_text(json.dumps(report, indent=2) + "\n")
        (saved / "restore.json").write_text(json.dumps(receipt, indent=2) + "\n")


def wal_capture(bridge, source):
    seed(bridge.contract, source)
    with closing(sqlite3.connect(source / "history.sqlite")) as writer:
        writer.execute("PRAGMA journal_mode=WAL")
        writer.execute("PRAGMA wal_autocheckpoint=0")
        writer.execute("BEGIN IMMEDIATE")
        writer.execute("""INSERT INTO listens(id,listened_at,title,artist,path,track_json)
                        VALUES(17,?,'WAL only','Artist',?,?)""", (TIME + 120, uri(3), json.dumps({"path": uri(3)})))
        before = snapshot(source, independent=True)
        bridge.convert(source, "locked", refused="active SQLite writer")
        assert snapshot(source, independent=True) == before
        writer.commit()
        before = snapshot(source, independent=True)
        assert before["history.sqlite-wal"]["bytes"] > 32
        main_only = bridge.root / "main-only.sqlite"
        shutil.copyfile(source / "history.sqlite", main_only)
        with closing(sqlite3.connect(main_only)) as misleading:
            assert misleading.execute("SELECT count(*) FROM listens").fetchone() == (2,)
        started = monotonic()
        bundle, copy, report = bridge.convert(source, "bundle")
        elapsed = monotonic() - started
        assert report["source"] == {name: digest for name, digest in before.items()
                                    if name != ".synthetic-legacy-bridge"}
        assert snapshot(source, independent=True) == before
        repeat, _, repeated = bridge.convert(source, "same-capture")
        assert repeat.read_bytes() == bundle.read_bytes() and repeated == report
        return bundle, copy, report, elapsed


def refused_sources(bridge):
    older = bridge.root / "older"
    seed(bridge.contract, older, version=18)
    before = snapshot(older)
    bridge.convert(older, "schema18", refused="schema 18 requires a preparatory release")
    assert snapshot(older) == before
    with closing(sqlite3.connect(older / "library.sqlite")) as db, db:
        db.execute("INSERT INTO schema_migrations VALUES (20,?)", (UPDATED,))
    before = snapshot(older)
    bridge.convert(older, "schema20", refused="unsupported schema")
    assert snapshot(older) == before
    missing = bridge.root / "missing"
    seed(bridge.contract, missing)
    (missing / "state.sqlite").chmod(0)
    bridge.convert(missing, "unreadable-state", refused="unreadable input")
    (missing / "state.sqlite").unlink()
    bridge.convert(missing, "missing-state", refused="state.sqlite")
    (missing / "state.sqlite").symlink_to(older / "state.sqlite")
    bridge.convert(missing, "symlink", refused="state.sqlite")
    mislabeled = bridge.root / "mislabeled-history"
    seed(bridge.contract, mislabeled)
    with closing(sqlite3.connect(mislabeled / "history.sqlite")) as db, db:
        db.execute("UPDATE meta SET value='9' WHERE key='schemaVersion'")
    before = snapshot(mislabeled)
    bridge.convert(mislabeled, "mislabeled-history", refused="unsupported history import layout: 9")
    assert snapshot(mislabeled) == before

    duplicate = bridge.root / "duplicate"
    seed(bridge.contract, duplicate)
    with closing(sqlite3.connect(duplicate / "library.sqlite")) as db, db:
        db.execute("INSERT INTO user_track_ratings VALUES (?,?,?)", (uri(1), 70, UPDATED))
    bridge.convert(duplicate, "duplicate-path", refused="duplicate mutable legacy rows")


def authority(bridge, caller, records, ids):
    media = bridge.root / "source" / "media"
    unchanged = snapshot(media)
    key = "musicbrainz-recording:" + MBID
    derived = run(bridge.native, "authority", key).decode().strip()
    assert derived == "recording_435n2cn7mnhjtt9pstqbkqgymp"
    witnesses = [ids[uri(n)]["recording"] for n in (1, 2, 3)]
    assert derived not in [row["id"] for row in bodies(records, "recording")]
    assert {row["state"] for row in bodies(records, "link") if row["to"] == key} == {"candidate"}
    assert not [row for row in bodies(records, "link") if row["relation"] == "same-as"]
    assert [row["value"] for row in bodies(records, "evidence") if row["kind"] == "org.muzaiten.mbid-bucket/1"] == [
        {"key": key, "members": sorted(witnesses), "reasons": ["no-qualified-destination", "no-acceptance-act"]}]
    store = Caller(caller, bridge.root / "authority")
    _, _, local, _ = store.run("init").split()
    picked = [row for row in records if "recording" in row and row["recording"]["id"] in witnesses]
    stated = [row for row in records if "link" in row and row["link"]["to"] == key]
    store.put(*picked, *stated, expected=(1, True))
    for subject in witnesses:
        assert group(store, subject)["canonical"] == subject
    def duration(subject):
        query = {"view": "metadata", "subject": subject}
        view = json.loads(store.run("view", data=put_json(query) + b"\n"))
        return view["fields"].get("duration_ms")

    copies = [dict(id=subject, key=key, duration_ms=duration(subject)) for subject in witnesses]
    absent = bridge.bucket(copies, accept=True)
    assert absent["aliases"] == [] and absent["reasons"] == ["no-qualified-destination"]

    imported = "origin_00000000000000000000000090"
    sourced = {"recording": {"id": derived, "title": "Synthetic authority catalogue title", "duration_ms": 120001}}
    claim = revision(101, derived, key, imported, relation="identified-by")
    witness = {"evidence": {"id": "evidence_00000000000000000000000030", "subject": derived,
                            "at": 0, "origin": imported, "kind": "org.muzaiten.authority-fixture/1",
                            "value": {"key": key, "source": "synthetic authority response"},
                            "method": "observed", "attribution": {}}}
    claim["link"]["cites"] = [witness["evidence"]["id"]]
    authority_file = bridge.root / "authority-response.mlb"
    header = {"format": "mlb", "draft": 6, "version": 1, "profile": "private",
              "generation": "generation_00000000000000000000000042",
              "inventory": {"listeners": [], "histories": [], "playlists": [], "collections": []},
              "coverage": {"current_state": "complete", "causal_history": "complete"}}
    payload = [{"header": header}, sourced, witness, claim]
    authority_file.write_bytes(run(bridge.native, "seal", data=b"\n".join(map(put_json, payload)) + b"\n"))
    source_records = bridge.dump(authority_file)[1:-1]
    assert source_records == payload[1:]
    store.put(*source_records, expected=(2, True))
    store.put(*source_records, expected=(2, False))
    store.get(witness["evidence"]["id"], ("evidence", "-", witness["evidence"]))
    def destination():
        matches = json.loads(store.run("view", data=put_json({
            "view": "identifier-lookup", "identifier": key, "details": True}) + b"\n"))
        qualified = any(match["match"]["canonical"] == derived and match["verified"] for match in matches["matches"])
        return [{"component": derived, "qualified": qualified, "duration_ms": duration(derived)}]

    no_trust = bridge.bucket(copies, destination(), accept=True)
    assert no_trust == absent
    assert link_view(store, derived, key, relation="identified-by", domain="literal")["heads"] == []
    for subject in witnesses:
        assert group(store, subject)["canonical"] == subject

    store.run("trust-user", "grant", imported)
    assert link_view(store, derived, key, relation="identified-by", domain="literal")["heads"] == [claim["link"]["id"]]
    trusted = destination()
    incompatible = bridge.bucket(copies, trusted, accept=True)
    assert incompatible["reasons"] == ["incompatible-duration"] and not incompatible["aliases"], incompatible
    corrected = {"evidence": {"id": "evidence_00000000000000000000000031", "subject": derived,
                              "origin": imported, "at": 1, "method": "observed", "attribution": {},
                              "kind": "catalogue-metadata/1",
                              "value": {"service": "fixture", "item": "track", "key": MBID,
                                        "fields": {"duration_ms": 3001}}}}
    store.put(corrected)
    trusted = destination()
    assert trusted[0]["qualified"] and trusted[0]["duration_ms"] == 3001
    assert bridge.bucket(copies, trusted)["reasons"] == ["no-acceptance-act"]
    accepted = bridge.bucket(copies, trusted, accept=True)
    assert accepted["aliases"] == [[subject, derived] for subject in sorted(witnesses)]
    aliases = [revision(110 + i, left, right, local) for i, (left, right) in enumerate(accepted["aliases"])]
    store.put(*aliases)
    for subject in witnesses:
        assert group(store, subject)["canonical"] == derived

    damaged = [{**copies[0], "duration_ms": 7_001}, *copies[1:]]
    incomplete = [{**copies[0], "duration_ms": None}, *copies[1:]]
    negative = [{**copies[0], "negative": True}, *copies[1:]]
    drift = bridge.bucket(damaged, trusted, accept=True, prior=accepted["aliases"])
    assert drift["retractions"] == accepted["aliases"]
    independent = "recording_00000000000000000000000050"
    human_act = revision(130, *sorted([witnesses[1], independent]), local)
    store.put({"recording": {"id": independent, "title": "Independently chosen destination", "duration_ms": 3002}})
    independent_duration = duration(independent)
    store.put(human_act)
    rival = trusted + [{"component": independent, "qualified": True, "duration_ms": independent_duration}]
    assert bridge.bucket(copies, rival, accept=True)["reasons"] == ["competing-destinations"]
    assert bridge.bucket(negative, trusted, accept=True)["reasons"] == ["standing-negative"]
    assert bridge.bucket(copies, [{**trusted[0], "duration_ms": None}], accept=True)["reasons"] == [
        "missing-duration"]
    malformed = [{**item, "key": "musicbrainz-recording:unknown"} for item in copies]
    assert bridge.bucket(malformed, trusted, accept=True)["reasons"] == ["malformed-key"]
    long_tracks = [{**item, "duration_ms": duration} for item, duration in
                   zip(copies, [200_000, 204_000, 201_000], strict=True)]
    long_anchor = [{**trusted[0], "duration_ms": 200_000}]
    assert bridge.bucket(long_tracks, long_anchor, accept=True)["aliases"] == accepted["aliases"]
    long_tracks[1]["duration_ms"] += 1
    assert bridge.bucket(long_tracks, long_anchor, accept=True)["reasons"] == ["incompatible-duration"]
    for bucket, reasons in ((copies, []), (damaged, ["incompatible-duration"]), (incomplete, ["missing-duration"])):
        expected = bridge.bucket(bucket, trusted, accept=True)
        assert expected["reasons"] == reasons
        for order in permutations(bucket):
            prior = []
            for count in range(1, 4):
                current = bridge.bucket(order[:count], trusted, accept=True, prior=prior)
                assert current["retractions"] == [edge for edge in prior if edge not in current["aliases"]]
                prior = current["aliases"]
            assert {k: v for k, v in current.items() if k != "retractions"} == {
                k: v for k, v in expected.items() if k != "retractions"}, (order, current, expected)

    # A greedy acceptor anchors its first arriving file and never reconsiders
    # it with the prior copies. Different orders retain different wrong links.
    def greedy(order):
        return sorted((item["id"], derived) for item in order
                      if abs(item["duration_ms"] - order[0]["duration_ms"]) <= 3000)
    wrong = [greedy(order) for order in permutations(damaged)]
    want = bridge.bucket(damaged, trusted, accept=True)["aliases"]
    assert want == [] and all(outcome != want for outcome in wrong) and any(order != wrong[0] for order in wrong)
    retractions = [revision(120 + i, row["link"]["from"], derived, local, state="retracted",
                             supersedes=[row["link"]["id"]]) for i, row in enumerate(aliases)]
    store.put(*retractions)
    for subject in witnesses:
        if subject == witnesses[1]:
            assert group(store, subject)["members"] == sorted([subject, independent])
        else:
            assert group(store, subject)["canonical"] == subject
    assert group(store, derived)["members"] == [derived]
    store.get(witness["evidence"]["id"], ("evidence", "-", witness["evidence"]))
    assert snapshot(media) == unchanged
    print("Negative control: per-copy acceptor retained order-dependent aliases")
    check_binding_preview(bridge, caller, records, ids, header, source_records, corrected, media, snapshot)


def private_routes(bridge, original, by_at):
    base = original["delivery"]
    assert not base["route_table_present"] and base["legacy_flags_migrated"]
    lastfm = [row for row in base["rows"] if row["target"] == "lastfm"]
    assert {(row["listen"], row["legacy_marked_sent"]) for row in lastfm} == {
        (by_at[TIME * 1000]["id"], False), (by_at[(TIME + 60) * 1000]["id"], True)}
    assert {(row["listen"], row["same_installation"]) for row in lastfm} == {
        (by_at[TIME * 1000]["id"], "legacy-route"), (by_at[(TIME + 60) * 1000]["id"], "legacy-marked")}
    assert [row["same_installation"] for row in base["rows"] if row["target"] == CUSTOM_DESTINATION
            and row["listen"] == by_at[TIME * 1000]["id"]] == ["needs-local-credential"]
    assert all(row["target"] != "listenbrainz" for row in base["rows"])
    unmarked = bridge.root / "unmigrated-delivery"
    seed(bridge.contract, unmarked)
    with closing(sqlite3.connect(unmarked / "history.sqlite")) as db, db:
        db.execute("DELETE FROM meta WHERE key='deliveriesMigratedFromLegacyFlags'")
    _, _, preview = bridge.convert(unmarked, "delivery-flags")
    assert not preview["delivery"]["legacy_flags_migrated"]
    assert [row["listen"] for row in preview["delivery"]["rows"] if row["target"] == "listenbrainz"] == [
        by_at[(TIME + 60) * 1000]["id"]]
    host = bridge.root / "private-host"
    (host / "state").mkdir(mode=0o700, parents=True)
    source = bridge.root / "scrobble-source"
    seed(bridge.contract, source)
    library = source / "library.sqlite"
    legacy_digest = sha256(SCROBBLE_TOKEN.encode()).hexdigest()
    operated_digest = sha256(b"synthetic-operated-credential").hexdigest()

    def observe(profile, db, action="read"):
        return json.loads(run(bridge.native, "scrobble-fixture", profile, db, action))

    def credential(row, value, *, retained, legacy, backend):
        assert row == {"digest": value, "retained": retained, "legacy_active": legacy,
                       "available": bool(value), "backend": backend}, row

    def retained_token(db):
        with closing(sqlite3.connect(db)) as sql, sql:
            sql.execute("INSERT OR REPLACE INTO app_settings VALUES ('lastfm.sessionKey',?,?)",
                        (SCROBBLE_TOKEN, UPDATED))

    def preview(fixture, label, policy):
        converted, _, report = bridge.convert(fixture, label)
        rows = report["delivery"]["rows"]
        assert report["delivery"]["route_table_present"]
        assert [row["same_installation"] for row in rows if row["target"] == "lastfm"
                and not row["legacy_marked_sent"]] == [policy]
        assert all(row["portable"] == "deferred" for row in rows)
        with closing(sqlite3.connect(fixture / "library.sqlite")) as sql:
            slot = sql.execute("SELECT slot FROM scrobbler_session_routes WHERE id='lastfm'").fetchone()[0]
        decoded = run(bridge.reader, "dump", converted)
        assert all(s.encode() not in decoded for s in (SCROBBLE_TOKEN, "synthetic-operated-credential",
                   PRIVATE_ACCOUNT, "synthetic-private-account", CUSTOM_DESTINATION,
                   "scrobbler_session_routes", "lastfm.sessionKey"))
        assert slot.encode() not in decoded
        assert report["identities"] == original["identities"]
        return slot, converted

    credential(observe(host, library), legacy_digest, retained=True, legacy=True, backend=None)
    credential(observe(host, library, "adopt"), legacy_digest, retained=True, legacy=False, backend="passphrase")
    first, _ = preview(source, "adopted", "protected-slot")
    credential(observe(host, library, "rotate"), operated_digest, retained=True, legacy=False, backend="passphrase")
    second, portable = preview(source, "rotated", "protected-slot")
    assert second != first

    cut = bridge.root / "same-installation.sqlite"
    shutil.copyfile(library, cut)
    credential(observe(host, cut), operated_digest, retained=True, legacy=False, backend="passphrase")
    other = bridge.root / "other-installation"
    (other / "state").mkdir(mode=0o700, parents=True)
    credential(observe(other, cut), "", retained=True, legacy=False, backend="passphrase")
    receipt, _ = bridge.restore(portable, "portable-other-installation")
    assert receipt["operational_routes"] == "deferred"
    assert not list((bridge.root / "portable-other-installation").rglob("vault"))
    assert not list((bridge.root / "portable-other-installation").rglob("library.sqlite"))

    credential(observe(host, library, "disconnect"), "", retained=False, legacy=False, backend=None)
    retained_token(library)
    credential(observe(host, library), "", retained=True, legacy=False, backend=None)
    preview(source, "disconnected", "disconnected")

    credential(observe(host, library, "memory"), operated_digest, retained=True, legacy=False, backend="session-memory")
    credential(observe(host, library), "", retained=True, legacy=False, backend="session-memory")
    preview(source, "memory", "session-only-restart")


def legacy_oracles(bridge, copy):
    report = json.loads(run(bridge.native, "legacy-facts", copy))
    assert report["memberships"] == [
        {"row": 11 + i, "ordinal": i, "title": f"Item {i}", "path": path, "missing": i == 3}
        for i, path in enumerate([uri(1), track(2), track(1), "/synthetic-media/unavailable.wav"])]
    assert report["listens"] == [{"row": row, "at": at, "path": path}
                                 for row, at, path in ((17, TIME + 120, uri(3)), (9, TIME + 60, track(1)), (7, TIME, uri(1)))]
    assert report["playback"] == [{"row": 5, "at": TIME + 1, "source": "saved-queue",
                                   "path": track(2), "previous": uri(1)}]
    assert [row["path"] for row in report["queue"]["tracks"]] == [track(2), uri(1), track(2)]
    assert report["cursor"] == dict(queueId="current", index=1, playNextInsertIndex=3)
    assert [row["path"] for row in report["saved"]["saved"][0]["tracks"]] == [uri(1), track(2)]


def addressed_media(bridge):
    source = bridge.root / "addressed-media"
    seed(bridge.contract, source)
    logical = Path("/synthetic-media/Disc B – Live/07.wav")
    with closing(sqlite3.connect(source / "library.sqlite")) as db, db:
        db.execute("UPDATE tracks SET path=?,parent_dir=? WHERE id=7", (logical.as_uri(), str(logical.parent)))
    observations = source / "observations.json"
    raw = json.loads(observations.read_text())
    previous = next(key for key in raw if key in (track(7), uri(7)))
    raw[str(logical)] = raw.pop(previous)
    observations.write_text(json.dumps(raw))

    # The top-level 07.wav carries the expected tag but belongs to a different location.
    bridge.convert(source, "missing-addressed-media", refused="missing captured media")
    folder = source / "media" / logical.parent.name
    folder.mkdir(mode=0o700)
    shutil.copyfile(source / "media" / "06.wav", folder / logical.name)
    bridge.convert(source, "different-addressed-media", refused="raw rating differs")
    raw[str(logical)]["text"] = "15"
    observations.write_text(json.dumps(raw))
    with closing(sqlite3.connect(source / "library.sqlite")) as db, db:
        db.execute("UPDATE tracks SET rating_0_100=20 WHERE id=7")
    _, _, report = bridge.convert(source, "matched-addressed-media")
    assert list(report["ratings"][logical.as_uri()]["heads"].values()) == [15]


def changed_cut(bridge):
    source = bridge.root / "edited-source"
    seed(bridge.contract, source)
    before, _, original = bridge.convert(source, "before-edit")
    with closing(sqlite3.connect(source / "library.sqlite")) as db, db:
        db.execute("UPDATE tracks SET title='Revised source title' WHERE id=1")
        db.execute("UPDATE user_track_flags SET never_radio=0 WHERE track_path=?", (track(1),))
    with closing(sqlite3.connect(source / "playlists.sqlite")) as db, db:
        db.execute("UPDATE playlist_items SET ordinal=99 WHERE id=11")
    with closing(sqlite3.connect(source / "state.sqlite")) as db, db:
        queue = json.loads(db.execute("SELECT value FROM settings WHERE key='queue.state'").fetchone()[0])
        queue["tracks"][0]["path"] = track(3)
        db.execute("UPDATE settings SET value=? WHERE key='queue.state'", (json.dumps(queue),))
    after, _, changed = bridge.convert(source, "after-edit")
    repeat, _, _ = bridge.convert(source, "same-edit")
    assert after.read_bytes() == repeat.read_bytes() and before.read_bytes() != after.read_bytes()
    first, second = bridge.dump(before), bridge.dump(after)
    assert first[0]["header"]["generation"] != second[0]["header"]["generation"], "different cuts share an export ID"
    assert original["identities"] == changed["identities"]
    for kind in ("evidence", "link", "annotation", "listen"):
        old = {r["id"]: r for r in bodies(first, kind)}
        new = {r["id"]: r for r in bodies(second, kind)}
        common = old.keys() & new.keys()
        assert common and all(old[key] == new[key] for key in common), f"rewritten immutable {kind}"
        if kind in ("listen", "link"):
            assert old == new
        if kind == "annotation":
            assert len(old.keys() - new.keys()) == len(new.keys() - old.keys()) == 1
    saved = [next(section for section in bodies(doc, "section") if section["kind"] == "playlist")
             for doc in (first, second)]
    assert saved[0]["playlist"] == saved[1]["playlist"] and saved[0]["revision"] != saved[1]["revision"]
    old_places, new_places = ({r["id"] for r in bodies(doc, "occurrence")} for doc in (first, second))
    assert len(old_places - new_places) == len(new_places - old_places) == 1
    replaced = next(row for row in bodies(second, "occurrence") if row["id"] in new_places - old_places)
    assert replaced["recording"] == changed["identities"][uri(3)]["recording"]


def reference_parity(bridge, bundle, playlist):
    path = os.environ.get("MUZAITEN_BRIDGE_REFERENCE")
    if not path:
        return
    reference = Path(path)
    check = json.loads(run(reference / "bin/mdcheck", "check", bundle,
                           "--profile", reference / "profiles/org.muzaiten"))
    assert check["format"] == "mlb"
    extract = bridge.root / "reference-extract.mzt"
    run(reference / "bin/mdcheck", "extract", bundle, playlist, extract)
    native = bridge.root / (playlist + ".mzt")
    assert bridge.dump(extract) == bridge.dump(native)
    print("Reference draft-4 reader and extractor agree with native outputs")


def missing_provenance(bridge):
    source = bridge.root / "scan-provenance"
    seed(bridge.contract, source)
    with closing(sqlite3.connect(source / "playlists.sqlite")) as db, db:
        db.execute("ALTER TABLE playlist_items ADD COLUMN scan_missing INTEGER NOT NULL DEFAULT 0")
        db.execute("INSERT INTO schema_migrations VALUES (5,?)", (UPDATED,))
        db.execute("UPDATE playlist_items SET status='missing', scan_missing=1, comment='Bridge private note',"
                   " query='secret search query', source_text='raw source text',"
                   " candidates='[\"/synthetic-media/cand.flac\"]' WHERE id=11")
    bundle, _, _ = bridge.convert(source, "scan-provenance-v5")
    records = bridge.dump(bundle)
    missing_occs = set()
    playlist_id = None
    for sec in bodies(records, "section"):
        if sec["kind"] == "playlist":
            playlist_id = sec["playlist"]
    assert playlist_id
    for item in bodies(records, "occurrence"):
        assert "extensions" not in item, item
        if item["status"] == "missing":
            missing_occs.add(item["id"])
    missing = {}
    for ev in bodies(records, "evidence"):
        if (ev["kind"] == "org.muzaiten.library-row/1"
                and ev["class"] == "private"
                and ev["subject"] in missing_occs
                and ev["value"].get("table") == "playlists.playlist_items"):
            cols = ev["value"]["columns"]
            missing[cols["id"]] = cols["scan_missing"]
    assert missing == {11: 1, 14: 0}, missing
    comments = [a for a in bodies(records, "annotation") if a["kind"] == "comment/1"]
    assert len(comments) == 1 and comments[0]["value"] == "Bridge private note", comments

    # Extract playlist MZT and project under unclassified-only and personal+unclassified.
    priv_mzt = bridge.root / "bridge-privacy.mzt"
    run(bridge.reader, "extract", bundle, playlist_id, priv_mzt)
    for label, flags, expect_comment in (
        ("unclassified", ("--include", "unclassified"), False),
        ("personal-unclassified", ("--include", "personal", "--include", "unclassified"), True),
    ):
        projected = bridge.root / f"bridge-proj-{label}.mzt"
        run(bridge.reader, "project", priv_mzt, projected, *flags)
        run(bridge.reader, projected)
        dumped = bridge.dump(projected)
        text_dump = json.dumps(dumped)
        for forbidden in ("/synthetic-media/", "secret search query", "raw source text",
                          "cand.flac", "org.muzaiten.legacy-occurrence"):
            assert forbidden not in text_dump, (label, forbidden, text_dump)
        for occ in bodies(dumped, "occurrence"):
            assert "extensions" not in occ, (label, occ)
        if expect_comment:
            proj_comments = [a for a in bodies(dumped, "annotation") if a["kind"] == "comment/1"]
            assert len(proj_comments) == 1 and proj_comments[0]["value"] == "Bridge private note", proj_comments
        else:
            assert "Bridge private note" not in text_dump, (label, text_dump)


def restored_file_binding(bridge, bundle, records, report, receipt, placement, copy):
    former = report["identities"][uri(1)]
    media = copy / "media"
    before = snapshot(media)
    carried = next(row for row in bodies(records, "file") if row["id"] == former["file"])
    assert carried["locator"] == uri(1) and carried["size"] == (media / "01.flac").stat().st_size
    affirmations = [row for row in bodies(records, "link") if row["from"] == former["file"]
                    and row["to"] == former["recording"] and row["relation"] == "file-of"]
    assert len(affirmations) == 1 and affirmations[0]["state"] == "accepted"

    def preview(name, generation, selected):
        result = json.loads(run(placement, bridge.root / name, generation, "binding-restore",
                                selected, former["file"], former["recording"]))
        assert result["status"] == "restore-provenance-unknown" and "add" not in result, result
        assert result["bytes"] == 0 and result["heads"] == [affirmations[0]["id"]], result
        assert result["from"] == former["file"] and result["recording"] == former["recording"], result
        return result

    original = preview("restored", receipt["generation"], media)
    assert not original["candidates"], original
    run(bridge.native, "reopen", bridge.root / "restored", receipt["generation"],
        bridge.root / "restored" / "specimen.mlb")
    assert receipt["bundle_sha256"] == sha256(bundle.read_bytes()).hexdigest()
    assert receipt["source_generation"] == records[0]["header"]["generation"]

    # Give the foreign carrier a spelling and a second-resolution signature
    # that agree with a genuinely present observation in a selected root.
    # A portable locator and an exact accepted assertion still lack local
    # placement provenance in the fresh generation.
    forged = bridge.root / "readdressed.mlb"
    present = media / "01.flac"
    portable = []
    for item in records:
        if "trailer" in item:
            continue
        if "file" in item and item["file"]["id"] == former["file"]:
            item = {"file": dict(carried, locator=present.as_uri(),
                                mtime=present.stat().st_mtime_ns // 1_000_000_000)}
        portable.append(item)
    forged.write_bytes(run(bridge.native, "seal", data=b"\n".join(map(put_json, portable)) + b"\n"))
    restored, _ = bridge.restore(forged, "readdressed")
    same_locator = preview("readdressed", restored["generation"], media)
    assert len(same_locator["candidates"]) == 1 and same_locator["candidates"][0]["placement"][0] == "01.flac"
    assert same_locator["candidates"][0]["placement"][1][0] != former["file"], same_locator
    assert same_locator["candidates"][0]["placement"][2][0:2] == [
        carried["size"], present.stat().st_mtime_ns // 1_000_000_000]
    assert snapshot(media) == before
    print("B0 restored file ID and exact carrier affirmation retained; matching foreign locator stayed a candidate")


def main():
    os.umask(0o077)
    native, reader, contract, caller, placement = map(lambda arg: Path(arg).resolve(), sys.argv[1:6])
    history9 = None
    if len(sys.argv) > 6:
        assert len(sys.argv) == 8 and sys.argv[6] == "--history9"
        history9 = Path(sys.argv[7]).resolve()
    with TemporaryDirectory(prefix="legacy-bridge-", dir=native.parent) as scratch:
        root = Path(scratch)
        bridge = Bridge(root, native, reader, contract)
        imported_history(bridge, history9)
        if history9:
            return
        missing_provenance(bridge)
        addressed_media(bridge)
        changed_cut(bridge)
        source = root / "source"
        bundle, copy, report, elapsed = wal_capture(bridge, source)
        records = bridge.dump(bundle)
        legacy_oracles(bridge, copy)
        counts = {name: len(bodies(records, name)) for name in ("recording", "file", "history", "listen", "section",
                                                                "occurrence", "annotation")}
        assert counts == dict(recording=11, file=11, history=2, listen=4, section=3, occurrence=9, annotation=20)
        playlist = sections(bridge, bundle, records, report["identities"])
        by_at = history(records, report["identities"])
        restored, receipt = ratings(bridge, bundle, records, copy, report)
        restored_file_binding(bridge, bundle, records, report, receipt, placement, copy)
        assert len(report["identities"]) == len({x["recording"] for x in report["identities"].values()}) == 11
        refused_sources(bridge)
        authority(bridge, caller, records, report["identities"])
        private_routes(bridge, report, by_at)
        reference_parity(bridge, bundle, playlist)
        if evidence := os.environ.get("MUZAITEN_BRIDGE_EVIDENCE"):
            saved = Path(evidence)
            saved.mkdir(mode=0o700)
            shutil.copyfile(bundle, saved / "specimen.mlb")
            (saved / "convert.json").write_text(json.dumps(report, indent=2) + "\n")
            (saved / "restore.json").write_text(json.dumps(receipt, indent=2) + "\n")
        print(f"Bridge cases 1–16 passed. {counts}; convert {elapsed:.3f}s; "
              f"bundle {bundle.stat().st_size} bytes; restore and reopen {restored:.3f}s")


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--snapshot":
        # Closing any descriptor to an inode releases a process's POSIX
        # locks on it. Hash from a separate process while SQLite holds locks.
        print(json.dumps(snapshot(Path(sys.argv[2]))))
    else:
        main()
