"""Exercise committed state through independent CLI processes and the native read boundary."""

from concurrent.futures import ThreadPoolExecutor
from errno import ENXIO
from hashlib import sha256
import json
import os
from pathlib import Path
import select
import signal
import sqlite3
import stat
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory
from time import monotonic, sleep

from check_reader import archive_header, link, row
from check_structure import Fixture, header, identity


MZT = header("mzt")
P1 = identity("playlist")
P2 = identity("playlist", 2)
R1 = identity("recording")
R2 = identity("recording", 2)
A1 = identity("annotation")
L1 = identity("listener")
O1 = identity("occurrence")
O2 = identity("occurrence", 2)
V1 = identity("revision")


def run(executable, *args, code=0, rule=None):
    result = subprocess.run([executable, *args], capture_output=True, timeout=25)
    assert result.returncode == code, (result.returncode, result.stderr)
    if code:
        assert not result.stdout
    if rule:
        assert result.stderr.decode().strip() == rule, result.stderr
    return result.stdout


def records(data):
    return [json.loads(line) for line in data.splitlines()]


def body(kind, rows):
    return [record[kind] for record in rows if kind in record]


def occurrence(number, recording=R1, **fields):
    return {"occurrence": {"id": identity("occurrence", number), "recording": recording,
                            "status": "resolved", "display": {"title": f"Track {number}"}, **fields}}


def recording(record_id, title):
    return {"recording": {"id": record_id, "title": title}}


def annotation(value, subject=P1, number=1):
    return {"annotation": {"id": identity("annotation", number), "listener": L1, "subject": subject,
                           "kind": "test.playlist/1", "state": "set", "value": value, "supersedes": [],
                           "origin": identity("origin"), "at": 10}}


def put_document(fixture, root, name, carrier, *rows):
    path = root / name
    path.write_bytes(fixture.document(carrier, *rows))
    return path


def mzt(playlist=P1, revision=V1, **fields):
    return {"header": {**MZT["header"], "playlist": playlist, "revision": revision, **fields}}


def mhm(number=1):
    result = header("mhm")
    result["header"]["generation"] = identity("generation", number)
    for scope in ("selection", "inventory"):
        result["header"][scope]["listeners"] = [L1]
    return result


def digest(path):
    return sha256(path.read_bytes()).digest()


def playlist_workflow(cli, codec, control, root):
    fixture = Fixture(codec)
    state = root / "state"
    initialize = lambda: run(cli, "init", state)
    with ThreadPoolExecutor(max_workers=2) as writers:
        list(writers.map(lambda _: initialize(), range(2)))
    assert stat.S_IMODE(state.stat().st_mode) == 0o700
    database = state / "music-data.sqlite3"
    assert stat.S_IMODE(database.stat().st_mode) == 0o600

    import_file = lambda path, *options, **kwargs: run(cli, "import", state, path, *options, **kwargs)
    first = mzt(ordering="top-voted", collaborative=True, voting=False, visibility="unlisted",
                sources=[{"label": "Original source", "x": {"$tag": [900, 7]}}],
                extensions={"test.a": {"$tag": [901, 8]}})
    marked = annotation({"$withheld": "unclassified"})
    p1 = put_document(fixture, root, "one", "mzt", first, recording(R1, "First title"),
                      marked, occurrence(2, source={"source": 0, "opaque": [1, 2]}), occurrence(1, text=None))
    p2 = put_document(fixture, root, "two", "mzt", mzt(P2, identity("revision", 2), name="Second playlist"),
                      recording(R1, "Second title"), occurrence(3), occurrence(4))
    import_file(p1, "--mzt-bytes", str(p1.stat().st_size - 1), code=3, rule="RESOURCE-REFUSED")
    assert not run(control, "sources", state)
    import_file(p1, "--mzt-bytes", str(p1.stat().st_size))

    changed = put_document(fixture, root, "changed", "mzt", {**first, "header": {
        **first["header"], "origin": identity("origin", 2)}}, recording(R1, "Refined title"),
        marked, occurrence(2, source={"source": 0, "opaque": [1, 2]}), occurrence(1, text=None))
    with ThreadPoolExecutor(max_workers=2) as writers:
        list(writers.map(import_file, (p2, changed)))
    before = digest(database)
    initialize()
    with ThreadPoolExecutor(max_workers=2) as writers:
        list(writers.map(import_file, (changed, p2)))
    assert digest(database) == before

    output = root / "playlist-1"
    second = root / "playlist-2"
    run(cli, "export", state, P1, "private", output)
    run(cli, "export", state, P2, "private", second)
    out = records(run(cli, "dump", output))
    out2 = records(run(cli, "dump", second))
    assert out[0] == first
    assert body("recording", out) == body("recording", out2) == [recording(R1, "First title")["recording"]]
    assert [item["id"] for item in body("occurrence", out)] == [O2, O1]
    assert [item["id"] for item in body("occurrence", out2)] == [identity("occurrence", 3), identity("occurrence", 4)]
    assert [item["value"]["value"] for item in body("evidence", out)] == ["Refined title"]
    assert [item["value"]["value"] for item in body("evidence", out2)] == ["Second title"]
    assert body("evidence", out)[0]["attribution"]["label"] == identity("origin", 2)
    assert body("occurrence", out)[0]["source"]["opaque"] == [1, 2]
    assert body("occurrence", out)[1]["text"] is None

    before_output = digest(output)
    run(cli, "export", state, P1, "private", output, code=2, rule="OUTPUT-EXISTS")
    assert digest(output) == before_output and not list(root.glob(".mdm-stage-*"))
    shared = root / "sharing"
    run(cli, "export", state, P1, "sharing", shared)
    shared_records = records(run(cli, "dump", shared))
    assert shared_records[0]["header"]["profile"] == "sharing"
    assert [item["id"] for item in body("occurrence", shared_records)] == [O2, O1]
    run(cli, "export", state, identity("playlist", 99), "private", root / "unseen", code=1)
    assert not (root / "unseen").exists()
    race = root / "export-race"
    with ThreadPoolExecutor(max_workers=2) as writers:
        def publish(_):
            return subprocess.run([cli, "export", state, P1, "private", race],
                                  capture_output=True, timeout=25).returncode
        assert sorted(writers.map(publish, range(2))) == [0, 2]
    assert digest(race) == before_output and not list(root.glob(".mdm-stage-*"))

    repeat = put_document(fixture, root, "repeat", "mzt", mzt(
        ordering="top-voted", origin=identity("origin", 2), updated_at=123),
        recording(R1, "Refined title"), marked, occurrence(2), occurrence(1, text=None))
    import_file(repeat)
    held = records(run(control, "holdings", state))
    assert sorted(item["value"]["value"] for item in body("evidence", held)) == ["Refined title", "Second title"]

    # MHM extends an existing assertion of one exact playlist. Its serialized
    # budget is independent of the explicitly tiny MZT cap.
    fill = put_document(fixture, root, "fill", "mhm", mhm(), annotation("disclosed"))
    import_file(fill, "--mzt-bytes", "0")
    published = root / "filled"
    run(cli, "export", state, P1, "private", published)
    filled = records(run(cli, "dump", published))
    assert body("annotation", filled) == [annotation("disclosed")["annotation"]]
    assert filled[0]["header"]["updated_at"] == 123

    backwards = root / "backwards"
    run(cli, "init", backwards)
    run(cli, "import", backwards, fill)
    run(cli, "import", backwards, p1)
    run(cli, "export", backwards, P1, "private", root / "reverse")
    reverse = records(run(cli, "dump", root / "reverse"))
    assert body("annotation", reverse) == body("annotation", filled)

    more = mhm(2)
    more["header"]["selection"]["histories"] = more["header"]["inventory"]["histories"] = [identity("history")]
    new_history = {"history": {"id": identity("history"), "listener": L1, "kind": "native"}}
    late_conflict = put_document(fixture, root, "conflict", "mhm", more, new_history, annotation("equivocation"))
    run(cli, late_conflict)
    before = digest(database)
    original_sources = run(control, "sources", state)
    import_file(late_conflict, code=1, rule=f"ADAPTER-IMMUTABLE {A1} value")
    assert digest(database) == before and run(control, "sources", state) == original_sources

    later = put_document(fixture, root, "later", "mhm", more, new_history, annotation("disclosed"))
    run(control, "cancel", state, later, code=4, rule="CANCELLED")
    assert run(control, "sources", state) == original_sources
    with subprocess.Popen([control, "crash", state, later], stdout=subprocess.PIPE) as child:
        try:
            ready, _, _ = select.select([child.stdout], [], [], 10)
            assert ready and child.stdout.readline() == b"journal open\n"
        finally:
            if child.poll() is None:
                child.send_signal(signal.SIGKILL)
    assert child.returncode == -signal.SIGKILL and run(control, "sources", state) == original_sources

    data = later.read_bytes()
    broken = root / "late-checksum"
    broken.write_bytes(data[:-1] + bytes([data[-1] ^ 1]))
    import_file(broken, code=1, rule="FRAME-CHECKSUM")
    assert run(control, "sources", state) == original_sources
    import_file(later)
    import_file(later)
    assert body("history", records(run(control, "holdings", state))) == [new_history["history"]]
    accepted = run(control, "sources", state)
    assert accepted.count(b'"generation":"' + identity("generation", 2).encode() + b'"') == 1

    stale = put_document(fixture, root, "stale", "mzt", mzt(base_revision=identity("revision", 99)),
                         recording(R1, "First title"), occurrence(1), occurrence(2))
    import_file(stale, code=1, rule="PRECONDITION-STALE")
    assert run(control, "sources", state) == accepted
    proposal = put_document(fixture, root, "proposal", "mzt", mzt(base_revision={"$withheld": "personal"},
                            ordering="manual"), recording(R1, "Proposal title"), occurrence(1), occurrence(2))
    answer = b'{"outcome":"proposal"}\n'
    assert import_file(proposal) == answer
    received = run(control, "sources", state)
    assert import_file(proposal) == answer and run(control, "sources", state) == received
    proposed = records(b"\n".join(line[2:] for line in received.splitlines() if line.startswith(b"P ")))
    assert proposed == records(run(cli, "dump", proposal))
    run(cli, "export", state, P1, "private", root / "after-proposal")
    assert records(run(cli, "dump", root / "after-proposal")) == filled

    bundle = put_document(fixture, root, "bundle", "mlb", header("mlb"))
    run(cli, bundle)
    import_file(bundle, code=1, rule="ADAPTER-CARRIER")
    assert run(control, "sources", state) == received
    print("Playlist CLI, cross-carrier disclosure, retry, concurrent writers, late refusal and crash rollback passed")


def cross_playlist_private_origin(cli, codec, root):
    fixture = Fixture(codec)
    state = root / "origin-state"
    run(cli, "init", state)
    primary = put_document(fixture, root, "origin-first", "mzt", mzt(),
                           recording(R1, "First"), occurrence(1))
    other = identity("recording", 3)
    flags = [link(1, R1, R2, "same-as", sensitivity="private-derived", private_derived=R1),
             link(2, R2, other, "same-as", sensitivity="private-derived", private_derived=other)]
    observation = put_document(fixture, root, "origin-second", "mzt", mzt(P2, identity("revision", 2)),
                               recording(R2, "Second"), *flags, occurrence(2, R2))
    for source in (primary, observation):
        run(cli, "import", state, source)
    private = root / "origin-first.mzt"
    run(cli, "export", state, P1, "private", private)
    projected = root / "origin-share.mzt"
    run(cli, "project", private, projected, code=1, rule="PRIV-SHARING-PRIVATE-DERIVED")
    assert not projected.exists()
    run(cli, "export", state, P1, "sharing", projected, code=1, rule="PRIV-SHARING-PRIVATE-DERIVED")
    assert not projected.exists()
    exported = records(run(cli, "dump", private))
    assert body("link", exported) == [flags[0]["link"]]
    assert [r["id"] for r in body("recording", exported)] == [R1]
    second = root / "origin-second.mzt"
    run(cli, "export", state, P2, "private", second)
    run(cli, "project", second, projected)
    native_share = root / "origin-second-share.mzt"
    run(cli, "export", state, P2, "sharing", native_share)
    assert records(run(cli, "dump", native_share)) == records(run(cli, "dump", projected))

    # A listen-of witness needs a listen that MZT cannot carry.
    history = identity("history")
    listen = row("listen", history=history, origin=identity("origin"), recording=R1,
                 at={"utc": 0, "precision": "millisecond", "anchor": "start"}, witness="native-player")
    witness = link(3, identity("listen"), R1, "listen-of", sensitivity="private-derived", private_derived=R1)
    history_source = put_document(fixture, root, "origin-history", "mhm",
                                  archive_header("mhm", listeners=[L1], histories=[history]),
                                  recording(R1, "First"), row("history", listener=L1, kind="native"), listen, witness)
    isolated = root / "origin-history-state"
    run(cli, "init", isolated)
    for source in (history_source, primary):
        run(cli, "import", isolated, source)
    output = root / "origin-unrepresentable.mzt"
    run(cli, "export", isolated, P1, "private", output, code=1, rule="ADAPTER-PLAYLIST-CLOSURE")
    assert not output.exists()
    run(cli, "export", isolated, P1, "sharing", output, code=1, rule="PRIV-SHARING-PRIVATE-DERIVED")
    assert not output.exists()


def selected_history(cli, codec, root):
    fixture = Fixture(codec)
    state = root / "history-selection-state"
    run(cli, "init", state)
    h1, h2, h3 = (identity("history", n) for n in (1, 2, 3))
    l2, l3 = (identity("listener", n) for n in (2, 3))

    def listen(number, history):
        return row("listen", number, history=history, origin=identity("origin"), recording=R1,
                   at={"utc": 0, "precision": "millisecond", "anchor": "start"}, witness="native-player")

    def source(number, owner, history, plays):
        return put_document(fixture, root, f"history-selection-{number}", "mhm",
                            archive_header("mhm", number, listeners=[owner], histories=[history]),
                            recording(R1, "Same recording"), row("history", number, listener=owner, kind="native"),
                            *plays)

    early = source(1, L1, h1, [listen(1, h1), listen(2, h1)])
    unrelated = source(2, l2, h2, [listen(3, h2)])
    ratings = put_document(fixture, root, "history-selection-ratings", "mhm",
                           archive_header("mhm", 4, listeners=[L1, l2, l3], histories=[]),
                           recording(R2, "Never played"),
                           link(1, L1, l2, "same-listener"), link(2, l2, l3, "same-listener"),
                           row("annotation", listener=L1, subject=R2, kind="rating/1", value=71,
                               state="set", supersedes=[], origin=identity("origin"), at=0))
    for item in (early, unrelated, ratings):
        run(cli, "import", state, item)

    request = root / "history-request.json"
    request.write_text(json.dumps({"listeners": [L1], "histories": "all"}))
    policy = root / "history-policy.json"
    policy.write_text('{"included":["personal"]}')
    database = state / "music-data.sqlite3"

    def export(name, *options, profile="private"):
        out = root / name
        run(cli, "export-history", state, request, profile, out, *options)
        return records(run(cli, "dump", out))

    private = export("history-private")
    assert private[0]["header"]["selection"] == {"listeners": [L1], "histories": [h1]}
    assert private[0]["header"]["inventory"] == {"listeners": [L1, l2], "histories": [h1]}
    assert [entry["id"] for entry in body("listen", private)] == [identity("listen", 1), identity("listen", 2)]
    assert [entry["id"] for entry in body("link", private)] == [identity("link")]
    assert [entry["value"] for entry in body("annotation", private)] == [71]

    empty = export("history-empty", profile="sharing")
    assert empty[0]["header"]["selection"] == {"listeners": [], "histories": []}
    assert len(empty) == 2
    full = export("history-personal", policy, profile="sharing")
    assert body("listen", full) == body("listen", private)
    assert body("annotation", full) == body("annotation", private)

    # Hold a reserved write lock so the real importer can be in flight
    # while a fresh exporter still sees the previously committed snapshot.
    new = source(3, L1, h3, [listen(4, h3), listen(5, h3)])
    with ThreadPoolExecutor(max_workers=2) as workers, sqlite3.connect(database) as lock:
        lock.execute("BEGIN IMMEDIATE")
        writer = workers.submit(run, cli, "import", state, new)
        old = export("history-before-commit")
        assert old[0]["header"]["selection"]["histories"] == [h1]
        assert len(body("listen", old)) == 2 and not writer.done()
        lock.rollback()
        for i in range(6):
            result = export(f"history-concurrent-{i}")
            selected = result[0]["header"]["selection"]["histories"]
            assert selected in ([h1], [h1, h3])
            assert len(body("listen", result)) == (2 if selected == [h1] else 4)
        writer.result()
        updated = export("history-after-commit")
        assert updated[0]["header"]["selection"]["histories"] == [h1, h3]
        assert len(body("listen", updated)) == 4

    request.write_text(json.dumps({"listeners": [L1], "histories": [h2]}))
    exact = export("history-exact")
    assert exact[0]["header"]["selection"]["histories"] == [h2]
    assert [entry["id"] for entry in body("listen", exact)] == [identity("listen", 3)]

    # Unknown request members, duplicate identities, and denied classes
    # must never expand a request or publish a destination.
    out = root / "history-refused"
    before = digest(database)
    for data in ('{"listeners":[],"listeners":[],"histories":"all"}',
                 json.dumps({"listeners": [L1, L1], "histories": "all"}),
                 '{"listeners":[],"histories":"All"}',
                 '{"listeners":[],"histories":"all","extra":[]}'):
        request.write_text(data)
        run(cli, "export-history", state, request, "private", out, code=1)
        assert not out.exists()
    request.write_text('{"listeners":[],"histories":"all"}')
    policy.write_text('{"included":["personal","private"]}')
    run(cli, "export-history", state, request, "sharing", out, policy, code=1, rule="ADAPTER-SHARING-POLICY")
    assert not out.exists()
    policy.write_bytes(b" " * (2**20 + 1))
    run(cli, "export-history", state, request, "sharing", out, policy, code=3, rule="RESOURCE-REFUSED")
    assert not out.exists()
    out.write_bytes(b"present")
    run(cli, "export-history", state, request, "private", out, code=2, rule="OUTPUT-EXISTS")
    assert out.read_bytes() == b"present"
    assert digest(database) == before
    assert not list(root.glob(".mdm-stage-*"))


def nested_history_witnesses(cli, codec, root):
    fixture = Fixture(codec)
    state = root / "track-witness-state"
    run(cli, "init", state)
    for number in (1, 2):
        artist = identity("artist", number)
        track = identity("track", number)
        release = row("release", media=[{"position": 1, "tracks": [
            {"id": track, "position": 1, "credits": [{"artist": artist, "name": "Artist"}]}
        ]}])
        owner = identity("listener", number)
        note = row("annotation", number, listener=owner, subject=track, kind="comment/1", value="Track note",
                   state="set", supersedes=[], origin=identity("origin"), at=0)
        source = put_document(fixture, root, f"track-witness-{number}", "mhm",
                              archive_header("mhm", number, listeners=[owner], histories=[]),
                              row("artist", number), release, note)
        run(cli, "import", state, source)

    request = root / "track-witness-request"
    out = root / "track-witness-actual"

    def export(listeners):
        request.write_text(json.dumps({"listeners": listeners, "histories": []}))
        run(cli, "export-history", state, request, "private", out)
        actual = records(run(cli, "dump", out))
        out.unlink()
        return actual

    second = export([identity("listener", 2)])
    assert second[0]["header"]["coverage"]["current_state"] == "complete"
    assert [note["subject"] for note in body("annotation", second)] == [identity("track", 2)]
    assert [credit["id"] for credit in body("artist", second)] == [identity("artist", 2)]

    # Each observation puts a different track in the same position. An MHM
    # carrier cannot assert a new layout to fit both identities.
    incompatible = export([L1, identity("listener", 2)])
    assert incompatible[0]["header"]["coverage"]["current_state"] == "partial"
    assert incompatible[0]["header"]["omissions"] == [{"kind": "other"}]
    assert len(body("annotation", incompatible)) == 1


def history_claim_attribution(cli, codec, control, root):
    state = root / "history-claims"
    run(cli, "init", state)
    fixture = Fixture(codec)
    for generation, title in ((1, "Held recording"), (2, "Enriched recording"), (3, "Enriched recording")):
        path = put_document(fixture, root, f"history-claim-{generation}", "mhm", mhm(generation),
                            recording(R1, title), annotation("note", subject=R1))
        run(cli, "import", state, path)
    held = records(run(control, "holdings", state))
    assert body("recording", held) == [recording(R1, "Held recording")["recording"]]
    claims = body("evidence", held)
    assert len(claims) == 1 and claims[0]["attribution"] == {"label": identity("generation", 2)}
    assert claims[0]["value"] == {"member": "title", "value": "Enriched recording"}


def open_fifo_writer(fifo, reader):
    deadline = monotonic() + 5
    while True:
        try:
            return os.open(fifo, os.O_WRONLY | os.O_NONBLOCK)
        except OSError as error:
            if error.errno != ENXIO or reader.poll() is not None or monotonic() >= deadline:
                raise
            sleep(0.01)


def same_descriptor(cli, codec, root):
    fixture = Fixture(codec)
    state = root / "descriptor-state"
    run(cli, "init", state)
    original = fixture.document("mzt", mzt())
    alternate = fixture.document("mzt", mzt(P2, identity("revision", 2)))
    fifo = root / "incoming"
    os.mkfifo(fifo)
    with subprocess.Popen([cli, "import", state, fifo], stderr=subprocess.PIPE) as reader:
        try:
            # Opening the writer pairs with the reader's single open.
            with os.fdopen(open_fifo_writer(fifo, reader), "wb") as stream:
                fifo.unlink()
                fifo.write_bytes(alternate)
                stream.write(original)
            _, diagnostic = reader.communicate(timeout=10)
            assert reader.returncode == 0, diagnostic
        finally:
            if reader.poll() is None:
                reader.kill()
    run(cli, "export", state, P1, "private", root / "descriptor-out")
    run(cli, "export", state, P2, "private", root / "wrong-descriptor", code=1)
    waiting = root / "waiting"
    os.mkfifo(waiting)
    with sqlite3.connect(state / "music-data.sqlite3") as locker:
        locker.execute("BEGIN IMMEDIATE")
        with subprocess.Popen([cli, "import", state, waiting], stderr=subprocess.PIPE) as reader:
            try:
                with os.fdopen(open_fifo_writer(waiting, reader), "wb") as stream:
                    stream.write(alternate)
                reader.send_signal(signal.SIGTERM)
                _, diagnostic = reader.communicate(timeout=10)
                assert reader.returncode == 4 and diagnostic == b"CANCELLED\n"
            finally:
                if reader.poll() is None:
                    reader.kill()
    run(cli, "export", state, P2, "private", root / "cancelled", code=1)


def history_identity(cli, codec, control, contract, root):
    state = root / "history"
    run(cli, "init", state)
    prefix = "conformance/scenarios/history-identity-equivalent"
    full, orders = root / "full.mzt", root / "orders.mzt"
    with tarfile.open(contract) as archive:
        for index, path in enumerate((full, orders)):
            path.write_bytes(archive.extractfile(f"{prefix}/input-{index}.mzt").read())
    run(cli, "import", state, orders)
    run(cli, "import", state, full)
    run(cli, "export", state, P1, "private", root / "full-out")
    original = records(run(cli, "dump", full))
    observed = records(run(cli, "dump", root / "full-out"))
    assert observed[0]["header"]["history"] == "full"
    # All controls, including source-relative positions, come from one source.
    assert observed[1:-1] == original[1:-1]
    saved = run(control, "sources", state)

    # Keep version and revision IDs/meaning but change the existing episode's
    # opener to the initial revision. This is independently valid history.
    body("trace", original)[0]["episodes"][0].pop("version")
    body("trace", original)[0]["episodes"][0]["revision"] = 0
    conflict = put_document(Fixture(codec), root, "episode", "mzt", *original[:-1])
    run(cli, conflict)
    run(cli, "import", state, conflict, code=1, rule=f"HISTORY-IDENTITY {identity('episode')}")
    assert run(control, "sources", state) == saved

    spoof_id = identity("episode")
    spoof = {"ext": {"id": spoof_id, "kind": "test.spoof/1", "about": [R1], "value": 0}}
    # The extension ID uses valid TypeID spelling but belongs to a held
    # episode, which is absent from this independent document.
    forged = put_document(Fixture(codec), root, "forged", "mzt", mzt(),
                          recording(R1, "Example"), occurrence(1), spoof)
    run(cli, forged)
    run(cli, "import", state, forged, code=1, rule=f"ID-KIND {spoof_id}")
    assert run(control, "sources", state) == saved


def extension_identity_exports(cli, codec, root):
    fixture = Fixture(codec)
    selection = root / "extension-selection.json"
    selection.write_text(json.dumps({"listeners": [L1], "histories": "all"}))
    policy = root / "extension-policy.json"
    policy.write_text(json.dumps({"included": ["personal", "unclassified"]}))
    notes = []
    sources = []
    for n, prefix in enumerate(("note", "recording", "track", "ext"), 1):
        note = {"id": identity(prefix, n + 10), "about": [identity("history")],
                "kind": "example.note/1", "value": n}
        notes.append(note)
        sources.append(put_document(fixture, root, f"extension-source-{n}", "mhm",
                                    archive_header("mhm", n, listeners=[L1], histories=[identity("history")]),
                                    row("history", listener=L1, kind="native"), {"ext": note}))

    for version in (None, 1, 2):
        state = root / f"extension-state-{version}"
        run(cli, "init", state)
        for source in sources:
            run(cli, "import", state, source)
        if version:
            db = sqlite3.connect(state / "music-data.sqlite3")
            with db:
                if version == 1:
                    db.execute("DROP TABLE holding_index")
                    db.execute("DROP INDEX source_release_observations")
                else:
                    db.execute("DELETE FROM holding_index WHERE key IN (?, ?, ?)",
                               [note["id"] for note in notes[:3]])
                db.execute(f"PRAGMA user_version={version}")
            db.close()
        for profile in ("private", "sharing"):
            output = root / f"extension-{version}-{profile}.mhm"
            run(cli, "export-history", state, selection, profile, output, *([policy] if profile == "sharing" else []))
            actual = body("ext", records(run(cli, "dump", output)))
            assert sorted(actual, key=lambda note: note["value"]) == notes

    # Identified ext records whose TypeID prefix is evidence_, link_, or history_
    # must not be promoted by cites or history selection.
    prefix_state = root / "extension-prefix-state"
    run(cli, "init", prefix_state)
    ev_ext, link_ext, hist_ext = identity("evidence", 50), identity("link", 50), identity("history", 50)
    real_ev, real_hist = identity("evidence", 1), identity("history", 1)
    unselected = identity("recording", 50)
    other_listener = identity("listener", 2)
    ext_holder = put_document(
        fixture, root, "ext-prefix-holder", "mhm",
        archive_header("mhm", 10, listeners=[other_listener], histories=[]),
        recording(unselected, "Unselected"),
        row("annotation", 10, listener=other_listener, subject=unselected, kind="comment/1",
            value="anchor", state="set", supersedes=[], origin=identity("origin"), at=0),
        {"ext": {"id": ev_ext, "kind": "example.ext-a/1", "about": [unselected], "value": 1}},
        {"ext": {"id": link_ext, "kind": "example.ext-b/1", "about": [unselected], "value": 2}},
        {"ext": {"id": hist_ext, "kind": "example.ext-c/1", "about": [unselected], "value": 3}},
    )
    citing_header = archive_header("mhm", 11, listeners=[L1], histories=[real_hist])
    citing_header["header"]["coverage"]["causal_history"] = "partial"
    citing = put_document(
        fixture, root, "ext-prefix-citing", "mhm",
        citing_header,
        recording(R1, "Selected"),
        row("history", 1, listener=L1, kind="native"),
        row("evidence", 1, subject=R1, kind="claim/1", value={"member": "title", "value": "Alt"},
            attribution={}, method="test", at=0),
        link(1, R1, "isrc:GBAAA1234567", "identified-by", cites=[ev_ext]),
        row("annotation", 1, listener=L1, subject=R1, kind="rating/1", value=60, state="set",
            supersedes=[], cites=[real_ev, ev_ext, link_ext], origin=identity("origin"), at=0),
    )
    run(cli, "import", prefix_state, ext_holder)
    run(cli, "import", prefix_state, citing)
    sel = root / "ext-prefix-selection.json"
    sel.write_text(json.dumps({"listeners": [L1], "histories": [real_hist, hist_ext]}))
    for profile in ("private", "sharing"):
        out = root / f"ext-prefix-{profile}.mhm"
        run(cli, "export-history", prefix_state, sel, profile, out, *([policy] if profile == "sharing" else []))
        run(cli, out)
        exported = records(run(cli, "dump", out))
        assert not body("ext", exported)
        assert [e["id"] for e in body("evidence", exported)] == [real_ev]
        assert [h["id"] for h in body("history", exported)] == [real_hist]


def same_order_different_revision_places(cli, codec, root):
    fixture = Fixture(codec)
    state = root / "same-order-rev-state"
    run(cli, "init", state)

    # Sharing-then-private round-trip of content-digest MZTs fills withheld
    # occurrence fields even when the two documents carry different digests.
    file_rec = row("file", locator="file:///synthetic/track.flac")
    occ_priv = occurrence(1, bound_to=identity("file"), text="Concrete note",
                          source={"source": 0, "raw": "from-private"})
    rec_row = recording(R1, "Song")
    digest_bytes = sha256(fixture.record(rec_row) + fixture.record(file_rec) + fixture.record(occ_priv)).hexdigest()
    private_mzt = put_document(
        fixture, root, "digest-private.mzt", "mzt",
        mzt(revision={"$bytes": digest_bytes}, sources=[{"locator": "priv-src"}]),
        rec_row, file_rec, occ_priv,
    )
    sharing_mzt = root / "digest-sharing.mzt"
    run(cli, "project", private_mzt, sharing_mzt)
    assert records(run(cli, "dump", sharing_mzt))[0]["header"]["revision"] != {"$bytes": digest_bytes}
    assert run(cli, "import", state, sharing_mzt) == b""
    assert run(cli, "import", state, private_mzt) == b""
    out = root / "digest-roundtrip.mzt"
    run(cli, "export", state, P1, "private", out)
    run(cli, out)
    exported = records(run(cli, "dump", out))
    saved_occ, = body("occurrence", exported)
    assert saved_occ["bound_to"] == identity("file")
    assert saved_occ["text"] == "Concrete note"
    assert not isinstance(saved_occ.get("source"), dict) or "source" not in saved_occ["source"]
    assert [f["id"] for f in body("file", exported)] == [identity("file")]

    # Same-order different-revision MZT records claim/1 for concrete disagreements
    # without overwriting held places or adopting foreign source indices.
    state2 = root / "same-order-claim-state"
    run(cli, "init", state2)
    first = put_document(
        fixture, root, "rev-first.mzt", "mzt",
        mzt(revision=identity("revision", 1)),
        rec_row, occurrence(1, text="First note"),
    )
    second = put_document(
        fixture, root, "rev-second.mzt", "mzt",
        mzt(revision=identity("revision", 2), origin=identity("origin", 2),
            sources=[{"locator": "second-src"}]),
        rec_row,
        {"occurrence": {"id": O1, "recording": R1, "status": "resolved",
                        "display": {"title": "Second display"}, "text": "Second note",
                        "source": {"source": 0, "raw": "second"}}},
    )
    assert run(cli, "import", state2, first) == b""
    assert run(cli, "import", state2, second) == b""
    out2 = root / "rev-claims.mzt"
    run(cli, "export", state2, P1, "private", out2)
    run(cli, out2)
    exported2 = records(run(cli, "dump", out2))
    saved2, = body("occurrence", exported2)
    assert saved2["text"] == "First note"
    assert saved2["display"] == {"title": "Track 1"}
    assert "source" not in saved2
    claims = {(c["subject"], c["value"]["member"]): c["value"]["value"]
              for c in body("evidence", exported2) if c["kind"] == "claim/1"}
    assert claims[(O1, "text")] == "Second note"
    assert claims[(O1, "display")] == {"title": "Second display"}

    # Different occurrence order remains a proposal and leaves held places untouched.
    reordered = put_document(
        fixture, root, "rev-proposal.mzt", "mzt",
        mzt(revision=identity("revision", 1)),
        rec_row, occurrence(2, text="Proposed"), occurrence(1, text="Proposed"),
    )
    assert run(cli, "import", state2, reordered) == b'{"outcome":"proposal"}\n'
    out3 = root / "rev-after-proposal.mzt"
    run(cli, "export", state2, P1, "private", out3)
    assert body("occurrence", records(run(cli, "dump", out3))) == [saved2]


def stateful_cancellation(control, contract, root):
    scratch = root / "stateful-cancel"
    scratch.mkdir()
    minimal = root / "minimal.mzt"
    with tarfile.open(contract) as archive:
        minimal.write_bytes(archive.extractfile("vectors/valid/minimal/doc.mzt").read())
    run(control, "stateful-cancel", scratch, minimal)


def main():
    cli, codec, control, contract = map(Path, sys.argv[1:])
    # State and rollback journals use the build filesystem.
    with TemporaryDirectory(dir=cli.parent, prefix="adapter-test-") as scratch:
        root = Path(scratch)
        playlist_workflow(cli, codec, control, root)
        cross_playlist_private_origin(cli, codec, root)
        selected_history(cli, codec, root)
        extension_identity_exports(cli, codec, root)
        same_order_different_revision_places(cli, codec, root)
        nested_history_witnesses(cli, codec, root)
        history_claim_attribution(cli, codec, control, root)
        same_descriptor(cli, codec, root)
        history_identity(cli, codec, control, contract, root)
        stateful_cancellation(control, contract, root)


if __name__ == "__main__":
    main()
