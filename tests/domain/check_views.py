"""Compare production Core reads against committed facts and independent view implementations."""

from contextlib import closing
import gzip
import json
import os
from pathlib import Path
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_core import Caller, current_core_schema_version, lines, ready
from check_reader import annotation, archive_header, link, row
from check_structure import Fixture, identity
from check_adapter import put_document
from check_adapter_library_views import evidence, held_observation
from compare_core import execute

A, B, C, D = [identity("recording", n) for n in range(1, 5)]
L, M, N = [identity("listener", n) for n in range(1, 4)]
O, P = [identity("origin", n) for n in range(1, 3)]
TRACK = identity("track")
MB = "musicbrainz-recording:abcdef00-0000-4000-8000-000000000001"
CODE = "isrc:USABC1200001"
MARK = {"$withheld": "unclassified"}
ALL = {"all": True}
TRUSTED = {"origins": [O]}
SELECT = {"policy": "rating-active/1"}
ANN = lambda n: identity("annotation", n)
LINK = lambda n: identity("link", n)
EVIDENCE = lambda n: identity("evidence", n)
EDIT = lambda n: identity("edit", n)


def ask(store, request, command="view", error=None):
    output = store.run(command, data=lines([request]), error=error)
    return json.loads(output) if output else None


def rating(subject=A, listener=L, **fields):
    return dict(view="annotation", subject=subject, listener=listener, kind="rating/1", selection=SELECT, **fields)


def preference(subject=A, listener=L, **fields):
    return dict(view="preference", subject=subject, listener=listener, **fields)


def act(number, subject, **kwargs):
    result = annotation(number, subject, **kwargs)
    if result["annotation"]["state"] != "set":
        del result["annotation"]["value"]
    return result


class Comparison:
    def __init__(self, caller, fixture, native, reference, directory):
        directory.mkdir()
        self.directory = directory
        self.native = native
        self.fixture = fixture
        self.core = Caller(caller, directory / "core")
        self.core.run("init")
        self.oracles = [([native], directory / "native")]
        if reference:
            self.oracles.append(([reference, "refimpl"], directory / "python"))
        for command, state in self.oracles:
            execute(command, "init", state)
        self.comparisons = 0

    def ingest(self, document, selected=None):
        for command, state in self.oracles:
            execute(command, "import", state, document)
        if selected is None:
            selected = [json.loads(line) for line in execute([self.native], "dump", document).splitlines()]
            selected = [entry for entry in selected if next(iter(entry)) not in
                        {"header", "trailer", "history", "listen", "occurrence", "checkpoint", "operation"}]
        self.core.put(*selected, env={"I47_MZT": "1"} if document.suffix == ".mzt" else {})

    def passage(self, number, *facts, partial=False):
        groups = ("artist", "work", "release_group", "release", "recording", "listing", "connection",
                  "file", "artwork", "evidence", "link", "annotation", "ext")
        selected = sorted(facts, key=lambda r: (groups.index(next(iter(r))), next(iter(r.values())).get("id", "")))
        listeners = {r["annotation"]["listener"] for r in facts if "annotation" in r}
        for r in facts:
            if "link" in r and r["link"]["relation"] == "same-listener":
                listeners.update(r["link"][key] for key in ("from", "to"))
        header = archive_header("mhm", number, listeners=sorted(listeners))
        if partial:
            header["header"]["coverage"]["causal_history"] = "partial"
        document = put_document(self.fixture, self.directory, f"passage-{number}.mhm", "mhm", header, *selected)
        self.ingest(document, selected)

    def compare(self, request, expected=None):
        request = dict(request)
        request.setdefault("trust", ALL)
        path = self.directory / "request.json"
        path.write_text(json.dumps(request))
        actual = ask(self.core, request)
        for command, state in self.oracles:
            oracle = json.loads(execute(command, "view", state, path))
            assert actual == oracle, (self.directory.name, request, actual, oracle)
        if expected is not None:
            assert actual == expected, (request, actual, expected)
        self.comparisons += 1
        return actual


def corpus(caller, fixture, native, archive, reference, root):
    names = ("cites-coherent-sibling", "cites-unverifiable", "identifier-distinct-subjects",
             "identifier-multiple-codes", "identifier-unaccepted", "metadata-null", "metadata-priority",
             "preference-clear", "preference-negative", "preferred-identifier-ambiguity",
             "rating-active-policy", "rating-album-isolation", "rating-cleared", "rating-concrete-representative",
             "rating-concurrent", "rating-foreign-listener", "rating-independent-equal", "sources-state-table")
    count = 0
    with tarfile.open(archive, "r:gz") as contract:
        for name in names:
            prefix = f"conformance/scenarios/{name}/"
            scenario = json.load(contract.extractfile(prefix + "scenario.json"))
            suite = Comparison(caller, fixture, native, reference, root / name)
            for step in scenario["steps"]:
                if "import" in step:
                    document = suite.directory / step["import"]
                    document.write_bytes(contract.extractfile(prefix + step["import"]).read())
                    suite.ingest(document)
                elif "view" in step and step["view"]["view"] in {
                    "annotation", "preference", "citation", "sources", "identifiers",
                    "identifier-lookup", "preferred-identifier", "metadata"
                }:
                    suite.compare(step["view"], step["expect"])
            count += suite.comparisons

        suite = Comparison(caller, fixture, native, reference, root / "artwork")
        document = suite.directory / "artwork.mzt"
        document.write_bytes(contract.extractfile("vectors/valid/artwork-pairwise-triple/doc.mzt").read())
        suite.ingest(document)
        keys = [json.loads(line)["link"] for line in execute([native], "dump", document).splitlines()
                if "similar-cover" in line.decode()]
        shared = ({keys[0]["from"], keys[0]["to"]} & {keys[1]["from"], keys[1]["to"]}).pop()
        end = ({keys[0]["from"], keys[0]["to"]} - {shared}).pop()
        suite.compare(dict(view="similar-covers", subject=end), {"artworks": [shared]})
        suite.compare(dict(view="similar-covers", subject=end, trust={"origins": []}), {"artworks": []})
        count += suite.comparisons
    print(f"Pinned: {count} exact queries across {len(names)} scenarios and the direct-cover vector", flush=True)


def personal(caller, fixture, native, reference, root):
    suite = Comparison(caller, fixture, native, reference, root)
    alias = link(1, A, B, "same-as", state="accepted")
    listeners = link(2, L, M, "same-listener", state="accepted")
    suite.passage(1, row("recording"), row("recording", 2), row("recording", 3), row("recording", 4),
                  alias, listeners, act(1, A, at=10, value=88), act(2, B, listener=M, at=10, value=88),
                  act(3, B, listener=N, at=20, value=99),
                  act(4, A, kind="preference/1", value="dislike"),
                  act(5, D, value=0, at=-(1 << 64)), act(6, D, state="cleared", at=0),
                  act(7, B, listener=M, kind="preference/1", value=MARK, at=50),
                  act(90, C, kind="comment/1", value="Context"))
    first = suite.compare(rating())
    assert first["logical"] == [[ANN(1)], [ANN(2)]] and first["active"]["decided_by"] == "id"
    assert first["foreign"] == [dict(listener=N, head=ANN(3), value=99)]
    assert suite.compare(rating(D))["active"] == dict(state="set", value=0, revision=ANN(5), decided_by="number-over-clear")
    assert suite.compare(preference())["state"] == "withheld"
    assert suite.compare(preference(D))["state"] == "unobserved"

    # The edit has projections on both axes. The first held projection also
    # cites a pending sibling. A later single-key edit retires the whole act.
    suite.passage(2, row("recording"), alias, listeners,
                  act(8, A, at=50, value=40, edit=EDIT(1), supersedes=[ANN(1)], cites=[LINK(1), ANN(9)]),
                  partial=True)
    assert suite.compare(rating())["conflict"]
    assert suite.compare(dict(view="citation", revision=ANN(8)))["missing"] == [ANN(9)]
    suite.passage(3, row("recording", 2), alias, listeners,
                  act(9, B, listener=M, at=50, value=40, edit=EDIT(1),
                      supersedes=[ANN(2)], cites=[LINK(81)]), partial=True)
    fanout = suite.compare(rating())
    assert fanout["logical"] == [[ANN(8), ANN(9)]] and fanout["active"]["value"] == 40
    assert suite.compare(dict(view="citation", revision=ANN(8)))["missing"] == [LINK(81)]
    details = ask(suite.core, rating(trust=ALL, details=True))
    assert [(r["listener"], r["subject"], r["at"]) for r in details["revisions"]] == [(L, A, 50), (M, B, 50)]
    assert details["representatives"] == [ANN(9)] and details["foreign"][0]["revision"]["origin"] == O

    suite.passage(4, row("recording"), act(10, A, state="cleared", at=1, supersedes=[ANN(8)]), partial=True)
    lowered = suite.compare(rating())
    assert lowered["heads"] == [ANN(10), ANN(9)] and lowered["logical"] == [[ANN(10)]]
    assert lowered["active"] == dict(state="cleared", value=None, revision=ANN(10), decided_by="causal")
    assert ask(suite.core, rating(trust=ALL, details=True))["logically_retired"] == [ANN(9)]

    # Coherence includes every admitted sibling of the edit, even across
    # disconnected subjects. A competing value invalidates the edit globally.
    suite.passage(5, row("recording", 3), act(11, C, value=41, at=50, edit=EDIT(1)))
    invalid = suite.compare(rating())
    assert invalid["logical"] == [[ANN(10)], [ANN(9)]]
    assert ask(suite.core, rating(trust=ALL, details=True))["incoherent_edits"] == [EDIT(1)]
    assert suite.compare(dict(view="citation", revision=ANN(8)))["missing"] == []

    retract = link(8, L, M, "same-listener", state="retracted", supersedes=[LINK(2)])
    suite.passage(6, retract, partial=True)
    split = suite.compare(rating())
    assert split["logical"] == [[ANN(10)]] and [f["head"] for f in split["foreign"]] == [ANN(9), ANN(3)]
    assert suite.compare(preference())["current"] == "dislike"
    assert suite.compare(preference(B, M))["state"] == "withheld"
    suite.passage(7, row("recording"), act(91, A, kind="comment/1", value="Context"),
                  link(9, A, B, "same-as", state="retracted", supersedes=[LINK(1)]), partial=True)
    assert suite.compare(rating())["foreign"] == []
    assert suite.compare(dict(view="citation", revision=ANN(8)))["ineffective"] == [LINK(1)]
    assert suite.compare(rating(B, M))["active"]["value"] == 40

    suite.passage(8, row("recording", 3), act(12, C, listener=M, at=(1 << 64) - 1, value=22),
                  act(13, C, listener=M, origin=P, at=1, value=60, supersedes=[ANN(12)]),
                  act(14, C, listener=M, at=2, value=15, supersedes=[ANN(13)]), partial=True)
    assert suite.compare(rating(C, M))["active"]["value"] == 15
    view = suite.compare(rating(C, M, trust=TRUSTED))
    assert ANN(12) in view["heads"] and view["active"]["value"] == 22 and view["active"]["decided_by"] == "time"
    assert suite.compare(rating(C, M, trust={"origins": []}))["active"]["state"] == "none"
    suite.core.run("trust-user", "grant", O)
    installed = ask(suite.core, rating(C, M))
    assert installed == view
    suite.core.run("trust-user", "grant", P)
    assert ask(suite.core, rating(C, M))["active"]["value"] == 15
    with closing(sqlite3.connect(suite.core.file)) as db, db:
        db.execute("""INSERT INTO principal_trust SELECT rid,'predecessor'
                    FROM identity WHERE public_id=?""", (O,))
    assert "trust " not in suite.core.run("trust-user", "revoke", O)
    suite.core.run("trust-user", "revoke", P)
    assert ask(suite.core, rating(C, M)) == installed
    # Each rejected edit cohort disagrees on one independent field.
    edits = (
        {"origin": P}, {"at": 5}, {"kind": "comment/1", "value": "Other kind"},
        {"state": "erased"}, {},
    )
    subjects = []
    facts = []
    for index, variant in enumerate(edits):
        left, right, other = [identity("recording", 100 + index * 3 + j) for j in range(3)]
        anchor = left if index == 4 else other
        subjects.append(left)
        facts.extend([{"recording": {"id": x}} for x in {left, right, anchor}])
        group = EDIT(100 + index)
        facts.extend([link(100 + index, left, right, "same-as", state="accepted"),
                      act(100 + index * 3, left, **dict(value=55, at=4, edit=group)),
                      act(101 + index * 3, right, **dict(value=55, at=4, edit=group)),
                      act(102 + index * 3, anchor, **(dict(value=55, at=4, edit=group) | variant))])
    suite.passage(9, *facts)
    for index, subject in enumerate(subjects):
        current = suite.compare(rating(subject))
        assert len(current["logical"]) == (3 if index == 4 else 2)
        if index == 0:
            assert len(suite.compare(rating(subject, trust=TRUSTED))["logical"]) == 1

    # Two valid key-local edges become a logical cycle only after aliasing.
    # Both acts must survive, and the later timestamp still decides display.
    left, right = [identity("recording", i) for i in (150, 151)]
    first, second = EDIT(150), EDIT(151)
    suite.passage(10, row("recording", 150), row("recording", 151),
                  link(150, left, right, "same-as", state="accepted"),
                  act(151, left, value=17, at=9, edit=first),
                  act(152, right, value=12, at=3, edit=second),
                  act(153, left, value=12, at=3, edit=second, supersedes=[ANN(151)]),
                  act(154, right, value=17, at=9, edit=first, supersedes=[ANN(152)]))
    cycle = suite.compare(rating(left))
    assert cycle["logical"] == [[ANN(153)], [ANN(154)]] and cycle["active"]["value"] == 17

    print(f"Personal: {suite.comparisons} generated dual-oracle queries", flush=True)


def catalogue(caller, fixture, native, reference, root):
    suite = Comparison(caller, fixture, native, reference, root)
    # Authority identity derives from the canonical namespace key.
    import hashlib
    alphabet = "0123456789abcdefghjkmnpqrstvwxyz"
    uuid = bytearray(hashlib.sha256(MB.encode()).digest()[:16])
    uuid[6] = (uuid[6] & 15) | 128
    uuid[8] = (uuid[8] & 63) | 128
    raw = int.from_bytes(uuid, "big")
    authority = "recording_" + "".join(alphabet[(raw >> shift) & 31] for shift in range(125, -1, -5))
    artist, release = identity("artist"), identity("release")
    file, listing = identity("file"), identity("listing")
    credits = [{"artist": artist, "name": "Second", "join": " & "}, {"artist": artist, "name": "First"}]
    private = {"$withheld": "private"}
    recs = [row("recording", title="Held"), row("recording", 2), {"recording": {"id": authority}}]
    graph = [link(1, A, authority, "same-as", state="accepted"), link(2, TRACK, A, "plays-recording", state="accepted"),
             link(3, file, TRACK, "file-of", state="accepted"), link(4, listing, A, "listing-of", state="accepted"),
             link(5, authority, MB, "identified-by", state="accepted"), link(6, B, MB, "identified-by", state="accepted", origin=P),
             link(7, A, "ISRC:us-abc-12-00001", "identified-by")]
    suite.passage(1, *recs, row("artist", name="People"),
                  row("release", media=[dict(position=1, tracks=[dict(id=TRACK, position=1,
                                                                      title="Nested", credits=credits)])]),
                  row("file", locator="/synthetic/file"), row("listing", service="demo", key="same", scope="public"),
                  *graph, act(1, A, cites=[LINK(2), LINK(4), EVIDENCE(7)]),
                  act(2, TRACK, kind="comment/1", value="track", cites=[LINK(3)]),
                  act(3, B), act(4, authority),
                  held_observation(1, A, dict(title="Track view", identifiers=[CODE]), item="track", supplier="Supplier A", at=5),
                  held_observation(2, A, dict(title="Album view", version="Deluxe"), item="album", supplier="Supplier B", at=5),
                  held_observation(3, A, dict(title=None), at=9),
                  held_observation(4, A, dict(title=MARK), item="track", at=10),
                  held_observation(5, TRACK, dict(identifiers=[CODE]), item="track"),
                  evidence(6, A, "private-metadata/1", dict(source={"file": file}, fields={"title": "Private"}), at=0),
                  evidence(7, A, "authority-resolution/1", dict(requested=MB, outcome="same", resolved=MB)))
    pref = dict(view="preferred-identifier", subject=A, namespaces=["musicbrainz-recording"])
    lookup = dict(view="identifier-lookup", identifier=MB.upper())
    listed = suite.compare(dict(view="sources", recording=A))
    assert listed["sources"] == [file, listing]
    suite.core.run("trust-user", "grant", O)
    with closing(sqlite3.connect(suite.core.file)) as db:
        assert db.execute("SELECT canonical FROM ops_source_group").fetchall() == [(authority,)]
    assert suite.compare(lookup)["state"] == "ambiguous"
    assert suite.compare(pref)["state"] == "ambiguous"
    assert suite.compare(pref | {"trust": TRUSTED})["handle"] == MB
    assert ask(suite.core, pref | {"trust": TRUSTED, "details": True})["verified"]
    assert suite.compare(dict(view="identifier-lookup", identifier="ISRC:us-abc-12-00001"))["stated"] == [EVIDENCE(1), EVIDENCE(5)]
    assert suite.compare(dict(view="identifier-lookup", identifier="UPC:036000291452"))["identifier"] == "barcode:0036000291452"
    assert suite.compare(dict(view="identifiers", subject=A))["stated"]["isrc"][CODE] == [EVIDENCE(1), EVIDENCE(5)]
    assert suite.compare(dict(view="metadata", subject=TRACK))["fields"]["credits"] == credits
    metadata = dict(view="metadata", subject=A)
    track = dict(service="demo", item="track", key="same")
    plain = dict(service="demo", key="same")
    assert suite.compare(metadata | {"sources": [track, plain]})["fields"] == {"title": "Track view", "version": "Deluxe"}
    assert suite.compare(metadata | {"sources": [plain, track]})["fields"]["title"] is None
    assert suite.compare(metadata | {"sources": [{"file": file}]})["fields"]["title"] == "Private"
    assert suite.compare(metadata)["conflicts"]["title"] == [EVIDENCE(n) for n in (1, 2, 3, 6)]
    observations = ask(suite.core, metadata | {"details": True, "trust": ALL})["observations"]
    assert observations[0]["source"] == track and observations[0]["supplier"] == "Supplier A"
    assert observations[1]["supplier"] == "Supplier B" and observations[3]["fields"]["title"] == MARK
    sourced = ask(suite.core, dict(view="sources", recording=A, details=True, trust=ALL))["sources"]
    assert sourced[0]["private"] and not sourced[1]["private"]
    assert sourced[0]["bindings"] == [dict(target=TRACK, links=[LINK(3)], plays=[LINK(2)])]

    marked = link(8, authority, MB, "identified-by", state="accepted", supersedes=[LINK(5)],
                  sensitivity=private, private_derived=private)
    suite.passage(2, {"recording": {"id": authority}}, marked, act(8, authority), partial=True)
    still_verified = suite.compare(pref | {"trust": TRUSTED})
    assert still_verified["canonical"] == authority
    found = ask(suite.core, pref | {"trust": TRUSTED, "details": True})
    assert found["verified"] and found["preferred"]["links"] == [LINK(8)]
    concrete = link(8, authority, MB, "identified-by", state="accepted", supersedes=[LINK(5)],
                    sensitivity="private-derived", private_derived=authority)
    suite.passage(3, {"recording": {"id": authority}}, concrete, act(9, authority), partial=True)
    assert suite.compare(pref | {"trust": TRUSTED})["canonical"] == A
    disclosed = ask(suite.core, pref | {"trust": TRUSTED, "details": True})
    assert not disclosed["verified"] and disclosed["preferred"]["links"] == [LINK(8)]
    assert disclosed["preferred"]["canonical"] == min(A, authority)
    # Replay the same immutable correction into both independent carriers.
    suite.passage(4, row("recording"), act(10, A),
                  held_observation(8, A, dict(title="Updated observation"), item="track", at=11))
    assert suite.compare(metadata | {"sources": [track]})["fields"]["title"] == "Updated observation"
    assert ask(suite.core, dict(view="exact", subject=A))["body"]["title"] == "Held"
    suite.passage(5, row("recording"), row("listing", service="demo", key="same", scope="public"),
                  act(11, A, cites=[LINK(10)]),
                  link(10, listing, A, "listing-of", state="retracted", supersedes=[LINK(4)]), partial=True)
    assert suite.compare(dict(view="sources", recording=A))["sources"] == [file]
    with closing(sqlite3.connect(suite.core.file)) as db:
        assert db.execute("SELECT canonical FROM ops_source_group").fetchall() == [(min(A, authority),)]
    suite.core.run("trust-user", "revoke", O)
    with closing(sqlite3.connect(suite.core.file)) as db:
        assert db.execute("SELECT canonical FROM ops_source_group").fetchall() == []
    print(f"Catalogue: {suite.comparisons} generated dual-oracle queries plus typed provenance", flush=True)


def snapshot_control(caller, root):
    store = Caller(caller, root)
    store.run("init")
    store.run("trust-user", "grant", O)
    store.put(row("recording", title="First"), row("recording", 2, title="Second"),
              act(1, A, value=85), act(2, B, value=85),
              held_observation(1, A, {"title": "Old"}), held_observation(2, B, {"title": "Old"}))
    page = dict(view="personal-page", listener=L, subjects=[A, B, A])
    changes = [act(3, A, value=12, supersedes=[ANN(1)]), act(4, B, value=12, supersedes=[ANN(2)]),
               held_observation(3, A, {"title": "New"}, at=1), held_observation(4, B, {"title": "New"}, at=1)]
    before = ask(store, page)
    assert [r["subject"] for r in before] == [A, B, A]
    with subprocess.Popen(store.command("writer-view-stall"), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as pinned:
        pinned.stdin.write(lines([page | {"steps": 18}]))
        pinned.stdin.flush()
        assert ready(pinned) == "pinned"
        # The writer's open read view keeps its generation lease.
        store.put(*changes, error="busy")
        output, errors = pinned.communicate(b"\n", timeout=12)
        assert pinned.returncode == 0 and not errors, errors
        observed = [r["rating"]["value"] for r in json.loads(output)]
        assert observed == [85, 85, 85], ("query must use a single SQLite snapshot", observed)
    store.put(*changes)
    assert [r["rating"]["value"] for r in ask(store, page)] == [12, 12, 12]
    # Also pin schema/view state on a ReadSnapshot opened before the next writer.
    cat = dict(view="catalogue-page", subjects=[A, B])
    with subprocess.Popen(store.command("view-stall"), stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as pinned:
        pinned.stdin.write(lines([cat | {"steps": 1}]))
        pinned.stdin.flush()
        assert ready(pinned) == "pinned"
        store.run("trust-user", "revoke", O)
        output, errors = pinned.communicate(b"\n", timeout=12)
        assert pinned.returncode == 0 and not errors, errors
        assert [r["metadata"]["fields"]["title"] for r in json.loads(output)] == ["New", "New"]
    assert [r["metadata"]["fields"]["title"] for r in ask(store, cat)] == ["First", "Second"]
    store.run("trust-user", "grant", O)
    baseline = ask(store, cat)
    before = store.run("meta")
    ask(store, page | {"steps": 18}, command="view-cancel", error="cancelled")
    ask(store, cat | {"subjects": [A, B, "listen_00000000000000000000000001"]}, error="wrong-owner")
    ask(store, cat | {"subjects": [A] * 129}, error="resource-refused")
    pending = held_observation(8, A, {"title": "Refused", "identifiers": [CODE]}, at=100)
    conflict = act(3, A, value=99, supersedes=[ANN(1)])
    store.put(pending, conflict, error="rejected ADAPTER-IMMUTABLE")
    store.put(pending, error="cancelled", cmd="put-publish-cancel")
    assert ask(store, dict(view="identifier-lookup", identifier=CODE))["stated"] == []
    assert ask(store, cat) == baseline and store.run("meta") == before

    # An evidence-only origin changes the view and emits origin-level
    # invalidation even though it owns no assertion keys in either family.
    store.put(held_observation(9, A, {"title": "New supplier", "identifiers": [CODE]}, origin=P, at=11))
    identifier = dict(view="identifier-lookup", identifier=CODE)
    assert ask(store, identifier)["stated"] == []
    assert store.run("trust-user", "grant", P).splitlines()[1:] == ["keys 0 0", f"trust {P} trusted"]
    assert ask(store, cat)[0]["metadata"]["fields"]["title"] == "New supplier"
    assert ask(store, identifier)["stated"] == [EVIDENCE(9)]
    assert store.run("trust-user", "revoke", P).splitlines()[1:] == ["keys 0 0", f"trust {P} untrusted"]
    assert ask(store, cat) == baseline and ask(store, identifier)["stated"] == []

    # Oversized retained evidence exceeds the same graph byte budget even
    # when each immutable record was previously accepted within write limits.
    data = "p" * (700 * 1024)
    for batch in range(2):
        store.put(*(held_observation(200 + batch * 25 + n, A, {"title": str(n)},
                                     extensions={"test.payload": data}, at=n)
                    for n in range(25)))
    ask(store, cat, error="resource-refused")
    print("Snapshot and resource: pinned writer/read handles, rollback, cancellation and no partial page", flush=True)


def migration(caller, old, root):
    if old:
        original = Caller(old, root)
        original.run("init")
        original.run("trust-user", "grant", O)
        original.put(row("recording", title="Hold"), link(1, A, CODE, "identified-by", state="accepted"),
                     held_observation(1, A, {"identifiers": [CODE], "title": "Observe"}),
                     act(1, A, value=13), {"ext": {"kind": "test.baggage/1", "about": [A], "value": 3}})
        upgraded = Caller(caller, root, original.generation)
    else:
        raw = gzip.decompress((tests / "fixtures/core-v2.sqlite.gz").read_bytes())
        seed = root.parent / "schema-v2.sqlite"
        seed.write_bytes(raw)
        with closing(sqlite3.connect(f"file:{seed}?immutable=1", uri=True)) as db:
            generation = db.execute("SELECT local_generation FROM core_meta").fetchone()[0]
        upgraded = Caller(caller, root, generation)
        upgraded.file.parent.mkdir(parents=True)
        upgraded.file.write_bytes(raw)
    request = dict(view="identifier-lookup", identifier=CODE)

    def snapshot(version):
        with closing(sqlite3.connect(upgraded.file)) as db:
            assert db.execute("PRAGMA user_version").fetchone() == (version,)
            tables = [name for name, in db.execute("SELECT name FROM sqlite_schema WHERE type='table'")]
            assert db.execute("PRAGMA foreign_key_check").fetchall() == []
            return {table: db.execute(f"SELECT * FROM {table} ORDER BY 1").fetchall()
                    for table in tables if not table.startswith(("identifier_", "ops_", "mpd_")) and table not in {"playlist", "occurrence", "playlist_history"}}

    prior = snapshot(2)
    ask(upgraded, request, error="migration-required")
    upgraded.run("writer-upgrade-reject", error="storage not authorized")
    assert snapshot(2) == prior
    with subprocess.Popen(upgraded.command("graph-snapshot", "same-as", A), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as pinned:
        meta = ready(pinned)
        assert upgraded.run("writer") == meta
        output, errors = pinned.communicate(b"\n", timeout=10)
        assert pinned.returncode == 0 and not errors and output.decode().splitlines() == [f"canonical {A}", f"member {A}"]
    assert snapshot(current_core_schema_version()) == prior
    result = ask(upgraded, request)
    assert result["state"] == "unique" and result["stated"] == [EVIDENCE(1)] and result["matches"][0]["links"] == [LINK(1)]
    print("Migrated signed-base schema 2; all pre-existing table rows preserved", flush=True)


if __name__ == "__main__":
    caller, codec, native, archive = map(Path, sys.argv[1:5])
    reference = Path(sys.argv[5]) if len(sys.argv) > 5 and sys.argv[5] != "-" else None
    old = Path(sys.argv[6]) if len(sys.argv) > 6 else None
    sections = set(os.environ.get("MUZAITEN_CORE_VIEW_SECTIONS", "corpus,personal,catalogue,snapshot,migration").split(","))
    fixture = Fixture(codec)
    with TemporaryDirectory(prefix="mzt-core-views-") as directory:
        root = Path(directory)
        if "corpus" in sections:
            corpus(caller, fixture, native, archive, reference, root)
        if "personal" in sections:
            personal(caller, fixture, native, reference, root / "personal")
        if "catalogue" in sections:
            catalogue(caller, fixture, native, reference, root / "catalogue")
        if "snapshot" in sections:
            snapshot_control(caller, root / "snapshot")
        if "migration" in sections:
            migration(caller, old, root / "migration")
