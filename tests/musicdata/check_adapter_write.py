"""Exercise committed annotation edits through independent adapter processes."""

from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
from tempfile import TemporaryDirectory

from check_adapter import body, digest, mzt, occurrence, put_document, records, run
from check_adapter_views import Store
from check_reader import annotation, archive_header, link, row
from check_structure import ALPHABET, Fixture, identity

LISTENER = identity("listener")
OTHER = identity("listener", 2)
ORIGIN = identity("origin")
FOREIGN = identity("origin", 2)
RECORDING = identity("recording")
SECOND = identity("recording", 2)
THIRD = identity("recording", 3)
EDIT = identity("edit")
ALL = {"all": True}
TRUSTED = {"origins": [ORIGIN]}
DEFAULT = dict(listener=LISTENER, subject=RECORDING, kind="rating/1", state="set",
               value=0, origin=ORIGIN, at=50, trust=ALL, edit=EDIT)


def invoke(store, request=None, *, code=0, rule=None, profile=None):
    args = [store.cli, "write", store.state, "-"]
    if profile:
        args.extend(("--profile", profile))
    result = subprocess.run(args, input=json.dumps(request).encode(), capture_output=True, timeout=25)
    assert result.returncode == code, (result.returncode, result.stderr)
    if code:
        assert not result.stdout
        if rule:
            assert result.stderr.decode().strip() == rule, result.stderr
        return
    assert not result.stderr
    return json.loads(result.stdout)


def held(store, control, kind):
    return body(kind, records(run(control, "holdings", store.state)))


def uuid7(identifier, prefix):
    name, suffix = identifier.rsplit("_", 1)
    bits = 0
    for digit in suffix:
        bits = (bits << 5) | ALPHABET.index(digit)
    assert name == prefix and bits >> 76 & 15 == 7 and bits >> 62 & 3 == 2


def release_file(store, number, *rows, listeners=(LISTENER,), histories=(), partial=False):
    header = archive_header("mhm", number, listeners=list(listeners), histories=list(histories))
    if partial:
        header["header"]["coverage"]["causal_history"] = "partial"
    path = store.directory / f"input-{number}.mhm"
    path.write_bytes(store.fixture.document("mhm", header, *rows))
    store.absorb(path)
    return path


def fanout(store, control):
    """An edit keeps concrete keys and all effective grouping edges across alias changes."""
    source = release_file(store, 1, row("recording"), row("recording", 2), row("recording", 3),
                          link(1, RECORDING, SECOND, "same-as", state="accepted"),
                          link(2, RECORDING, SECOND, "same-as", state="accepted"),
                          link(3, RECORDING, THIRD, "same-as", state="accepted"),
                          link(4, SECOND, THIRD, "same-as", state="accepted"),
                          link(5, LISTENER, OTHER, "same-listener", state="accepted"),
                          annotation(1, RECORDING),
                          annotation(2, RECORDING, origin=FOREIGN),
                          annotation(3, SECOND, listener=OTHER),
                          annotation(4, THIRD, kind="test.context/1"),
                          listeners=(LISTENER, OTHER))
    sources = run(control, "sources", store.state)
    request = DEFAULT | {"trust": TRUSTED}
    reply = invoke(store, request)
    left, right = reply["minted"]
    assert reply["edit"] == left["edit"] == right["edit"] == EDIT
    assert (left["listener"], left["subject"]) == (LISTENER, RECORDING)
    assert (right["listener"], right["subject"]) == (OTHER, SECOND)
    assert left["supersedes"] == [identity("annotation")]
    assert right["supersedes"] == [identity("annotation", 3)]
    assert left["cites"] == [identity("link", i) for i in range(1, 6)]
    assert right["cites"] == [left["id"]]
    for entry in (left, right):
        uuid7(entry["id"], "annotation")
    assert run(control, "sources", store.state) == sources
    store.absorb(source)
    snapshot = digest(store.database)
    assert invoke(store, request | {"subject": THIRD, "listener": OTHER}) == reply
    assert digest(store.database) == snapshot
    before = store.view("annotation", listener=LISTENER, subject=RECORDING, kind="rating/1", trust=TRUSTED)
    assert before["current"] == 0 and before["logical"] == [before["heads"]]
    assert identity("annotation", 2) in store.view(
        "heads", record="annotation", key=[LISTENER, RECORDING, "rating/1"])["heads"]

    release_file(store, 2, row("recording"), row("recording", 2), row("recording", 3), *[
        link(6 + i, a, b, relation, state="retracted", supersedes=[identity("link", parent) for parent in parents])
        for i, (a, b, relation, parents) in enumerate((
            (RECORDING, SECOND, "same-as", [1, 2]), (RECORDING, THIRD, "same-as", [3]),
            (SECOND, THIRD, "same-as", [4]), (LISTENER, OTHER, "same-listener", [5]),
        ))
    ], annotation(1, RECORDING), annotation(3, SECOND, listener=OTHER),
                 annotation(4, THIRD, kind="test.context/1"),
                 listeners=(LISTENER, OTHER), partial=True)
    snapshot = digest(store.database)
    assert invoke(store, request | {"subject": SECOND, "listener": OTHER}) == reply
    invoke(store, request | {"subject": THIRD}, code=1, rule="WRITE-EDIT-REUSED")
    invoke(store, request | {"value": 1}, code=1, rule="WRITE-EDIT-REUSED")
    assert digest(store.database) == snapshot

    release_file(store, 3, row("recording"), row("recording", 3),
                 link(10, RECORDING, THIRD, "same-as", state="accepted", supersedes=[identity("link", 7)]),
                 annotation(1, RECORDING), annotation(5, THIRD), partial=True)
    snapshot = digest(store.database)
    assert invoke(store, request | {"subject": THIRD}) == reply
    assert digest(store.database) == snapshot
    assert store.view("heads", record="annotation", key=[LISTENER, THIRD, "rating/1"]) == {
        "heads": [identity("annotation", 5)]
    }


def exact_values(store, control):
    """Exact twin bodies survive export, import and replay. Distinct edit IDs remain distinct acts."""
    release_file(store, 1, row("recording"), annotation(1, RECORDING))
    value = {"$map": [[18446744073709551615, None],
                      [-18446744073709551616, {"$tag": [900, {"$bytes": "fafe"}]}]]}
    # CBOR map key order is canonical, independent of its JSON spelling.
    edit = DEFAULT | {"kind": "test.exact/1", "value": value, "at": -18446744073709551616}
    reply = invoke(store, edit | {"value": {"$map": list(reversed(value["$map"]))}})
    same = invoke(store, edit)
    assert same == reply
    clone = invoke(store, edit | {"edit": identity("edit", 2)})
    assert clone["minted"][0]["id"] != reply["minted"][0]["id"]
    assert clone["minted"][0]["supersedes"] == [reply["minted"][0]["id"]]

    first = invoke(store, {k: v for k, v in DEFAULT.items() if k != "edit"})
    second = invoke(store, {k: v for k, v in DEFAULT.items() if k != "edit"})
    assert first["edit"] != second["edit"]
    for result in (first, second):
        uuid7(result["edit"], "edit")
    preference = dict(listener=LISTENER, subject=RECORDING)
    assert store.view("preference", **preference)["state"] == "unobserved"
    for i, (state, chosen, shown) in enumerate((
        ("set", "like", "set"), ("set", "dislike", "set"), ("cleared", None, "cleared"),
        ("erased", None, "erased"), ("set", {"$withheld": "personal"}, "withheld"),
    ), 3):
        req = DEFAULT | {"kind": "preference/1", "state": state, "edit": identity("edit", i)}
        if state == "set":
            req["value"] = chosen
        else:
            del req["value"]
        invoke(store, req)
        observed = store.view("preference", **preference)
        assert observed["state"] == shown and observed["current"] == (chosen if shown == "set" else None)
    null = DEFAULT | {"kind": "test.null/1", "value": None, "edit": identity("edit", 9)}
    invoke(store, null)
    stored_null, = [rev for rev in held(store, control, "annotation") if rev.get("edit") == null["edit"]]
    assert stored_null["value"] is None
    profiled = DEFAULT | {"kind": "org.muzaiten.no-learn/1", "value": False, "edit": identity("edit", 10)}
    profile_reply = invoke(store, profiled, profile="muzaiten")
    assert invoke(store, profiled, profile="muzaiten") == profile_reply

    select = store.directory / "select.json"
    select.write_text(json.dumps({"listeners": [LISTENER], "histories": []}))
    out = store.directory / "written.mhm"
    run(store.cli, "export-history", store.state, select, "private", out, "--profile", "muzaiten")
    assert body("annotation", records(run(store.cli, "dump", out))) == held(store, control, "annotation")
    received = Store(store.cli, store.fixture, store.directory / "received")
    received.absorb(out)
    snapshot = digest(received.database)
    assert invoke(received, edit) == reply
    assert digest(received.database) == snapshot
    assert received.view("annotation", kind=edit["kind"], **preference)["current"] == value

    incompatible = annotation(300, RECORDING, value=1, kind=edit["kind"], at=edit["at"], edit=EDIT)
    incompatible["annotation"]["id"] = reply["minted"][0]["id"]
    bad = store.fixture_file(9, row("recording"), incompatible)
    for target in (store, received):
        previous = digest(target.database)
        rejected = subprocess.run([store.cli, "import", target.state, bad], capture_output=True, timeout=25)
        assert rejected.returncode == 1 and not rejected.stdout and rejected.stderr.startswith(b"ADAPTER-IMMUTABLE ")
        assert digest(target.database) == previous


def refusals(store, control):
    """Bad requests and incompatible held edits leave the original legacy layout byte-identical."""
    release_file(store, 1, row("recording"), row("recording", 2),
                 annotation(1, RECORDING, value=0, at=50, edit=EDIT),
                 annotation(2, SECOND, value=5, at=50, edit=EDIT),
                 annotation(3, RECORDING, value=0, at=50, edit=identity("edit", 5)))
    original = sqlite3.connect(store.database)
    for version in (2, 1):
        if version == 1:
            original.executescript("DROP TABLE holding_index; DROP INDEX source_release_observations;")
        original.execute(f"PRAGMA user_version={version}")
        original.commit()
        snapshot = digest(store.database)
        invoke(store, DEFAULT, code=1, rule="WRITE-EDIT-REUSED")
        replay = invoke(store, DEFAULT | {"edit": identity("edit", 5)})
        assert replay["minted"][0]["id"] == identity("annotation", 3)
        for trust in (None, {}, [], {"all": 1}, {"all": False}, {"origins": [ORIGIN, ORIGIN]},
                      {"origins": [RECORDING]}, {"origins": [], "all": True}):
            invoke(store, DEFAULT | {"trust": trust}, code=1, rule="WRITE-TRUST")
        invoke(store, {k: v for k, v in DEFAULT.items() if k != "trust"}, code=1, rule="WRITE-TRUST")
        oversized = subprocess.run([store.cli, "write", store.state, "-"], input=b" " * (1 << 20) + b"{}",
                                   capture_output=True, timeout=25)
        assert (oversized.returncode, oversized.stdout, oversized.stderr) == (3, b"", b"RESOURCE-REFUSED\n")
        for bad in ({"value": 101}, {"value": None}, {"state": "cleared"}, {"kind": "bad"},
                    {"edit": None}, {"origin": LISTENER}, {"listener": RECORDING}, {"at": True}):
            invoke(store, DEFAULT | {"edit": identity("edit", 2)} | bad, code=1)
        request = store.directory / "budget.json"
        request.write_text(json.dumps(DEFAULT | {"edit": identity("edit", 3)}))
        for operation in ("write-stage-budget", "write-output-budget"):
            run(control, operation, store.state, request, code=3, rule="RESOURCE-REFUSED")
        assert digest(store.database) == snapshot
        assert original.execute("PRAGMA user_version").fetchone() == (version,)
    invoke(store, DEFAULT | {"edit": identity("edit", 4)})
    assert original.execute("PRAGMA user_version").fetchone() == (3,)
    original.close()


def processes(store, control):
    """Writers serialize on current heads, and a broken reply leaves an exactly replayable edit."""
    release_file(store, 1, row("recording"), annotation(1, RECORDING))
    with ThreadPoolExecutor(max_workers=2) as workers:
        same = list(workers.map(lambda _: invoke(store, DEFAULT), range(2)))
        assert same[0] == same[1]
        edits = list(workers.map(lambda n: invoke(store, DEFAULT | {"edit": identity("edit", n)}), (2, 3)))
    first, second = [r["minted"][0] for r in edits]
    seed = same[0]["minted"][0]["id"]
    assert same[0]["minted"][0]["supersedes"] == [identity("annotation")]
    assert (first["supersedes"], second["supersedes"]) in (([seed], [first["id"]]), ([second["id"]], [seed]))
    read_fd, write_fd = os.pipe()
    os.close(read_fd)
    request = DEFAULT | {"edit": identity("edit", 4)}
    try:
        lost = subprocess.run([store.cli, "write", store.state, "-"], input=json.dumps(request).encode(),
                              stdout=write_fd, stderr=subprocess.PIPE, timeout=25)
    finally:
        os.close(write_fd)
    assert (lost.returncode, lost.stderr) == (2, b"WRITE-RESPONSE-LOST\n")
    persisted, = [rev for rev in held(store, control, "annotation") if rev.get("edit") == request["edit"]]
    snapshot = digest(store.database)
    assert invoke(store, request)["minted"][0]["id"] == persisted["id"]
    assert digest(store.database) == snapshot

    source = store.fixture_file(2, row("recording"), annotation(2, RECORDING))
    with ThreadPoolExecutor(max_workers=2) as workers:
        incoming = workers.submit(store.absorb, source)
        race = workers.submit(invoke, store, DEFAULT | {"edit": identity("edit", 5)})
        incoming.result()
        written = race.result()["minted"][0]
    concurrent = identity("annotation", 2)
    parents = written["supersedes"]
    assert parents in (sorted([persisted["id"], concurrent]), [persisted["id"]])
    heads = [written["id"]] if concurrent in parents else sorted([written["id"], concurrent])
    assert store.view("heads", record="annotation", key=[LISTENER, RECORDING, "rating/1"]) == {"heads": heads}


def listen_scope(store, _):
    """A per-listen write cites the owner's grouping and only active listen aliases."""
    a, b, foreign = (identity("listen", n) for n in range(1, 4))
    actor, peer = (identity("listener", n) for n in (3, 4))
    histories = [identity("history", n) for n in (1, 2, 3)]
    owners = [LISTENER, OTHER, actor]
    release_file(store, 1, *[row("history", i, listener=owner, kind="native") for i, owner in enumerate(owners, 1)],
                 *[row("listen", i, history=history, origin=ORIGIN, witness="native-player",
                       at={"utc": i * 1000, "precision": "second", "anchor": "start"})
                   for i, history in enumerate(histories, 1)],
                 link(1, LISTENER, OTHER, "same-listener", state="accepted"),
                 link(2, actor, peer, "same-listener", state="accepted"),
                 link(3, a, b, "same-listen", state="accepted"),
                 link(4, b, foreign, "same-listen", state="accepted"),
                 listeners=(*owners, peer), histories=histories)
    request = DEFAULT | {"listener": actor, "kind": "excluded/1", "subject": b, "value": {"reason": "manual"}}
    first, = invoke(store, request)["minted"]
    assert first["listener"] == actor and first["subject"] == b
    assert first["cites"] == [identity("link", i) for i in (1, 2, 3)]
    assert invoke(store, request | {"subject": a})["minted"] == [first]
    invoke(store, request | {"subject": foreign}, code=1, rule="WRITE-EDIT-REUSED")


def held_subject_kind(store, _):
    """A locally minted reference must agree with the actual kind of its held target."""
    ext = identity("ext", 1)
    release_file(store, 1, row("recording"), annotation(1, RECORDING),
                 *[{"ext": {"id": uid, "kind": "test.opaque/1", "about": [RECORDING], "value": None}}
                   for uid in (ext, SECOND)])
    before = digest(store.database)
    invoke(store, DEFAULT | {"subject": SECOND}, code=1, rule="ID-KIND")
    assert digest(store.database) == before
    invoke(store, DEFAULT)
    invoke(store, DEFAULT | {"subject": ext, "kind": "test.note/1", "edit": identity("edit", 2)})
    selection = store.directory / "select.json"
    selection.write_text(json.dumps({"listeners": [LISTENER], "histories": "all"}))
    out = store.directory / "result.mhm"
    run(store.cli, "export-history", store.state, selection, "private", out)
    revisions = body("annotation", records(run(store.cli, "dump", out)))
    assert {record["subject"] for record in revisions} == {RECORDING, ext}


def projected_subject_kind(store, _):
    """A later holding may disqualify a previously external canonical or replayed subject."""
    release_file(store, 1, row("recording", 2),
                 link(1, RECORDING, SECOND, "same-as", state="accepted"),
                 link(2, SECOND, THIRD, "same-as", state="accepted"),
                 annotation(1, SECOND, kind="test.note/1"))
    reply = invoke(store, DEFAULT | {"subject": THIRD})
    assert reply["minted"][0]["subject"] == RECORDING
    release_file(store, 2, row("recording", 2), annotation(2, SECOND, kind="test.note/1"),
                 {"ext": {"id": RECORDING, "kind": "test.opaque/1", "about": [SECOND], "value": None}})
    before = digest(store.database)
    # Replay, fanout to the previous rating, and canonical fallback for a fresh kind.
    invoke(store, DEFAULT | {"subject": SECOND}, code=1, rule="ID-KIND")
    invoke(store, DEFAULT | {"subject": SECOND, "edit": identity("edit", 2)}, code=1, rule="ID-KIND")
    invoke(store, DEFAULT | {"subject": THIRD, "kind": "test.other/1", "edit": identity("edit", 3)},
           code=1, rule="ID-KIND")
    assert digest(store.database) == before


def concrete_subject(store, _):
    """An alternate held track keeps its concrete key and a proposal supplies no heads."""
    first, other, missing = (identity("track", n) for n in (1, 2, 3))
    for i, track in enumerate((first, other), 1):
        release_file(store, i, row("release", media=[{"position": 1, "tracks": [{"id": track, "position": 1}]}]),
                     link(i, first, missing if i == 1 else other, "same-as", state="accepted"),
                     annotation(i, track, kind="test.track/1", value="observed"))
    request = DEFAULT | {"kind": "preference/1", "subject": other, "value": "dislike"}
    chosen, = invoke(store, request)["minted"]
    assert chosen["subject"] == other and chosen["supersedes"] == []
    unheld, = invoke(store, request | {"subject": missing, "edit": identity("edit", 2)})["minted"]
    # The component already has a trusted head on the concrete held track.
    assert unheld["subject"] == other and unheld["supersedes"] == [chosen["id"]]
    fallback, = invoke(store, request | {"subject": missing, "kind": "test.fallback/1",
                                         "edit": identity("edit", 3)})["minted"]
    assert fallback["subject"] == first and fallback["supersedes"] == []

    base = put_document(store.fixture, store.directory, "base.mzt", "mzt",
                        mzt(), row("recording"), occurrence(1))
    proposal = put_document(store.fixture, store.directory, "proposal.mzt", "mzt",
                            mzt(), row("recording"), row("recording", 2),
                            link(3, RECORDING, SECOND, "same-as", state="accepted"),
                            annotation(3, SECOND, value=0, at=50, edit=identity("edit", 4)),
                            occurrence(2, recording=SECOND))
    store.absorb(base)
    assert run(store.cli, "import", store.state, proposal) == b'{"outcome":"proposal"}\n'
    result, = invoke(store, DEFAULT | {"edit": identity("edit", 4)})["minted"]
    assert result["subject"] == RECORDING and result["supersedes"] == [] and "cites" not in result


def held_occurrence_subject(store, _):
    """Held MZT occurrences live in places and keep their concrete subject key on initial writes."""
    o1, o2, o3, o4 = (identity("occurrence", n) for n in (1, 2, 3, 4))
    absorbed = put_document(
        store.fixture, store.directory, "occ-base.mzt", "mzt",
        mzt(), row("recording"),
        link(1, o1, o2, "same-as", state="accepted"),
        link(2, o2, o3, "same-as", state="accepted"),
        link(3, o2, o4, "same-as", state="accepted"),
        occurrence(2),
    )
    store.absorb(absorbed)
    # Held o2 must not fall back to unheld canonical o1.
    written, = invoke(store, DEFAULT | {"subject": o2, "kind": "test.place/1",
                                        "value": "on-held", "edit": identity("edit", 1)})["minted"]
    assert written["subject"] == o2 and written["supersedes"] == []
    # Unheld o3 for a fresh kind falls back to canonical o1.
    fallback, = invoke(store, DEFAULT | {"subject": o3, "kind": "test.place-fallback/1",
                                         "value": "on-unheld", "edit": identity("edit", 2)})["minted"]
    assert fallback["subject"] == o1 and fallback["supersedes"] == []
    # Proposal-only o4 is not in places and falls back to canonical o1.
    proposal = put_document(
        store.fixture, store.directory, "occ-proposal.mzt", "mzt",
        mzt(), row("recording"),
        occurrence(4),
    )
    assert run(store.cli, "import", store.state, proposal) == b'{"outcome":"proposal"}\n'
    prop_write, = invoke(store, DEFAULT | {"subject": o4, "kind": "test.place-proposal/1",
                                           "value": "on-proposal", "edit": identity("edit", 3)})["minted"]
    assert prop_write["subject"] == o1 and prop_write["supersedes"] == []
    # Occurrence lookup joins identities to places using both primary keys.
    with sqlite3.connect(store.database) as db:
        plan = [
            row[3]
            for row in db.execute(
                "EXPLAIN QUERY PLAN SELECT p.raw FROM identities i JOIN places p "
                "ON p.playlist=i.owner AND p.id=i.id WHERE i.id=?1 LIMIT 1",
                (o2,),
            ).fetchall()
        ]
    assert any("SEARCH i USING PRIMARY KEY" in step for step in plan), plan
    assert any("SEARCH p USING PRIMARY KEY" in step for step in plan), plan
    assert not any("SCAN" in step for step in plan), plan


if __name__ == "__main__":
    cli, codec, control = sys.argv[1:]
    fixture = Fixture(codec)
    with TemporaryDirectory(prefix="mdm-adapter-write-") as path:
        root = Path(path)
        for exercise in (fanout, exact_values, refusals, processes, listen_scope, concrete_subject,
                         held_subject_kind, projected_subject_kind, held_occurrence_subject):
            exercise(Store(cli, fixture, root / exercise.__name__), control)
