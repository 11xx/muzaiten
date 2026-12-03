"""Exercise the production History API with private generations and fresh processes."""

from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import json
import os
from pathlib import Path
import shutil
import sqlite3
import subprocess
import sys
import tarfile
from tempfile import TemporaryDirectory

tests = Path(__file__).resolve().parent
sys.path[:0] = [str(tests), str(tests.parent / "musicdata")]

from check_adapter import put_document
from check_adapter_library_views import evidence
from check_core import Caller, current_core_schema_version, lines, ready
from check_reader import Native, archive_header, annotation, link, row
from check_structure import Fixture, identity
from compare_core import execute

H, L, R = (identity(kind) for kind in ("history", "listener", "recording"))
ORIGIN = identity("origin")
MARK = {"$withheld": "unclassified"}
AT = dict(utc=1234, precision="millisecond", anchor="start")
COMMAND = lines([{"at": AT}])
HISTORY_KINDS = {"history", "listen", "link", "annotation", "evidence"}


class History(Caller):
    @property
    def db(self):
        return self.file.with_name("history.sqlite")

    def physical(self):
        return {p.name: p.read_bytes() for p in self.db.parent.iterdir() if p.is_file()} if self.db.parent.exists() else {}

    def batch(self, *records, **kwargs):
        kwargs.setdefault("cmd", "history-put")
        return self.put(*records, **kwargs)

    def native(self, number, verb="history-append", recording=R, data=COMMAND, **kwargs):
        return self.run(verb, identity("listen", number), recording, data=data, **kwargs)

    def committed_rows(self):
        with closing(sqlite3.connect(self.db.as_uri() + "?mode=ro", uri=True)) as db:
            db.execute("BEGIN")
            objects = db.execute("SELECT name FROM sqlite_schema WHERE type='table' ORDER BY name")
            return {table: db.execute(f"SELECT * FROM {table}").fetchall() for table, in objects}

    def abrupt(self, n, point, exit_code):
        result = subprocess.run(self.command(f"history-append-exit-{point}", identity("listen", n), R),
                                input=COMMAND, capture_output=True, timeout=20)
        assert (result.returncode, result.stdout, result.stderr) == (exit_code, b"", b""), result


def listen(n, *, history=H, at=AT, witness="native-player", **fields):
    return row("listen", n, history=history, origin=ORIGIN, at=at, witness=witness, **fields)


def get_payload(line):
    _, identifier, body = line.split(" ", 2)
    value = json.loads(body)
    assert value["id"] == identifier
    return value


def opening(caller, root):
    first = History(caller, root / "fresh?# %")
    first.run("history-meta", error="unopened")
    first.run("history-writer", error="unopened")
    assert not first.root.exists()

    # A competing initializer may observe the reservation, never mint a second actor.
    def initialize(_):
        return subprocess.run(first.command("history-init"), capture_output=True, timeout=20)
    with ThreadPoolExecutor(2) as pool:
        won, refused = sorted(pool.map(initialize, range(2)), key=lambda result: result.returncode)
    assert won.returncode == 0 and not won.stderr
    assert refused.returncode == 1 and refused.stderr.startswith(b"busy")
    installation = won.stdout.decode().split()
    core = first.run("meta").split()
    assert installation == [first.generation, core[1], installation[2], core[2], "0"]
    assert installation[2].startswith("origin_") and installation[2] != core[2]
    assert int.from_bytes(first.db.read_bytes()[68:72], "big") == 0x4D5A4849
    assert int.from_bytes(first.db.read_bytes()[60:64], "big") == 9
    assert int.from_bytes(first.file.read_bytes()[68:72], "big") == 0x4D5A434F
    assert int.from_bytes(first.file.read_bytes()[60:64], "big") == current_core_schema_version()
    with closing(sqlite3.connect(f"{first.db.as_uri()}?mode=ro", uri=True)) as db:
        assert not db.execute("SELECT 1 FROM sqlite_master WHERE name='history_count_subject'").fetchone()
        assert db.execute("SELECT 1 FROM sqlite_master WHERE name='ops_history_binding_target'").fetchone()
    assert not (first.root / "data" / "current-generation").exists()
    assert not (first.root / "data" / "history.sqlite").exists()
    before = first.physical()
    for path in first.db.parent.iterdir():
        path.chmod(0o400)
    first.db.parent.chmod(0o500)
    try:
        with ThreadPoolExecutor(2) as pool:
            assert list(pool.map(lambda _: first.run("history-meta").split(), range(2))) == [installation] * 2
        first.batch(row("history", listener=L, kind="native"), error="storage")
    finally:
        first.db.parent.chmod(0o700)
        for path in first.db.parent.iterdir():
            path.chmod(0o600)
    assert first.physical() == before

    # Only the owner can reconstruct a missing WAL index.
    first.db.with_name("history.sqlite-shm").unlink()
    before = first.physical()
    first.run("history-meta", error="storage")
    assert first.physical() == before
    assert first.run("history-writer").split() == installation
    assert first.run("history-meta").split() == installation

    # A Core-only generation, a missing Core beside History, and a partial seed.
    core_only = History(caller, root / "core-only")
    core_only.run("init")
    original = core_only.physical()
    core_only.run("history-meta", error="unopened")
    core_only.run("history-init", error="busy")
    assert core_only.physical() == original
    orphan = History(caller, root / "orphan", first.generation)
    orphan.db.parent.mkdir(parents=True)
    for path in first.db.parent.glob("history.sqlite*"):
        shutil.copyfile(path, orphan.db.parent / path.name)
    original = orphan.physical()
    orphan.run("history-writer", error="unopened")
    orphan.run("init", error="unopened")
    assert orphan.physical() == original
    for path in orphan.db.parent.iterdir():
        path.unlink()
    orphan.db.touch()
    orphan.run("history-meta", error="unopened")
    orphan.run("history-init", error="busy")
    assert orphan.physical() == {"history.sqlite": b""}

    # Same directory ID with a different Core listener/origin is still a mixed pair.
    mixed = History(caller, root / "mixed", first.generation)
    mixed.run("history-init")
    for path in first.db.parent.glob("history.sqlite*"):
        shutil.copyfile(path, mixed.db.parent / path.name)
    original = mixed.physical()
    mixed.run("history-meta", error="unknown-schema")
    assert mixed.physical() == original

    foreign = History(caller, root / "foreign")
    foreign.db.parent.mkdir(parents=True)
    with closing(sqlite3.connect(foreign.db)) as db:
        db.execute("CREATE TABLE unrelated(value)")
    original = foreign.physical()
    foreign.run("history-meta", error="wrong-application")
    foreign.run("history-writer", error="wrong-application")
    assert foreign.physical() == original

    first.run("history-meta", error="unsafe", env={"I55_EXPLICIT": str(first.db.parent / ".." / first.generation / first.db.name)})
    for sidecar in ("history.sqlite", "history.sqlite-wal", "history.sqlite-shm", "history.sqlite-journal",
                    "core.sqlite", "core.sqlite-wal", "core.sqlite-shm"):
        file = first.db.with_name(sidecar)
        target = root / "escape"
        target.write_bytes(b"isolated sentinel")
        saved = file.with_name("saved")
        if file.exists():
            file.rename(saved)
        for alias in (file.symlink_to, lambda value: os.link(value, file)):
            alias(target)
            first.run("history-meta", error="unsafe")
            assert target.read_bytes() == b"isolated sentinel"
            file.unlink()
        if saved.exists():
            saved.rename(file)

    # The main file still has the supported header while the WAL carries an unsupported version.
    with closing(sqlite3.connect(first.db)) as rogue:
        rogue.execute("PRAGMA wal_autocheckpoint=0")
        rogue.execute("PRAGMA user_version=10")
        before = first.physical()
        assert int.from_bytes(before["history.sqlite"][60:64], "big") == 9
        first.run("history-meta", error="unknown-schema")
        assert first.physical() == before
    print("opening: reservations, version and pairing checks, aliases, read-only reopens")


def native_acts(caller, root):
    store = History(caller, root / "native")
    initial = store.run("history-init")
    store.put(row("recording"), expected=(1, True))
    core_bytes = {name: data for name, data in store.physical().items() if name.startswith("core.sqlite")}
    store.native(1, recording=identity("recording", 2), error="unheld")
    store.native(1, data=lines([{"at": AT, "source": {"file": identity("file")}}]), error="unheld")
    store.native(1, "history-append-cancel", error="cancelled")
    store.native(1, "history-append-fault", error="storage not authorized")
    store.abrupt(1, "before", 71)
    crashed = store.physical()
    assert store.run("history-meta") == initial
    assert store.run("history-get", identity("listen", 1)) == "missing"
    assert store.physical() == crashed
    # A sole owner can checkpoint any frames left by the failed act.
    store.run("history-writer")
    assert store.db.with_name("history.sqlite-wal").read_bytes() == b""
    rows = store.committed_rows()
    assert not any(rows[name] for name in ("history_identity", "history_record", "history_listen",
                                          "history_lineage", "ops_command"))
    with subprocess.Popen(store.command("history-snapshot", identity("listen", 1)), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as snapshot:
        assert ready(snapshot) == initial
        store.abrupt(1, "after", 72)
        assert store.run("history-meta").split()[-1] == "1"
        output, error = snapshot.communicate(b"read\n", timeout=15)
        assert (snapshot.returncode, error, output.decode().splitlines()) == (0, b"", ["missing", initial])
    first = store.native(1).split()
    assert first == [identity("listen", 1), first[1], "1", "1"], "lost reply must replay the durable receipt"
    history = first[1]
    assert get_payload(store.run("history-get", history)) == dict(id=history, listener=initial.split()[1], kind="native")
    body = get_payload(store.run("history-get", first[0]))
    assert body == dict(id=first[0], history=history, origin=initial.split()[2], at=AT,
                        recording=R, witness="native-player")
    store.native(1, data=lines([{"at": AT | {"utc": 9999}}]), error="rejected LISTEN-ID-REUSED")
    before = store.committed_rows()
    db_before = {name: data for name, data in store.physical().items() if not name.endswith("-shm")}
    assert db_before["history.sqlite-wal"] == b""
    assert store.native(1).split() == first
    assert store.committed_rows() == before
    assert {name: data for name, data in store.physical().items() if not name.endswith("-shm")} == db_before
    second = store.native(2).split()
    assert second == [identity("listen", 2), history, "2", "0"], "equal-time independent acts must survive"
    assert store.native(1).split() == first, "retry must carry the originally accepted frontier"
    # A reader at frontier 2 keeps the third play in the WAL during the retry race.
    with closing(sqlite3.connect(store.db.as_uri() + "?mode=ro", uri=True)) as pinned:
        pinned.execute("BEGIN")
        assert pinned.execute("SELECT count(*) FROM history_listen").fetchone() == (2,)
        with ThreadPoolExecutor(2) as pool:
            race = [reply.split() for reply in pool.map(store.native, (3, 3))]
        assert sorted(result[-1] for result in race) == ["0", "1"]
        assert all(result[:3] == [identity("listen", 3), history, "3"] for result in race)
        page = store.run("history-page", history, "10").splitlines()
        assert [get_payload(line)["id"] for line in page] == [identity("listen", n) for n in range(1, 4)]
        rows = store.committed_rows()
        assert pinned.execute("SELECT count(*) FROM history_listen").fetchone() == (2,)
    assert len(rows["ops_command"]) == len(rows["history_listen"]) == 3
    assert len(rows["history_record"]) == 4 and len(rows["history_lineage"]) == 1
    assert {name: data for name, data in store.physical().items() if name.startswith("core.sqlite")} == core_bytes
    assert store.native(4, "history-local-pin").split() == [identity("listen", 4), history, "4", "0"]
    file, listing, connection = (identity(kind) for kind in ("file", "listing", "connection"))
    store.put(row("file", locator="file:///synthetic/song.flac"),
              row("listing", service="example", key="track-1", scope="public"),
              row("connection", service="example"), expected=(2, True))
    for n, source in ((5, {"file": file}), (6, {"listing": listing, "connection": connection})):
        request = lines([{"at": AT, "source": source}])
        accepted = store.native(n, data=request).split()
        assert accepted == [identity("listen", n), history, str(n), "0"]
        assert get_payload(store.run("history-get", accepted[0]))["source"] == source
        assert store.native(n, data=request).split() == accepted[:3] + ["1"]
    print("native: precommit/after-commit exits, independent plays, concurrent retry and pinned read")


def imported(caller, fixture, native, archive, root, reference):
    store = History(caller, root / "imported")
    store.run("history-init")
    history = row("history", listener=L, kind="native")
    # Include both extremes of draft 4 wire UTC and two entries without UTC.
    order = [2, 1, 3, 4, 5, 6]
    plays = [
        listen(1, recording=R),
        listen(2, at=AT | {"utc": -(1 << 64)}, recording=MARK, source=MARK),
        listen(3, recording=R),
        listen(4, at=AT | {"utc": (1 << 64) - 1}, recording=R),
        listen(5, at=dict(precision="day", anchor="unknown", text="2000-01-01"), recording=MARK),
        listen(6, at=dict(precision="unknown", anchor="unknown")),
    ]
    match = link(1, identity("listen"), identity("listen", 3), "same-listen", state="accepted")
    bind = link(2, identity("listen"), R, "listen-of", state="accepted")
    revise = link(3, identity("listen"), R, "listen-of", state="retracted", supersedes=[identity("link", 2)])
    parent = annotation(1, identity("listen"), kind="excluded/1", value={})
    clear = annotation(2, identity("listen"), kind="excluded/1", state="cleared",
                       supersedes=[identity("annotation")], cites=[identity("link", 2)])
    del clear["annotation"]["value"]
    observation = evidence(1, identity("listen"), "example.fact/1", {"fact": False, "other": MARK})
    proof = evidence(2, identity("annotation"), "example.fact/1", {"source": "synthetic"})
    header = archive_header("mhm", listeners=[L], histories=[H])
    document = put_document(fixture, root, "scoped.mhm", "mhm", header, row("recording"),
                            history, *plays, observation, proof, match, bind, revise, parent, clear)
    Native(native, root).check_file("scoped", document, "mhm", "--profile", "muzaiten")
    if reference:
        execute([reference], "check", document)
    # The production owner sees only its records. No recording is held in paired Core.
    scope = [history, *plays, observation, proof, match, bind, revise, parent, clear]
    store.batch(*reversed(scope), expected=(1, True))
    store.batch(*scope, expected=(1, False))
    assert store.run("get", R) == "missing"
    for expected in (json.loads(line) for line in execute([native], "dump", document).splitlines()):
        kind, value = next(iter(expected.items()))
        if kind in HISTORY_KINDS:
            assert get_payload(store.run("history-get", value["id"])) == value
    with closing(sqlite3.connect(store.db.as_uri() + "?immutable=1", uri=True)) as db:
        retained = dict(db.execute("SELECT i.public_id,r.body FROM history_record r JOIN history_identity i USING(rid)"))
    for expected in scope:
        value = next(iter(expected.values()))
        assert retained[value["id"]] == fixture.record(value)

    after = []
    cursor = None
    while True:
        arguments = ("history-page", H, "2")
        if cursor:
            time = get_payload(after[-1])["at"]
            data = lines([{"utc": time["utc"]} if "utc" in time else {}])
            page = store.run(*arguments, cursor, data=data).splitlines()
        else:
            page = store.run(*arguments).splitlines()
        after.extend(line for line in page if not line.startswith("next "))
        if not page[-1].startswith("next "):
            break
        cursor = page[-1].split()[1]
    assert [get_payload(item)["id"] for item in after] == [identity("listen", n) for n in order]
    assert store.run("history-page", H, "1", identity("listen", 5), data=lines([{}])).split()[1] == identity("listen", 6)
    assert store.run("history-annotation-heads", L, identity("listen"), "excluded/1") == "head " + identity("annotation", 2)
    assert store.run("history-link-heads", identity("listen"), "listen-of", R).endswith("head " + identity("link", 3))
    assert store.run("history-citations", identity("annotation", 2)) == identity("link", 2)
    assert get_payload(store.run("history-evidence", identity("listen"), "example.fact/1")) == observation["evidence"]

    older, newer = annotation(10, identity("listen"), kind="excluded/1", value={}), annotation(
        11, identity("listen"), kind="excluded/1", value={}, supersedes=[identity("annotation", 10)])
    store.batch(newer, expected=(2, True))
    store.batch(older, expected=(3, True))
    assert store.run("history-annotation-heads", L, identity("listen"), "excluded/1").splitlines() == [
        "head " + identity("annotation", n) for n in (2, 11)]
    cross = annotation(12, identity("listen", 3), kind="excluded/1", value={}, supersedes=[identity("annotation", 11)])
    cycle_a = annotation(13, identity("listen", 3), kind="excluded/1", value={}, supersedes=[identity("annotation", 14)])
    cycle_b = annotation(14, identity("listen", 3), kind="excluded/1", value={}, supersedes=[identity("annotation", 13)])
    store.batch(cross, cycle_b, cycle_a, expected=(4, True))
    heads = store.run("history-annotation-heads", L, identity("listen", 3), "excluded/1").splitlines()
    assert heads[:3] == ["head " + identity("annotation", n) for n in (12, 13, 14)]
    assert [line.split()[0] for line in heads[3:]] == ["CLAIM-CROSS-KEY", "CLAIM-CYCLE", "CLAIM-CYCLE"]

    before = store.committed_rows()
    valid = listen(101, recording=R)
    store.batch(valid, annotation(22, R), error="wrong-owner")
    store.batch(valid, evidence(22, R, "example.fact/1", {}), error="wrong-owner")
    store.batch(valid, evidence(22, identity("annotation", 23), "example.fact/1", {}), error="unrouted")
    store.batch(valid, {"ext": {"kind": "example.payload/1", "value": False}}, error="unrouted")
    store.batch(valid, {"ext": {"kind": "example.payload/1", "about": [H, R], "value": 0}}, error="unrouted")
    store.batch(valid, listen(1, at=AT | {"utc": 27}, recording=R), error="rejected ADAPTER-IMMUTABLE")
    store.batch(valid, listen(102, witness="provider-row"), error="rejected LISTEN-WITNESS")
    store.batch(valid, cmd="history-put-cancel", error="cancelled")
    store.native(1, error="rejected LISTEN-ID-REUSED")
    assert store.committed_rows() == before and store.run("history-get", valid["listen"]["id"]) == "missing"

    # An admitted slice can precede its lineage; the later held kind must agree.
    future = identity("history", 2)
    store.batch(listen(101, history=future, witness="receipt", recording=R), expected=(5, True))
    store.batch(row("history", 2, listener=L, kind="native"), error="rejected LISTEN-WITNESS")
    store.batch(row("history", 2, listener=L, kind="received"), expected=(6, True))

    # Typed but unheld causal IDs remain external.
    external = identity("annotation", 103)
    pending = annotation(15, identity("listen"), kind="excluded/1", value={},
                         supersedes=[external], cites=[external])
    store.batch(pending, expected=(7, True))
    assert store.run("history-citations", identity("annotation", 15)) == external
    assert store.run("history-get", external) == "missing"

    # Read pre-existing pinned documents through the verified native reader.
    with tarfile.open(archive, "r:gz") as contract:
        for filename in ("vectors/valid/history-minimal/doc.mhm",
                         "profiles/org.muzaiten/vectors/valid/history-native-muzaiten/doc.mhm"):
            path = root / (filename.split("/")[-2] + ".mhm")
            path.write_bytes(contract.extractfile(filename).read())
            Native(native, root).check_file(filename, path, "mhm", "--profile", "muzaiten")
            if reference:
                execute([reference], "check", path)
            holdings = []
            for item in map(json.loads, execute([native], "dump", path).splitlines()):
                kind, value = next(iter(item.items()))
                subject = value.get("from" if kind == "link" else "subject", "")
                if kind in {"history", "listen"} or (kind in HISTORY_KINDS and subject.startswith(("listen_", "history_"))):
                    holdings.append(item)
            scoped = History(caller, root / path.stem)
            scoped.run("history-init")
            scoped.batch(*holdings, expected=(1, True))
            for item in holdings:
                value = next(iter(item.values()))
                assert get_payload(scoped.run("history-get", value["id"])) == value
    print("imported: pinned/native parity, wide times, scoped heads, citations and rejection rollback")


def main():
    caller, codec, native, archive, *options = map(Path, sys.argv[1:])
    reference = options[0] if options else None
    sections = os.getenv("MUZAITEN_HISTORY_TEST", "opening,native,imported").split(",")
    with TemporaryDirectory(prefix="domain-history-") as directory:
        root = Path(directory)
        if "opening" in sections:
            opening(caller, root)
        if "native" in sections:
            native_acts(caller, root)
        if "imported" in sections:
            imported(caller, Fixture(codec), native, archive, root, reference)


if __name__ == "__main__":
    main()
