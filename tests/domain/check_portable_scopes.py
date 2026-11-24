"""Check private scoped exports and recover held proposals from published MLBs."""

from copy import deepcopy
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "musicdata"))
from check_reader import archive_header, places, row
from check_structure import Fixture, header, identity

ctl, pair, core, native, codec = map(Path, sys.argv[1:6])
specimen = Path(sys.argv[6]) if len(sys.argv) > 6 else None
legacy = Path(sys.argv[7]) if len(sys.argv) > 7 else None
fixture = Fixture(codec)


def run(*command, env=None, code=0):
    result = subprocess.run(command, env=env, text=True, capture_output=True, timeout=45)
    assert result.returncode == code, (command, result)
    return result.stdout


def document(path, carrier, *rows):
    path.write_bytes(fixture.document(carrier, *rows))
    run(native, path)
    return path


def dump(path, bases=()):
    ancestry = [value for base in bases for value in ("--base", base)]
    return [json.loads(line) for line in run(native, "dump", path, *ancestry, "--profile", "muzaiten").splitlines()]


def start(root, initializer=pair):
    root.mkdir(mode=0o700)
    generation = run(core, "mint").strip()
    run(initializer, root, generation, "init")
    return root / "data/generations" / generation / "core.sqlite", dict(
        os.environ, MUZAITEN_STATE_ROOT=str(root), MUZAITEN_STORE_GENERATION=generation)


def cli(env, *command, code=0, executable=ctl):
    return json.loads(run(executable, "--json", *command, env=env, code=code))


def extension(kind, target, value, number=None):
    body = {"kind": kind, "class": "personal", "about": [target], "value": value}
    if number is not None:
        body["id"] = identity("ext", number)
    return {"ext": body}


def playlist_header(number, **fields):
    result = header("mzt")
    result["header"].update(playlist=identity("playlist", number), **fields)
    return result


def archive(env, verb, folder, label):
    point = cli(env, "checkpoint", verb, folder)
    lineage = [point[key] for key in ("installation", "core_origin", "history_origin")]
    assert cli(None, "checkpoint", "verify", folder, *lineage)["segments"] == point["segments"]
    paths = [folder / "_".join(lineage) / (entry["generation"] + ".mlb") for entry in point["segments"]]
    if specimen:
        specimen.mkdir(mode=0o700, parents=True, exist_ok=True)
        for path in paths:
            shutil.copyfile(path, specimen / path.name)
        (specimen / f"{label}.json").write_text(json.dumps(point, indent=2) + "\n")
    return paths


def payloads(rows, suffix):
    return [(r["ext"]["about"], r["ext"]["value"]) for r in rows if "ext" in r
            and r["ext"]["kind"] == f"org.muzaiten.recovery-{suffix}/1"]


def check(tmp):
    dbpath, env = start(tmp / "profile")
    notes, identified = [], []
    for index in (1, 2):
        recording, playlist = identity("recording", index), identity("playlist", index)
        track, order = row("recording", index, title=f"Track {index}"), places(recording, index)
        first = playlist_header(index, name=f"Set {index}", revision=identity("revision", index))
        note = extension("example.selection/1", playlist, {"text": "same anonymous passage"})
        marked = extension("example.disclosure/1", playlist, {"text": "literal payload"}, index)
        marked["ext"]["extensions"] = {"$withheld": "unclassified"}
        source = document(tmp / f"set-{index}.mzt", "mzt", first, track, *order, marked, note)
        assert cli(env, "import", source)["playlists"] == 1
        notes.append(note)
        if index == 1:
            first["header"].update(description="Disclosed collection", visibility="unlisted")
            order[0]["occurrence"]["source"] = {"remark": "disclosed source passage"}
            marked = deepcopy(marked)
            marked["ext"]["extensions"] = {"example.fields": {"text": "disclosed value"}}
            refined = document(tmp / "refined.mzt", "mzt", first, track, *order, marked, note)
            receipt = cli(env, "import", refined)
            assert receipt["playlists"] == 1 and receipt["proposals"] == 0, receipt
            forged = deepcopy(marked)
            forged["ext"]["value"] = "conflicting meaning"
            conflict = document(tmp / "conflict.mzt", "mzt", first, track, *order, forged)
            refused = cli(env, "import", conflict, code=1)
            assert refused["error"].startswith("ADAPTER-IMMUTABLE"), refused
        identified.append(marked)

    for index in (1, 2):
        listener, history, listen, recording = (identity(kind, index)
                                               for kind in ("listener", "history", "listen", "recording"))
        note = extension("example.selection/1", listen, {"text": "same anonymous passage"})
        body = [archive_header("mhm", index, listeners=[listener], histories=[history]),
                row("recording", index), row("history", index, listener=listener, kind="native"),
                row("listen", index, history=history, origin=identity("origin"),
                    at={"utc": 1000, "anchor": "start", "precision": "millisecond"},
                    recording=recording, witness="native-player"), note]
        assert cli(env, "import", document(tmp / f"history-{index}.mhm", "mhm", *body))["listens"] == 1
        notes.append(note)

    settings = {"ext": {"kind": "example.settings/1", "class": "private", "value": "inert-setting-sentinel"}}
    secrets = {"ext": {"kind": "org.muzaiten.recovery-secret-store/1", "class": "private",
                       "about": [identity("recording")], "value": "inert-secret-store-sentinel"}}
    cli(env, "import", document(tmp / "donor.mlb", "mlb", archive_header("mlb", 90), row("recording"), settings, secrets))
    for index in (1, 2):
        for carrier, noun, owner, note in (("mzt", "playlist", identity("playlist", index), notes[index-1]),
                                           ("mhm", "history", identity("listener", index), notes[index+1])):
            for sharing in (False, True):
                output = tmp / f"{sharing}-{noun}-{index}.{carrier}"
                cli(env, "export", noun, owner, output, *(["--sharing"] if sharing else []))
                rows = dump(output)
                assert [r for r in rows if r in notes] == ([] if sharing else [note]), (owner, sharing, rows)
                if noun == "playlist" and not sharing:
                    assert [r for r in rows if r in identified] == [identified[index-1]]
                    if index == 1:
                        head = rows[0]["header"]
                        assert head["description"] == "Disclosed collection" and head["visibility"] == "unlisted"
                        place, = [r["occurrence"] for r in rows if "occurrence" in r]
                        assert place["source"] == {"remark": "disclosed source passage"}

    folder = tmp / "checkpoints"
    folder.mkdir(mode=0o700)
    expected = {}
    for number in (91, 92):
        incoming = playlist_header(1, revision=identity("revision", number),
                                   base_revision=identity("revision", 99), name=f"Stale {number}")
        order = places(identity("recording"), number)
        stale = document(tmp / f"stale-{number}.mzt", "mzt", incoming, row("recording"), *order)
        result = cli(env, "import", stale)
        assert result["playlists"] == 0 and result["proposals"] == 1, result
        proposals = cli(env, "proposals", identity("playlist"))["orders"]
        proposal = next(p for p in proposals if p["revision"] == identity("revision", number))
        held = cli(env, "proposals", identity("playlist"), proposal["digest"])["occurrences"]
        assert [p["occurrence"] for p in held] == [identity("occurrence", number)]
        expected[proposal["digest"]] = (incoming["header"], order[0]["occurrence"])
        chain = archive(env, "advance", folder, f"capture-{number}")
        if specimen:
            shutil.copyfile(stale, specimen / stale.name)
        assert len(chain) == number - 90
        rows = dump(chain[-1], chain[:-1])
        assert {r["digest"] for _, r in payloads(rows, "portable-order-proposal")} == {proposal["digest"]}
        if number == 91:
            assert all(note in rows for note in notes + identified)
            passages = payloads(rows, "portable-passage")
            assert {r["carrier"] for _, r in passages} == {"mzt", "mhm"}
            assert sum(r["body"]["kind"] == "example.selection/1" for _, r in passages) == 5
            assert any(r["scope"].get("playlist") == identity("playlist") for _, r in passages)
            assert any(r["scope"].get("selection", {}).get("listeners") == [identity("listener", 2)]
                       for _, r in passages)

    compact, = archive(env, "compact", folder, "compact")
    for sharing in (False, True):
        output = tmp / f"bundle-{sharing}.mlb"
        cli(env, "export", "library", output, *(["--sharing"] if sharing else []))
        rows = dump(output)
        assert not [r for r in rows if "ext" in r and r["ext"]["kind"].startswith("org.muzaiten.recovery-")]
        assert not any(s in json.dumps(rows) for s in ("inert-setting-sentinel", "inert-secret-store-sentinel"))
        assert sum(note in rows for note in notes + identified) == (0 if sharing else 6)
    with sqlite3.connect(f"{dbpath.as_uri()}?mode=ro", uri=True) as db:
        assert db.execute("SELECT count(*) FROM ops_portable_inert WHERE kind='ext'").fetchone() == (2,)
        assert db.execute("SELECT count(*) FROM ops_observation_identity").fetchone() == (0,)
        assert db.execute("SELECT count(*) FROM principal_trust").fetchone() == (1,)
    _, receiver = start(tmp / "ordinary-receiver")
    assert cli(receiver, "import", compact)["proposals"] == 0
    assert cli(receiver, "proposals", identity("playlist"))["orders"] == []
    ordinary = tmp / "ordinary-reopened.mzt"
    cli(receiver, "export", "playlist", identity("playlist"), ordinary)
    assert [r["occurrence"]["id"] for r in dump(ordinary) if "occurrence" in r] == [identity("occurrence")]
    shutil.rmtree(tmp / "profile")
    rows = dump(compact)
    proposals = payloads(rows, "portable-order-proposal")
    for digest, (original_header, original_occurrence) in expected.items():
        records = sorted((p for about, p in proposals if about == [identity("playlist")] and p["digest"] == digest),
                         key=lambda p: p["sequence"])
        assert [(r["sequence"], r["record"]) for r in records] == [(-1, "header"), (0, "occurrence")]
        assert records[0]["body"] == original_header and records[0]["carrier"] == "mzt"
        assert records[0]["segment"] == digest
        assert records[1]["body"] == original_occurrence
        assert original_occurrence["id"] not in [r["occurrence"]["id"] for r in rows if "occurrence" in r]
    print("Scoped private exports, same-order disclosure, rejected conflict and source-free proposal recovery passed")


def history_refinement(tmp):
    corpus = Path(__file__).resolve().parents[1] / "musicdata" / "contract.tar.gz"
    with tarfile.open(corpus, "r:gz") as archive:
        full = [json.loads(line) for line in archive.extractfile("vectors/valid/history-full/doc.mzt.jsonl")][:-1]
    full[0]["header"]["revision"] = identity("revision", 2)
    first = next(i for i, row in enumerate(full) if "revision" in row)
    full.insert(first + 1, {"revision": {"id": identity("revision", 2), "cause": "reorder",
                                        "sort": "title", "order": [[0, 1]]}})
    orders = deepcopy([row for row in full if next(iter(row)) in ("header", "recording", "occurrence", "revision")])
    orders[0]["header"]["history"] = "orders"
    opening = next(row["revision"] for row in orders if "revision" in row)
    opening["cause"] = "snapshot"
    del opening["version"]
    complete = document(tmp / "full.mzt", "mzt", *full)
    for compatible in (True, False):
        # A different opening retains a different undo history behind the same current revision.
        opening["id"] = identity("revision", 1 if compatible else 77)
        profile = tmp / str(compatible)
        _, env = start(profile)
        slim = document(tmp / "orders.mzt", "mzt", *orders)
        cli(env, "import", slim)
        receipt = cli(env, "import", complete)
        assert receipt["proposals"] == (0 if compatible else 1), receipt
        output = tmp / f"saved-{compatible}.mzt"
        cli(env, "export", "playlist", identity("playlist"), output)
        expected = full if compatible else orders
        actual = dump(output)[:-1]
        assert actual[0]["header"]["history"] == expected[0]["header"]["history"]
        assert actual[1:] == expected[1:]


def upgrade(tmp):
    dbpath, env = start(tmp / "legacy", legacy / "test_domain_paired_caller")
    old = extension("example.old/1", identity("playlist"), "legacy inert passage")
    rows = [header("mzt"), row("recording"), *places(identity("recording"), 1)]
    listed = document(tmp / "before-upgrade.mzt", "mzt", *rows, old)
    baseline = legacy / "muzaitenctl"
    assert cli(env, "import", listed, executable=baseline)["playlists"] == 1
    listener, history, listen = (identity(k) for k in ("listener", "history", "listen"))
    old_history = extension("example.old/1", listen, "legacy history passage")
    mhm = document(tmp / "old-history.mhm", "mhm", archive_header("mhm", listeners=[listener], histories=[history]),
                   row("recording"), row("history", listener=listener, kind="native"),
                   row("listen", history=history, origin=identity("origin"), witness="native-player",
                       recording=identity("recording"), at={"utc": 1000, "anchor": "start", "precision": "millisecond"}),
                   old_history)
    assert cli(env, "import", mhm, executable=baseline)["listens"] == 1
    with sqlite3.connect(f"{dbpath.as_uri()}?mode=ro", uri=True) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (17,)
        inert = db.execute("SELECT * FROM ops_portable_inert WHERE kind='ext'").fetchall()
        assert len(inert) == 2
    current = extension("example.new/1", identity("playlist"), "new verified source")
    assert cli(env, "import", document(tmp / "after-upgrade.mzt", "mzt", *rows, current))["proposals"] == 0
    output = tmp / "upgraded.mzt"
    cli(env, "export", "playlist", identity("playlist"), output)
    result = dump(output)
    assert current in result and old in result
    history_export = tmp / "upgraded.mhm"
    cli(env, "export", "history", listener, history_export)
    assert old_history in dump(history_export)
    with sqlite3.connect(f"{dbpath.as_uri()}?mode=ro", uri=True) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (19,)
        assert db.execute("SELECT * FROM ops_portable_inert WHERE kind='ext'").fetchall() == inert
        assert db.execute("SELECT count(*) FROM ops_portable_extension_source").fetchone() == (3,)
        assert db.execute("SELECT hex(scope) FROM ops_portable_scope WHERE carrier='mhm'").fetchall() == [("A0",)]
    print("Schema 17 upgrade recovered two verified passages and left the unknown History source selection empty")


with TemporaryDirectory(prefix="v3-portable-") as scratch:
    tmp = Path(scratch)
    check(tmp)
    history_refinement(tmp)
    if legacy:
        upgrade(tmp)
