"""Qualify Core's installed trust, original keys, and reversible projections."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import ExitStack, closing
import gzip
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_core import Caller, decoded, ext, ident, lines, ready, recording
from check_reader import annotation, link
from check_structure import identity
from compare_core import execute


A, B, C, D = [ident("recording", n) for n in range(1, 5)]
L, M = [ident("listener", n) for n in range(1, 3)]
FOREIGN = ident("origin", 2)
LINK = lambda n: identity("link", n)
ANN = lambda n: identity("annotation", n)


def revision(n, left, right, origin, *, relation="same-as", state="accepted", **kwargs):
    return link(n, left, right, relation, origin=origin, state=state, **kwargs)


def annotate(n, subject, origin, **kwargs):
    row = annotation(n, subject, origin=origin, **kwargs)
    if row["annotation"]["state"] != "set":
        del row["annotation"]["value"]
    return row


def heads(output):
    rows = [line.split() for line in output.splitlines()]
    return {"heads": [row[1] for row in rows if row[0] == "head"],
            "diagnostics": [dict(rule=row[0], id=row[1], parent=row[2]) for row in rows if row[0] != "head"]}


def link_view(store, left, right, *policy, relation="same-as", domain="entity"):
    first, *rows = store.run("heads-link", left, relation, domain, right, *policy).splitlines()
    state, negative = first.split()
    return heads("\n".join(rows)) | {"state": state, "negative": negative == "1"}


def unpack_group(output):
    canonical, *rows = [line.split() for line in output.splitlines()]
    return {"canonical": canonical[1], "members": [row[1] for row in rows if row[0] == "member"],
            "inert": [dict(key=row[1:4], reason=row[4]) for row in rows if row[0] == "inert"]}


def group(store, subject, *policy, relation="same-as"):
    return unpack_group(store.run("canonical", relation, subject, *policy))


def read_annotations(store, subject, *policy):
    return heads(store.run("heads-annotation", L, subject, "rating/1", *policy))


def migration(caller, root, old_binary):
    """A refused schema stamp rolls back its DDL and keeps the schema-one caller usable."""
    raw = gzip.decompress((tests / "fixtures/core-v1.sqlite.gz").read_bytes())
    seed = root / "schema-v1.sqlite"
    seed.write_bytes(raw)
    with sqlite3.connect(f"file:{seed}?immutable=1", uri=True) as db:
        baseline = dict(db.execute("SELECT name,sql FROM sqlite_schema WHERE sql IS NOT NULL"))
        generation = db.execute("SELECT local_generation FROM core_meta").fetchone()[0]
    db.close()
    store = Caller(caller, root / "upgrade", generation)
    store.file.parent.mkdir(parents=True)
    store.file.write_bytes(raw)
    stale = Caller(old_binary, store.root, generation) if old_binary else None
    meta = store.run("meta")
    record_id = ident("recording", 7)
    original = store.run("get", record_id)
    _, _, origin, frontier = meta.split()
    assert frontier == "2" and store.run("trust", origin) == "own"

    def contents():
        with closing(sqlite3.connect(store.file)) as db:
            return {name: db.execute(f"SELECT * FROM {name}").fetchall() for name, ddl in baseline.items()
                    if ddl.startswith("CREATE TABLE")}
    old_rows = contents()
    store.run("canonical", "same-as", record_id, error="migration-required")
    for _ in range(2):
        store.run("writer-upgrade-reject", error="storage not authorized")
        assert store.run("get", record_id) == original
        assert contents() == old_rows
        with sqlite3.connect(store.file) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (1,)
            assert dict(db.execute("SELECT name,sql FROM sqlite_schema WHERE sql IS NOT NULL")) == baseline
        db.close()
        if stale:
            assert stale.run("writer") == meta
    if stale:
        stale.put(recording(7, title="Conflicting observation"), expected=(2, False),
                  env={"I47_ORIGIN": ident("origin", 9)})
        stale.put(recording(8), expected=(3, True))
        meta = stale.run("meta")
        old_rows = contents()

    with ExitStack() as readers:
        def start(command):
            return readers.enter_context(subprocess.Popen(command, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE, stderr=subprocess.PIPE))

        held = start(store.command("graph-snapshot", "same-as", record_id))
        assert ready(held) == meta
        old_reader = start(stale.command("snapshot", record_id)) if stale else None
        if old_reader:
            assert ready(old_reader) == meta
        with ThreadPoolExecutor(2) as pool:
            assert list(pool.map(lambda _: store.run("writer"), range(2))) == [meta, meta]
        assert int.from_bytes(store.file.read_bytes()[60:64], "big") == 1, "reader must pin the old WAL"
        assert group(store, record_id)["members"] == [record_id]
        if stale:
            stale.run("meta", error="unknown-schema")
        if old_reader:
            output, error = old_reader.communicate(b"\n", timeout=8)
            assert old_reader.returncode == 0 and not error
            assert output.decode().splitlines() == [original, meta]
        output, error = held.communicate(b"\n", timeout=8)
        assert held.returncode == 1 and not output and error.startswith(b"migration-required"), (output, error)
    assert store.run("writer") == meta and store.run("get", record_id) == original
    assert contents() == old_rows
    assert store.run("trust", origin) == "own"
    with sqlite3.connect(store.file) as db:
        assert db.execute("PRAGMA user_version").fetchone() == (23,)
        assert db.execute("PRAGMA foreign_key_check").fetchall() == []
    db.close()
    assert int.from_bytes(store.file.read_bytes()[60:64], "big") == 23
    if stale:
        stale.run("meta", error="unknown-schema")
    assert not (store.root / "data" / "current-generation").exists()


def causal(store):
    """Late and cyclic parents are model facts. Only an admitted child retires directly."""
    _, _, own, _ = store.run("init").split()
    d = annotate(3, A, own, state="cleared", at=-(1 << 64), supersedes=[ANN(2)], cites=[LINK(8)])
    p = annotate(1, A, own, at=(1 << 64) - 1)
    c = annotate(2, A, FOREIGN, at=3, supersedes=[ANN(1)])
    x = annotate(4, A, own, supersedes=[ANN(5)])
    y = annotate(5, B, own, supersedes=[ANN(6)])
    z = annotate(6, B, FOREIGN, supersedes=[ANN(5)])
    store.put(d, recording(1), recording(2), expected=(1, True))
    assert read_annotations(store, A)["heads"] == [ANN(3)]
    store.put(c, expected=(2, True), env={"I47_ORIGIN": own})
    store.put(p, expected=(3, True))
    assert read_annotations(store, A)["heads"] == [ANN(1), ANN(3)]
    assert read_annotations(store, A, "all")["heads"] == [ANN(3)]
    assert read_annotations(store, A, "selected", FOREIGN)["heads"] == [ANN(2)]
    assert read_annotations(store, A, "selected")["heads"] == []
    assert store.run("trust", FOREIGN) == "none"
    assert store.run("trust-user", "grant", FOREIGN).splitlines() == [
        "committed 4 1", "keys 0 1", f"trust {FOREIGN} trusted"]
    assert read_annotations(store, A)["heads"] == [ANN(3)]
    assert store.run("trust-user", "grant", FOREIGN).splitlines() == ["committed 4 0", "keys 0 0"]
    assert store.run("trust-user", "revoke", FOREIGN).splitlines() == [
        "committed 5 1", "keys 0 1", f"trust {FOREIGN} untrusted"]
    assert read_annotations(store, A)["heads"] == [ANN(1), ANN(3)]
    assert store.run("trust-user", "revoke", FOREIGN).splitlines() == ["committed 5 0", "keys 0 0"]
    assert store.run("trust-user", "grant", own).splitlines() == ["committed 6 1", "keys 0 0"]
    assert store.run("trust-user", "revoke", own).splitlines() == ["committed 7 1", "keys 0 0"]
    assert store.run("trust", own) == "own"
    store.put(x, expected=(8, True))
    assert read_annotations(store, A)["diagnostics"] == []
    store.put(y, z, expected=(9, True))
    assert read_annotations(store, A)["diagnostics"] == [
        dict(rule="CLAIM-CROSS-KEY", id=ANN(4), parent=ANN(5))]
    assert read_annotations(store, B)["diagnostics"] == [
        dict(rule="CLAIM-CYCLE", id=ANN(5), parent=ANN(6)),
        dict(rule="CLAIM-CYCLE", id=ANN(6), parent=ANN(5))]
    assert read_annotations(store, B, "selected")["diagnostics"] == read_annotations(store, B)["diagnostics"]
    assert decoded(store.run("get", ANN(1)))[0][2]["at"] == (1 << 64) - 1
    assert decoded(store.run("get", ANN(3)))[0][2]["at"] == -(1 << 64)
    store.put(annotate(7, B, own, edit=ident("edit")), annotate(8, B, own), expected=(10, True))
    assert read_annotations(store, B)["heads"] == [ANN(5), ANN(7), ANN(8)]
    store.put(d, p, c, x, y, z, expected=(10, False))
    with sqlite3.connect(store.file) as db:
        assert db.execute("SELECT count(*) FROM cites").fetchone() == (1,)
        assert db.execute("SELECT count(*) FROM annotation WHERE edit_rid IS NOT NULL").fetchone() == (1,)
    db.close()

    late_set = annotate(10, B, own, listener=M, at=99)
    clear = annotate(11, B, own, listener=M, state="cleared", at=1, supersedes=[ANN(10)])
    child = revision(10, A, B, own, supersedes=[LINK(11)])
    parent = revision(11, A, C, own)
    store.put(clear, child, expected=(11, True))
    assert link_view(store, A, B)["diagnostics"] == []
    store.put(late_set, parent, expected=(12, True))
    assert heads(store.run("heads-annotation", M, B, "rating/1"))["heads"] == [ANN(11)]
    assert link_view(store, A, B)["diagnostics"] == [
        dict(rule="CLAIM-CROSS-KEY", id=LINK(10), parent=LINK(11))]
    store.run("heads-link", A, "same-as", "entity", B, "selected", *([FOREIGN] * 8193),
              error="resource-refused")


def overlapping_trust(store):
    """The user basis cannot remove trust supplied by explicit private restore authority."""
    store.run("init")
    with sqlite3.connect(store.file) as db:
        row = db.execute("INSERT INTO identity(public_id,required_kind) VALUES(?,'origin')", (FOREIGN,)).lastrowid
        db.execute("INSERT INTO principal_trust VALUES(?,'predecessor')", (row,))
    db.close()
    store.put(recording(1), annotate(1, A, FOREIGN), expected=(1, True))
    assert read_annotations(store, A)["heads"] == [ANN(1)]
    assert store.run("trust-user", "grant", FOREIGN).splitlines() == ["committed 2 1", "keys 0 0"]
    assert store.run("trust-user", "revoke", FOREIGN).splitlines() == ["committed 3 1", "keys 0 0"]
    assert read_annotations(store, A)["heads"] == [ANN(1)] and store.run("trust", FOREIGN) == "none"


def trust_without_core_revisions(store):
    """An effective origin change remains observable with no Core keys to reproject."""
    store.run("init")
    assert store.run("trust-user", "grant", FOREIGN).splitlines() == [
        "committed 1 1", "keys 0 0", f"trust {FOREIGN} trusted"]
    assert store.run("trust-user", "grant", FOREIGN).splitlines() == ["committed 1 0", "keys 0 0"]
    assert store.run("trust-user", "revoke", FOREIGN).splitlines() == [
        "committed 2 1", "keys 0 0", f"trust {FOREIGN} untrusted"]


def aliases(store):
    """A lost bridge invalidates both remnants, including a former dissolved component."""
    _, _, own, _ = store.run("init").split()
    ab, bc = revision(1, A, B, own), revision(2, B, C, own)
    negative = revision(3, A, C, FOREIGN, state="rejected")
    bridge = revision(4, B, C, own, state="retracted", supersedes=[LINK(2)])
    lr = revision(5, L, M, own, relation="same-listener")
    stored = store.run("put-graph", data=lines([bc, negative, ab, lr, recording(1), recording(2)]))
    assert stored.splitlines() == ["committed 1 1", "keys 4 0", *["same-as " + r for r in (A, B, C)],
                                   *["same-listener " + r for r in (L, M)]]
    assert group(store, B)["members"] == [A, B, C]
    assert link_view(store, A, C)["state"] == "inactive"
    assert link_view(store, A, C, "all")["state"] == "rejected"
    assert group(store, M, relation="same-listener")["members"] == [L, M]
    assert group(store, B, "selected")["members"] == [B]
    assert group(store, B, "all") == {"canonical": B, "members": [B], "inert": [
        dict(key=[A, "same-as", B], reason="contradicted"), dict(key=[A, "same-as", C], reason="negative"),
        dict(key=[B, "same-as", C], reason="contradicted")]}
    grant = store.run("trust-user", "grant", FOREIGN)
    assert grant.splitlines() == ["committed 2 1", "keys 1 0", f"trust {FOREIGN} trusted",
                                  *["same-as " + r for r in (A, B, C)]]
    assert group(store, B) == group(store, B, "all")

    with subprocess.Popen(store.command("graph-snapshot", "same-as", B), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as reader:
        assert ready(reader).split()[-1] == "2"
        previous = group(store, B)
        change = store.run("put-graph", data=lines([bridge]))
        assert change.splitlines()[2:] == ["same-as " + r for r in (A, B, C)]
        assert group(store, B)["members"] == [A, B]
        assert group(store, C)["members"] == [C]
        output, error = reader.communicate(b"\n", timeout=8)
        assert reader.returncode == 0 and not error and unpack_group(output.decode()) == previous
    reopened = group(store, C)
    merge = revision(6, B, C, own, supersedes=[LINK(4)])
    candidate = revision(7, C, D, own, state="candidate")
    history = annotate(22, ident("listen"), own, kind="excluded/1", value={"reason": "manual"})
    store.put(merge, history, error="wrong-owner")
    store.put(merge, cmd="put-publish-cancel", error="cancelled")
    with subprocess.Popen(store.command("put-publish-stall"), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as writer:
        try:
            writer.stdin.write(lines([merge]))
            writer.stdin.close()
            assert ready(writer) == "uncommitted"
            assert group(store, C) == reopened
        finally:
            writer.kill()
        assert writer.wait(timeout=8) < 0
    assert store.run("meta").split()[-1] == "3"
    store.get(LINK(6), None)
    assert group(store, C) == reopened
    store.put(candidate, merge, expected=(4, True))
    assert group(store, C)["members"] == [C] and group(store, D)["members"] == [D]
    assert link_view(store, C, D)["state"] == "candidate"
    store.put(revision(8, A, C, FOREIGN, state="retracted", supersedes=[LINK(3)]), expected=(5, True))
    assert group(store, C)["members"] == [A, B, C]
    assert group(store, M, relation="same-listener")["members"] == [L, M]
    store.put(revision(9, L, M, own, state="retracted", relation="same-listener", supersedes=[LINK(5)]),
              expected=(6, True))
    assert group(store, M, relation="same-listener")["members"] == [M]
    assert group(store, C)["members"] == [A, B, C]

    alt = Caller(store.executable, store.root.parent / "reverse", store.generation)
    alt.run("init")
    for origin in (own, FOREIGN):
        alt.run("trust-user", "grant", origin)
    alt.put(recording(1), recording(2), bridge, expected=(3, True))
    alt.put(negative, bc, expected=(4, True))
    alt.put(ab, expected=(5, True))
    assert group(alt, B)["members"] == [A, B]
    assert group(alt, C) == reopened

    store.put(revision(50, ident("listen"), ident("listen", 2), own, relation="same-listen"), error="wrong-owner")
    store.put(revision(51, C, D, own), env={"I47_MZT": "1"}, error="unheld")
    store.put(annotate(50, D, own), error="unheld")
    store.put(revision(52, A, ident("work"), own, relation="performs"), error="unheld")


def authority(store):
    """Only qualifying accepted evidence ranks an ID and disclosures can move the representative."""
    _, _, own, _ = store.run("init").split()
    authority_id = "recording_435n2cn7mnhjtt9pstqbkqgymp"
    code = "musicbrainz-recording:00000000-0000-4000-8000-000000000001"
    alias = revision(1, A, authority_id, own)
    strong = revision(2, authority_id, code, FOREIGN, relation="identified-by")
    opaque = revision(3, A, B, own, relation="unknown.opaque/1")
    opaque["link"]["extensions"] = {"example.edge": {"$tag": [60000, [LINK(91), C]]}}
    claim = revision(4, A, code, own, relation="identified-by")
    store.put(alias, opaque, claim, recording(1), expected=(1, True))
    assert group(store, A)["members"] == [A, authority_id] and group(store, A)["canonical"] == A
    assert link_view(store, A, B, relation="unknown.opaque/1", domain="literal")["heads"] == [LINK(3)]
    store.run("heads-link", A, "unknown.opaque/1", "entity", B, error="rejected")
    store.put(strong, error="unheld")
    bogus = ext(A, {"identifier": code}, id=authority_id)
    store.put(bogus, error="rejected ID-KIND")
    store.put({"recording": {"id": authority_id}}, strong, expected=(2, True))
    assert group(store, A)["canonical"] == A and group(store, A, "all")["canonical"] == authority_id
    store.run("trust-user", "grant", FOREIGN)
    assert group(store, A)["canonical"] == authority_id
    store.run("trust-user", "revoke", FOREIGN)
    assert group(store, A)["canonical"] == A

    marker = {"$withheld": "private"}
    hidden = revision(5, A, authority_id, own, supersedes=[LINK(1)],
                      sensitivity=marker, private_derived=marker)
    full = revision(5, A, authority_id, own, supersedes=[LINK(1)],
                    sensitivity="private-derived", private_derived=A)
    store.put(hidden, expected=(5, True))
    assert group(store, A)["canonical"] == A
    store.put(full, expected=(6, True))
    assert group(store, A)["canonical"] == authority_id
    store.get(LINK(5), ("link", "-", full["link"]))
    opposite = revision(6, A, authority_id, own, sensitivity="private-derived", private_derived=authority_id)
    store.put(opposite, expected=(7, True))
    assert group(store, A)["inert"] == [dict(key=[A, "same-as", authority_id], reason="no-canonical")]
    assert group(store, authority_id)["members"] == [authority_id]
    neg = revision(7, A, authority_id, own, state="rejected")
    store.put(neg, expected=(8, True))
    assert link_view(store, A, authority_id) == {
        "heads": [LINK(5), LINK(6), LINK(7)], "diagnostics": [], "state": "conflicted", "negative": True}
    assert group(store, A)["inert"] == []
    false_authority = Caller(store.executable, store.root.parent / "false-authority")
    false_authority.run("init")
    false_authority.put(recording(1), bogus, expected=(1, True))
    false_authority.put(strong, error="rejected ID-KIND")
    false_authority.put(alias, error="rejected ID-KIND")
    assert group(false_authority, A, "all")["members"] == [A]

    verification = Caller(store.executable, store.root.parent / "verification")
    verification.run("init")
    verification.run("trust-user", "grant", own)
    verification.run("trust-user", "grant", FOREIGN)
    verification.put(recording(1), {"recording": {"id": authority_id}}, alias, expected=(3, True))
    assert group(verification, A)["canonical"] == A
    verification.put(strong, expected=(4, True))
    assert group(verification, A)["canonical"] == authority_id
    private_key = revision(21, authority_id, code, FOREIGN, relation="identified-by",
                           supersedes=[LINK(2)], sensitivity=marker, private_derived=marker)
    verification.put(private_key, expected=(5, True))
    assert group(verification, A)["canonical"] == authority_id
    private_key["link"].update(sensitivity="private-derived", private_derived=authority_id)
    verification.put(private_key, expected=(6, True))
    assert group(verification, A)["canonical"] == A
    verification.put(revision(22, authority_id, code, FOREIGN, relation="identified-by", supersedes=[LINK(21)]))
    assert group(verification, A)["canonical"] == authority_id
    verification.put(revision(23, authority_id, code, FOREIGN, relation="identified-by",
                              state="retracted", supersedes=[LINK(22)]))
    assert group(verification, A)["canonical"] == A


def corpus(caller, native, archive, root, reference):
    """Feed the pinned passage records to Core and compare the public projected values."""
    scenarios = ("alias-continuity", "alias-negative-all-axes", "alias-two-axis-retract",
                 "canonical-authority", "cycle-across-documents", "trust-chain-no-bridge")
    queries = 0
    with tarfile.open(archive, "r:gz") as source:
        registry = json.load(source.extractfile("schema/registry.json"))
        for name in scenarios:
            directory = root / name
            directory.mkdir()
            prefix = f"conformance/scenarios/{name}/"
            scenario = json.load(source.extractfile(prefix + "scenario.json"))
            store = Caller(caller, directory / "core")
            adapter = directory / "adapter"
            engines = [([native], adapter)]
            if reference:
                engines += [([reference, "refimpl"], directory / "ref")]
            for command, state in engines:
                execute(command, "init", state)
            store.run("init")
            keys = set()
            bodies = {}

            def assertion_key(row):
                if "annotation" in row:
                    b = row["annotation"]
                    return ("annotation", b["listener"], b["subject"], b["kind"])
                if "link" in row:
                    b = row["link"]
                    return ("link", b["from"], b["relation"], b["to"])
                return None

            def inspect(kind, first, second, third, policy):
                if kind == "annotation":
                    return heads(store.run("heads-annotation", first, second, third, *policy))
                domain = "entity" if second in registry["relations"] and second != "identified-by" else "literal"
                return link_view(store, first, third, *policy, relation=second, domain=domain)

            def ask(request):
                path = directory / "request.json"
                path.write_text(json.dumps(request))
                return [json.loads(execute(command, "view", state, path)) for command, state in engines]

            for step in scenario["steps"]:
                if "import" in step:
                    document = directory / step["import"]
                    document.write_bytes(source.extractfile(prefix + step["import"]).read())
                    for command, state in engines:
                        execute(command, "import", state, document)
                    selection = []
                    for line in execute([native], "dump", document).splitlines():
                        row = json.loads(line)
                        kind, body = next(iter(row.items()))
                        if kind not in ("artist", "work", "release_group", "release", "recording",
                                        "listing", "connection", "file", "artwork", "link", "annotation"):
                            continue
                        if kind in ("link", "annotation") and (
                            body.get("relation") == "same-listen"
                            or body.get("from", body.get("subject", "")).startswith(("listen_", "history_"))
                        ):
                            continue
                        selection.append(row)
                        key = assertion_key(row)
                        if key:
                            keys.add(key)
                            bodies[body["id"]] = body
                    store.put(*selection, env={"I47_MZT": "1"} if document.suffix == ".mzt" else {})
                    for kind, *key in sorted(keys):
                        outputs = ask(dict(view="heads", record=kind, key=key))
                        actual = inspect(kind, *key, ("all",))
                        assert all(actual["heads"] == output["heads"] for output in outputs), (name, key, actual)
                        if kind == "link":
                            states = {bodies[head]["state"] for head in outputs[0]["heads"]}
                            expected = ("accepted" if states == {"accepted"} else "conflicted" if "accepted" in states
                                        else "rejected" if "rejected" in states else "candidate" if "candidate" in states
                                        else "inactive")
                            assert (actual["state"], actual["negative"]) == (expected, "rejected" in states)
                        queries += 1
                    continue
                request = step.get("view")
                if not request or request["view"] not in ("heads", "canonical", "diagnostics"):
                    continue
                if request.get("subject", "").startswith("listen_"):
                    continue
                trust = request.get("trust", {"all": True})
                policy = ("selected", *trust["origins"]) if "origins" in trust else ("all",)
                match request["view"]:
                    case "heads":
                        actual = {"heads": inspect(request["record"], *request["key"], policy)["heads"]}
                    case "canonical":
                        member = request["subject"]
                        relation = "same-listener" if member.startswith("listener_") else "same-as"
                        actual = group(store, member, *policy, relation=relation)
                    case "diagnostics":
                        diagnostics = [d for key in keys for d in inspect(*key, policy)["diagnostics"]]
                        actual = {"diagnostics": sorted(diagnostics, key=lambda d: (d["rule"], d["id"], d["parent"]))}
                assert actual == step["expect"], (name, request, actual)
                assert all(output == actual for output in ask(request)), (name, request)
                queries += 1
    assert queries >= 7
    print(f"{len(scenarios)} pinned scenarios, {queries} Core/native comparable queries"
          + (", corrected reference matched" if reference else ""))


def check(caller, native, archive, old_binary=None, reference=None):
    with TemporaryDirectory(prefix="mzt-core-graph-") as location:
        root = Path(location)
        migration(caller, root, old_binary)
        for test in (causal, overlapping_trust, trust_without_core_revisions, aliases, authority):
            test(Caller(caller, root / test.__name__))
        corpus(caller, native, archive, root, reference)


if __name__ == "__main__":
    check(*(Path(arg).resolve() for arg in sys.argv[1:]))
