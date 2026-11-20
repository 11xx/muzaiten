"""Verify native read-only views after imports and independent CLI restarts."""

from concurrent.futures import ThreadPoolExecutor
from itertools import permutations
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

from check_adapter import digest, put_document, run
from check_adapter_views import FOREIGN, LISTENER, ORIGIN, RECORDING, Store
from check_reader import annotation, archive_header, link, row
from check_structure import Fixture, identity


def listen(number, **fields):
    return row("listen", number, history=identity("history"), origin=ORIGIN,
               at={"utc": number * 1000, "precision": "second", "anchor": "start"},
               witness="native-player", **fields)


def evidence(number, subject, kind, value, origin=ORIGIN, at=0):
    writer = {"origin": origin} if origin else {}
    return row("evidence", number, subject=subject, kind=kind, value=value,
               attribution={}, method="observed", at=at, **writer)


def held_observation(number, subject, fields, *, service="demo", key="same",
                     item=None, origin=ORIGIN, at=0, **extra):
    value = dict(service=service, key=key, fields=fields, **extra)
    if item:
        value["item"] = item
    return evidence(number, subject, "catalogue-metadata/1", value, origin, at)


def binding(cli, fixture, root):
    """Witnesses, competing direct links and other members remain independently visible."""
    store = Store(cli, fixture, root)
    second = identity("recording", 2)
    ids = [identity("listen", i) for i in range(1, 8)]
    source = put_document(fixture, root, "binding.mhm", "mhm",
        archive_header("mhm", listeners=[LISTENER], histories=[identity("history")]),
        row("recording"), row("recording", 2), row("history", listener=LISTENER, kind="native"),
        listen(1, recording=second), listen(2, recording=RECORDING),
        listen(3, recording={"$withheld": "unclassified"}), listen(4, display={"title": "Unidentified"}),
        listen(5, recording=RECORDING), listen(6, recording=RECORDING),
        link(1, ids[0], ids[1], "same-listen", state="accepted", origin=FOREIGN),
        link(2, ids[0], second, "listen-of", state="accepted"),
        link(3, ids[4], RECORDING, "listen-of", state="rejected"),
        link(4, ids[5], RECORDING, "listen-of", state="accepted"),
        link(5, ids[5], RECORDING, "listen-of", state="rejected", origin=FOREIGN),
        {"ext": {"id": ids[6], "kind": "test.listen/1", "about": [RECORDING],
                 "value": {"recording": RECORDING, "history": identity("history")}}})
    store.absorb(source)
    before = digest(store.database)
    result = store.view("binding", listen=ids[0])
    assert result == {
        "entry": dict(state="bound", recording=second, targets=[second], basis="link", reason=None),
        "component": dict(state="ambiguous", recording=None, targets=[RECORDING, second], members=ids[:2]),
    }, "a member's direct link cannot override a different member's witness"
    assert store.view("binding", listen=ids[0], trust={"origins": [ORIGIN]})["component"] == dict(
        state="bound", recording=second, targets=[second], members=ids[:1])
    for index, reason in ((2, "witness-withheld"), (3, "no-claim"), (4, "witness-rejected")):
        result = store.view("binding", listen=ids[index])
        assert result["entry"] == dict(state="unbound", recording=None, targets=[], basis=None, reason=reason)
    assert store.view("binding", listen=ids[5])["entry"] == dict(
        state="ambiguous", recording=None, targets=[RECORDING], basis=None, reason="conflicted-link")
    assert store.view("binding", listen=ids[5], trust={"origins": []})["entry"]["basis"] == "witness"
    for listen_id in (ids[6], identity("listen", 99)):
        store.request(json.dumps(dict(view="binding", listen=listen_id)), code=1, rule="VIEW-UNHELD")
    for request in ({"listen": ids[0], "trust": {"all": True, "origins": []}},
                    {"listen": ids[0], "trust": {"all": False}}):
        store.request(json.dumps(dict(view="binding", **request)), code=1, rule="VIEW-TRUST")
    result = subprocess.run([cli, "view", store.state, "-"], input=json.dumps(
        dict(view="binding", listen=ids[1])).encode(), capture_output=True, timeout=25)
    assert result.returncode == 0 and json.loads(result.stdout)["entry"]["basis"] == "witness"
    assert digest(store.database) == before


def counts(cli, fixture, archive, root):
    """Each nonzero bulk row is the same five buckets as a recording-filtered query."""
    store = Store(cli, fixture, root)
    with tarfile.open(archive, "r:gz") as contract:
        directory = "conformance/scenarios/recording-counts-components/"
        scenario = json.load(contract.extractfile(directory + "scenario.json"))
        inputs = []
        for step in scenario["steps"]:
            if "import" in step:
                child = root / step["import"]
                child.write_bytes(contract.extractfile(directory + step["import"]).read())
                inputs.append(child)
                store.absorb(child)
            else:
                result = json.loads(store.request(json.dumps(step["view"])))
                assert result == step["expect"], "bulk counting lost a pinned component decision"

    rows = [json.loads(line) for line in run(cli, "dump", inputs[0]).splitlines()]
    known = [r["recording"]["id"] for r in rows if "recording" in r] + [identity("recording", 99)]
    histories = [r["history"]["id"] for r in rows if "history" in r]
    assert histories
    missing = identity("history", 99)
    for selection in ("all", [histories[0], missing], []):
        for trust in ({"all": True}, {"origins": [ORIGIN]}, {"origins": []}):
            for policy in ("p", "none"):
                fields = dict(listener=LISTENER, histories=selection, policy=policy, trust=trust)
                result = store.view("recording-counts", **fields)
                bulk = {entry["recording"]: entry for entry in result["recordings"]}
                all_recordings = store.view("count", **fields)
                assert result["universe"] == all_recordings["universe"]
                assert sum(all_recordings["buckets"].values()) == result["universe"]
                assert all_recordings["ignored_histories"] == ([missing] if selection == [histories[0], missing] else [])
                for recording in set(known) | set(bulk):
                    filtered = store.view("count", **fields, recording=recording)
                    buckets = {key: filtered["buckets"][key] for key in (
                        "counted", "merged", "ambiguous_binding", "unqualified", "unknown_qualification")}
                    expected = {"recording": recording, **buckets} if any(buckets.values()) else None
                    assert bulk.get(recording) == expected, "bulk rows disagree with recording-filtered counts"
    final_query = scenario["steps"][-1]["view"]
    final = store.request(json.dumps(final_query))
    for i, order in enumerate(permutations(inputs)):
        other = Store(cli, fixture, root / f"order-{i}")
        for path in order:
            other.absorb(path)
        assert other.request(json.dumps(final_query)) == final, "retraction depends on arrival order"
    # The indexed and pre-index schemas both read the same committed records.
    for version in (2, 1):
        with sqlite3.connect(store.database) as database:
            if version == 1:
                database.execute("DROP TABLE holding_index")
                database.execute("DROP INDEX source_release_observations")
                database.execute("PRAGMA user_version=1")
            else:
                database.execute("PRAGMA user_version=2")
        before = digest(store.database)
        assert store.request(json.dumps(final_query)) == final and digest(store.database) == before


def catalogue(cli, fixture, root):
    """Stated keys, accepted keys, source revisions and nested fields keep their provenance."""
    store = Store(cli, fixture, root)
    R1, R2, R3, R4 = [identity("recording", i) for i in range(1, 5)]
    track, artist = identity("track"), identity("artist")
    track2 = identity("track", 2)
    external = identity("recording", 0)
    mb = "musicbrainz-recording:abcdef00-0000-4000-8000-000000000001"
    alternate = "musicbrainz-recording:abcdef00-0000-4000-8000-000000000004"
    redirect = "musicbrainz-recording:abcdef00-0000-4000-8000-000000000002"
    isrc = "isrc:USABC1200001"
    raw = "ISRC:us-abc-12-00001"
    stated = "musicbrainz-recording:abcdef00-0000-4000-8000-000000000003"
    public_service = "demo/track:Case/Exact"
    credits = [dict(artist=artist, name="B", join=" & "), dict(artist=artist, name="A")]
    credits_subject = [dict(artist=artist, name="Second", roles=[{"role": "engineer", "text": "Mix desk"},
                                                                {"text": "Custom role"}])]
    replaygain = {"gain_db": "-3.50", "peak": "0.980"}
    source = put_document(fixture, root, "catalogue.mhm", "mhm",
        archive_header("mhm", listeners=[LISTENER]),
        row("artist", name="Artist"), row("release", media=[dict(position=1, tracks=[
            dict(id=track, position=1, title="Creation track", duration_ms=331000, credits=credits),
            dict(id=track2, position=2, title="Other track")])]),
        row("recording", title="Creation recording", duration_ms=1000), row("recording", 2),
        row("recording", 3, title="Independent"), row("recording", 4, title="Another independent"),
        held_observation(1, R1, {"title": "Qualified track source", "identifiers": [stated]},
                         item="track", at=1),
        held_observation(2, R1, {"title": None, "genres": [], "credits": credits,
                                "contributors": credits_subject, "replaygain": replaygain}, at=2),
        held_observation(3, R1, {"title": {"$withheld": "unclassified"}}, item="track", at=3),
        held_observation(4, R1, {"title": "Different lineage"}, item="album", at=4),
        held_observation(5, track, {"identifiers": [isrc]}, item="track", at=5),
        held_observation(6, R1, {"title": "Unknown writer"}, origin=None, at=6),
        evidence(7, R1, "authority-resolution/1", {"requested": mb, "outcome": "redirect", "resolved": redirect}),
        evidence(8, R2, "authority-resolution/1", {"requested": redirect, "outcome": "same", "resolved": redirect},
                 origin=FOREIGN),
        held_observation(9, track2, {"identifiers": [stated]}, item="track", origin=FOREIGN, at=7),
        link(1, R1, mb, "identified-by", state="accepted"),
        link(2, R2, mb, "identified-by", state="accepted", origin=FOREIGN),
        link(3, R1, raw, "identified-by"),
        link(4, track, R1, "plays-recording", state="accepted"),
        link(5, R1, public_service, "identified-by", state="accepted"),
        link(6, R2, isrc, "identified-by", state="rejected"),
        link(7, R3, isrc, "identified-by", state="accepted", at=20),
        link(8, R3, isrc, "identified-by", state="candidate", at=10),
        link(9, R4, isrc, "identified-by"),
        link(10, R4, isrc, "identified-by", state="retracted", supersedes=[identity("link", 9)]),
        link(11, track2, R1, "plays-recording", state="accepted", origin=FOREIGN),
        link(12, external, R4, "same-as", state="accepted"),
        link(13, R1, alternate, "identified-by", state="accepted"),
        *(annotation(i, subject) for i, subject in enumerate((R1, R2, R3, R4), 1)),
        annotation(5, track, kind="comment/1", value="Track context", cites=[identity("evidence", 7), identity("link", 4)]),
        annotation(6, track2, kind="comment/1", value="Track context", cites=[identity("evidence", 8), identity("link", 11)]),
        {"ext": {"id": identity("evidence", 10), "kind": "test.lookalike/1", "about": [R1],
                 "value": dict(subject=R1, kind="catalogue-metadata/1", fields={"title": "Opaque"})}})
    store.absorb(source)
    before = digest(store.database)
    trusted = {"origins": [ORIGIN]}
    ids = lambda *ns: [identity("evidence", n) for n in ns]
    lids = lambda *ns: [identity("link", n) for n in ns]
    assert store.view("identifiers", subject=R1, trust=trusted) == dict(
        canonical=R1, accepted={"demo/track": {public_service: lids(5)}, "musicbrainz-recording": {mb: lids(1), alternate: lids(13)}},
        candidates={"ISRC": {raw: lids(3)}}, stated={"isrc": {isrc: ids(5)}, "musicbrainz-recording": {stated: ids(1)}}
    ), "stated observation IDs and raw candidate keys must stay distinct from accepted link heads"
    assert store.view("identifiers", subject=R1)["stated"]["musicbrainz-recording"] == {stated: ids(1, 9)}
    assert store.view("identifier-lookup", identifier=raw) == dict(
        identifier=isrc, state="unmatched", matches=[], resolutions=[], stated=ids(5), candidates=[
            dict(subject=R1, state="candidate", links=lids(3)),
            dict(subject=R2, state="rejected", links=lids(6)),
            dict(subject=R3, state="conflicted", links=lids(7, 8))])
    lookup = store.view("identifier-lookup", identifier=mb.upper())
    assert lookup["state"] == "ambiguous" and lookup["matches"] == [
        dict(canonical=R1, subjects=[R1], links=lids(1)), dict(canonical=R2, subjects=[R2], links=lids(2))
    ], "a shared accepted external key cannot merge independently assigned subjects"
    assert lookup["resolutions"] == ids(7)
    assert store.view("identifier-lookup", identifier=redirect)["resolutions"] == ids(7, 8)
    assert store.view("identifier-lookup", identifier=redirect, trust=trusted)["resolutions"] == ids(7), (
        "untrusted resolution evidence cannot enter a restricted lookup"
    )
    assert store.view("identifier-lookup", identifier=public_service)["state"] == "unique"
    for key in ("demo/album:Case/Exact", "demo/track:case/Exact"):
        assert store.view("identifier-lookup", identifier=key)["state"] == "unmatched"
    assert store.view("identifier-lookup", identifier="UPC:036000291452")["identifier"] == "barcode:0036000291452"
    assert store.view("identifier-lookup", identifier="ISWC:T-034.524.680-1")["identifier"] == "iswc:T0345246801"
    for bad in ("ISWC:T0345246802", "musicbrainz-release:00000000-0000-0000-0000-000000000000", ":key"):
        store.request(json.dumps(dict(view="identifier-lookup", identifier=bad)), code=1, rule="IDENTIFIER-QUERY")
    preferred = dict(view="preferred-identifier", subject=R1, namespaces=["musicbrainz-recording", "demo/track"])
    assert json.loads(store.request(json.dumps(preferred))) == dict(
        canonical=R1, state="ambiguous", identifier=None, handle=R1, candidates=[mb, alternate], links=lids(1, 13), resolutions=ids(7))
    assert json.loads(store.request(json.dumps(preferred | {"prefer": [mb.upper()]})))["state"] == "ambiguous"
    assert json.loads(store.request(json.dumps(preferred | {"prefer": [mb.upper()], "trust": trusted}))) == dict(
        canonical=R1, state="preferred", identifier=mb, handle=mb, candidates=[mb, alternate],
        links=lids(1, 13), resolutions=ids(7))
    assert json.loads(store.request(json.dumps(preferred | {"prefer": [alternate]})))["handle"] == alternate

    plain = dict(service="demo", key="same")
    with_item = dict(plain, item="track")
    first = store.view("metadata", subject=R1, sources=[with_item, plain, with_item], trust=trusted)
    assert first == dict(canonical=R1, fields=dict(title="Qualified track source", duration_ms=1000,
        genres=[], credits=credits, contributors=credits_subject, replaygain=replaygain),
        basis=dict(title=dict(kind="observation", id=ids(1)[0]), duration_ms=dict(kind="entity", id=R1),
                   **{field: dict(kind="observation", id=ids(2)[0])
                      for field in ("genres", "credits", "contributors", "replaygain")}),
        conflicts={}, observations=ids(1, 2, 3, 4)
    ), "item-qualified descriptors keep their first rank and never match unqualified lineage"
    unqualified = store.view("metadata", subject=R1, sources=[plain, with_item], trust=trusted)
    assert unqualified["fields"]["title"] is None and unqualified["basis"]["title"]["id"] == ids(2)[0]
    assert store.view("metadata", subject=R1, trust=trusted)["conflicts"] == {"title": ids(1, 2, 4)}
    assert store.view("metadata", subject=R1)["fields"]["title"] == "Unknown writer"
    result = store.view("metadata", subject=track)
    assert result == dict(canonical=track, fields=dict(title="Creation track", duration_ms=331000, credits=credits),
                         basis={field: dict(kind="entity", id=track) for field in ("title", "duration_ms", "credits")},
                         conflicts={}, observations=ids(5)), "creation-value fallback must read a held release's nested track"
    assert store.view("metadata", subject=track, trust={"origins": []})["observations"] == []
    assert store.view("metadata", subject=R4) == dict(canonical=external, fields={"title": "Another independent"},
        basis={"title": dict(kind="entity", id=R4)}, conflicts={}, observations=[])
    assert store.view("preferred-identifier", subject=R1,
                      namespaces=["demo/track", "musicbrainz-recording"])["handle"] == public_service
    assert digest(store.database) == before


def coexistence(cli, fixture, root):
    """A competing import may yield either complete snapshot, never a hybrid response."""
    store = Store(cli, fixture, root)
    header = lambda number: archive_header("mhm", number, listeners=[LISTENER], histories=[identity("history")])
    first_listen = identity("listen")
    one = put_document(fixture, root, "one", "mhm", header(1), row("recording"),
                       row("history", listener=LISTENER, kind="native"), listen(1, recording=RECORDING))
    second = identity("recording", 2)
    two = put_document(fixture, root, "two", "mhm", header(2), row("recording"), row("recording", 2),
                       row("history", listener=LISTENER, kind="native"), listen(1, recording=RECORDING),
                       listen(2, recording=second), link(1, first_listen, second, "listen-of", state="accepted"))
    store.absorb(one)
    query = dict(listener=LISTENER, histories="all", policy="none")
    before = store.view("recording-counts", **query)
    with ThreadPoolExecutor(max_workers=2) as workers:
        reading = workers.submit(store.view, "recording-counts", **query)
        writing = workers.submit(store.absorb, two)
        observed = reading.result()
        writing.result()
    after = store.view("recording-counts", **query)
    assert before != after and observed in (before, after)
    assert before["universe"] == 1 and after["universe"] == 2
    assert after["recordings"][0]["recording"] == second and after["recordings"][0]["counted"] == 2


def refusals(cli, fixture, control, root):
    """Stage and publication limits both refuse with empty stdout and unchanged state."""
    store = Store(cli, fixture, root)
    path = store.fixture_file(1, row("recording", title="Creation title"), annotation(1, RECORDING))
    store.absorb(path)
    request = json.dumps(dict(view="metadata", subject=RECORDING))
    assert len(store.request(request)) > 64
    before = digest(store.database)
    for operation in ("view-stage-budget", "view-output-budget"):
        run(control, operation, store.state, root / "request.json", code=3, rule="RESOURCE-REFUSED")
    result = subprocess.run([cli, "view", store.state, "-"], input=b" " * (1 << 20) + request.encode(),
                            capture_output=True, timeout=25)
    assert (result.returncode, result.stdout, result.stderr) == (3, b"", b"RESOURCE-REFUSED\n")
    assert digest(store.database) == before


if __name__ == "__main__":
    cli, codec, archive, control, *cases = sys.argv[1:]
    fixture = Fixture(codec)
    with TemporaryDirectory(prefix="mdm-library-views-") as path:
        root = Path(path)
        for case in cases or ("binding", "counts", "catalogue", "coexistence", "refusals"):
            arguments = {"counts": (archive,), "refusals": (control,)}.get(case, ())
            globals()[case](cli, fixture, *arguments, root / case)
